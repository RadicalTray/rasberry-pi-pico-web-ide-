"""Lua sandbox process management and the emulated device API backend."""

from __future__ import annotations

import json
import os
import queue
import subprocess
import tempfile
import threading
import urllib.error
import urllib.request
from typing import Any, Protocol

from .protocol import lua_response


class HttpError(Exception):
    pass


class RuntimeCallbacks(Protocol):
    def on_lua_data(self, text: str) -> None: ...
    def on_lua_error(self, text: str) -> None: ...
    def on_lua_status(self, data: Any) -> None: ...
    def on_log(self, text: str) -> None: ...
    def on_state_change(self) -> None: ...


class HttpManager:
    """Mimics the firmware's small pool of in-flight HTTP requests."""

    MAX_INFLIGHT = 16

    def __init__(
        self,
        url: str,
        model: str,
        log,
        timeout: float = 30.0,
    ) -> None:
        self.url = url
        self.model = model
        self.timeout = timeout
        self._log = log
        self._lock = threading.Lock()
        self._futures: dict[int, "Future"] = {}
        self._queue: queue.Queue[tuple[int, Any] | None] = queue.Queue()
        self._stop = threading.Event()
        self._worker = threading.Thread(
            target=self._worker_loop, name="webide-http", daemon=True
        )
        self._worker.start()

    def send(self, messages: Any) -> int:
        with self._lock:
            handle = None
            for candidate in range(self.MAX_INFLIGHT):
                if candidate not in self._futures:
                    handle = candidate
                    break
            if handle is None:
                raise HttpError("postHttp() failed with error code -1002")
            future = Future()
            self._futures[handle] = future
        self._queue.put((handle, messages))
        return handle

    def wait(self, handle: Any, stop_event: threading.Event, proc) -> Any:
        if not isinstance(handle, int):
            raise HttpError("waitHttp() failed with error code -1003")
        with self._lock:
            future = self._futures.get(handle)
        if future is None:
            raise HttpError("waitHttp() failed with error code -1003")

        while True:
            if stop_event.is_set() or (proc is not None and proc.poll() is not None):
                raise HttpError("waitHttp() failed with error code -1003")
            try:
                value = future.result(timeout=0.1)
                break
            except TimeoutError:
                continue

        with self._lock:
            self._futures.pop(handle, None)
        return value

    def stop(self) -> None:
        self._stop.set()
        self._queue.put(None)
        with self._lock:
            for future in self._futures.values():
                future.set_result(None)
            self._futures.clear()

    def _worker_loop(self) -> None:
        while not self._stop.is_set():
            try:
                item = self._queue.get(timeout=0.1)
            except queue.Empty:
                continue
            if item is None or self._stop.is_set():
                break
            handle, messages = item
            value = self._post(messages)
            with self._lock:
                future = self._futures.get(handle)
            if future is not None:
                future.set_result(value)

    def _post(self, messages: Any) -> Any:
        body = json.dumps(
            {
                "model": self.model,
                "messages": messages,
                "stream": False,
            },
            separators=(",", ":"),
            ensure_ascii=False,
        ).encode("utf-8")

        request = urllib.request.Request(
            self.url,
            data=body,
            headers={"Content-Type": "application/json"},
            method="POST",
        )

        text = None
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                text = response.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as exc:
            try:
                text = exc.read().decode("utf-8", "replace")
            except Exception:
                text = None
            self._log(f"HTTP status {exc.code} from {self.url}")
        except Exception as exc:
            self._log(f"HTTP request to {self.url} failed: {exc}")
            return None

        if text is None:
            return None
        try:
            return json.loads(text)
        except Exception:
            self._log(f"HTTP response from {self.url} is not JSON: {text[:200]!r}")
            return None


class Future:
    """Minimal one-shot future (avoids importing concurrent.futures)."""

    def __init__(self) -> None:
        self._event = threading.Event()
        self._value: Any = None
        self._done = False

    def set_result(self, value: Any) -> None:
        if self._done:
            return
        self._value = value
        self._done = True
        self._event.set()

    def result(self, timeout: float | None = None) -> Any:
        if not self._event.wait(timeout):
            raise TimeoutError
        return self._value


class LuaRuntime:
    """Owns the Lua child process and translates its requests."""

    def __init__(
        self,
        lua_executable: str,
        shim_path: str,
        callbacks: RuntimeCallbacks,
        llm_url: str,
        llm_model: str,
        loop_delay_ms: float = 10.0,
        http_timeout: float = 30.0,
    ) -> None:
        self.lua_executable = lua_executable
        self.shim_path = shim_path
        self._callbacks = callbacks
        self.llm_url = llm_url
        self.llm_model = llm_model
        self.loop_delay_ms = max(0.0, float(loop_delay_ms))
        self.http_timeout = max(1.0, float(http_timeout))

        self._lock = threading.RLock()
        self._proc: subprocess.Popen | None = None
        self._run_id = 0
        self._running = False
        self._code = ""
        self._http: HttpManager | None = None
        self._stop_event = threading.Event()

    # -- public API ---------------------------------------------------------

    def run(self, code: str) -> None:
        with self._lock:
            self._stop_locked()
            self._run_id += 1
            run_id = self._run_id
            self._code = code
            self._stop_event = threading.Event()
            stop_event = self._stop_event

            http = HttpManager(
                self.llm_url,
                self.llm_model,
                self._callbacks.on_log,
                timeout=self.http_timeout,
            )
            self._http = http

            fd, code_path = tempfile.mkstemp(prefix="pico-webide-", suffix=".lua")
            try:
                with os.fdopen(fd, "wb") as handle:
                    handle.write(code.encode("utf-8", "replace"))
            except Exception:
                try:
                    os.close(fd)
                except OSError:
                    pass
                os.unlink(code_path)
                http.stop()
                raise

            read_fd, write_fd = os.pipe()
            env = os.environ.copy()
            env["WEBIDE_FD"] = str(write_fd)

            try:
                proc = subprocess.Popen(
                    [self.lua_executable, self.shim_path, code_path],
                    stdin=subprocess.PIPE,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    pass_fds=(write_fd,),
                    env=env,
                    bufsize=0,
                )
            except Exception:
                os.close(read_fd)
                os.close(write_fd)
                os.unlink(code_path)
                http.stop()
                raise
            finally:
                try:
                    os.close(write_fd)
                except OSError:
                    pass

            self._proc = proc
            self._running = True

            threading.Thread(
                target=self._protocol_loop,
                args=(proc, read_fd, run_id, http, stop_event, code_path),
                name="webide-lua-protocol",
                daemon=True,
            ).start()
            threading.Thread(
                target=self._pipe_reader,
                args=(proc.stdout, run_id, "stdout"),
                name="webide-lua-stdout",
                daemon=True,
            ).start()
            threading.Thread(
                target=self._pipe_reader,
                args=(proc.stderr, run_id, "stderr"),
                name="webide-lua-stderr",
                daemon=True,
            ).start()

        self._callbacks.on_state_change()

    def stop(self) -> None:
        with self._lock:
            was_running = self._proc is not None
            self._stop_locked()
        if was_running:
            self._callbacks.on_state_change()

    def is_running(self) -> bool:
        with self._lock:
            return self._running

    def free_heap(self) -> int:
        with self._lock:
            used = len(self._code.encode("utf-8", "replace")) * 2
        return max(0, 262144 - used)

    # -- internals ----------------------------------------------------------

    def _stop_locked(self) -> None:
        self._stop_event.set()
        if self._http is not None:
            self._http.stop()
            self._http = None

        proc = self._proc
        self._proc = None
        self._running = False
        if proc is None:
            return

        try:
            if proc.stdin is not None:
                proc.stdin.close()
        except Exception:
            pass
        try:
            proc.kill()
        except Exception:
            pass
        try:
            proc.wait(timeout=2.0)
        except Exception:
            pass

    def _protocol_loop(
        self,
        proc: subprocess.Popen,
        read_fd: int,
        run_id: int,
        http: HttpManager,
        stop_event: threading.Event,
        code_path: str,
    ) -> None:
        try:
            with os.fdopen(read_fd, "rb") as stream:
                while True:
                    line = stream.readline()
                    if not line:
                        break
                    if stop_event.is_set():
                        break
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        request = json.loads(line.decode("utf-8", "replace"))
                    except Exception as exc:
                        self._callbacks.on_log(f"bad Lua protocol line: {line!r} ({exc})")
                        continue

                    response = self._handle_request(
                        request, http, stop_event, proc
                    )
                    if response is None:
                        continue
                    try:
                        if proc.stdin is None:
                            break
                        proc.stdin.write(response.encode("utf-8", "replace") + b"\n")
                        proc.stdin.flush()
                    except (BrokenPipeError, ValueError, OSError):
                        break
        finally:
            try:
                proc.wait(timeout=1.0)
            except Exception:
                # The protocol pipe closed but the interpreter did not exit
                # (for example because user code closed the pipe).  Do not
                # leave an orphan process behind.
                try:
                    proc.kill()
                    proc.wait(timeout=1.0)
                except Exception:
                    pass
            try:
                if proc.stdin is not None:
                    proc.stdin.close()
            except Exception:
                pass
            try:
                os.unlink(code_path)
            except OSError:
                pass

            current = False
            with self._lock:
                if self._run_id == run_id and self._proc is proc:
                    self._proc = None
                    self._running = False
                    current = True
                if self._http is http:
                    self._http = None
                    http.stop()
            if current:
                self._callbacks.on_state_change()

    def _handle_request(
        self,
        request: dict[str, Any],
        http: HttpManager,
        stop_event: threading.Event,
        proc: subprocess.Popen,
    ) -> str | None:
        request_id = request.get("id", 0)
        if not isinstance(request_id, int):
            request_id = 0
        op = request.get("op")

        try:
            if op == "print":
                text = request.get("text", "")
                self._callbacks.on_lua_data(str(text))
                return lua_response(request_id)

            if op == "error":
                text = request.get("text", "")
                self._callbacks.on_lua_error(str(text))
                return lua_response(request_id)

            if op == "status":
                data = request.get("data")
                if not isinstance(data, list):
                    data = []
                self._callbacks.on_lua_status(data)
                return lua_response(request_id)

            if op == "log":
                text = request.get("text", "")
                self._callbacks.on_log(str(text))
                return lua_response(request_id)

            if op == "delay":
                try:
                    ms = float(request.get("ms", 0))
                except (TypeError, ValueError):
                    ms = 0.0
                if ms > 0:
                    stop_event.wait(ms / 1000.0)
                return lua_response(request_id)

            if op == "yield":
                if self.loop_delay_ms > 0:
                    stop_event.wait(self.loop_delay_ms / 1000.0)
                return lua_response(request_id)

            if op == "http_send":
                messages = request.get("messages")
                handle = http.send(messages)
                return lua_response(request_id, handle=handle)

            if op == "http_wait":
                handle = request.get("handle")
                value = http.wait(handle, stop_event, proc)
                return lua_response(request_id, value=value)

            return lua_response(
                request_id, ok=False, error=f"unknown operation: {op!r}"
            )
        except HttpError as exc:
            return lua_response(request_id, ok=False, error=str(exc))
        except Exception as exc:
            self._callbacks.on_log(f"internal error handling {op!r}: {exc}")
            return lua_response(
                request_id, ok=False, error=f"internal error: {exc}"
            )

    def _pipe_reader(self, pipe, run_id: int, name: str) -> None:
        if pipe is None:
            return
        try:
            for raw in iter(pipe.readline, b""):
                text = raw.decode("utf-8", "replace").rstrip("\r\n")
                if not text:
                    continue
                if name == "stderr":
                    self._callbacks.on_lua_error(text)
                    self._callbacks.on_log(f"lua stderr: {text}")
                else:
                    self._callbacks.on_log(f"lua stdout: {text}")
        except Exception as exc:
            self._callbacks.on_log(f"error reading Lua {name}: {exc}")
        finally:
            try:
                pipe.close()
            except Exception:
                pass
