"""HTTP + WebSocket front end for the Pico Lua web IDE emulator."""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import signal
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

from .lua_runtime import LuaRuntime
from .websocket import Hub, WebSocketServer

DEFAULT_LLM_URL = "http://vaam01.3bbddns.com:43954/v1/chat/completions"
DEFAULT_LLM_MODEL = "/models/NVIDIA-Nemotron-3.5-Lightning-30B-A3B-NVFP4"

ROOT_DIR = Path(__file__).resolve().parent.parent
SHIM_PATH = Path(__file__).resolve().with_name("lua_shim.lua")


def find_lua() -> str | None:
    configured = os.environ.get("WEBIDE_LUA")
    if configured:
        return configured
    for name in ("lua", "lua5.4", "lua5_4", "lua54"):
        path = shutil.which(name)
        if path:
            return path
    return None


class WebIDE:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.data_dir = Path(args.data_dir).resolve()
        self.data_dir.mkdir(parents=True, exist_ok=True)

        self.lua_hub = Hub()
        self.status_hub = Hub()
        self._file_lock = threading.Lock()
        self._stop = threading.Event()
        self._status_thread: threading.Thread | None = None
        self._shutdown_lock = threading.Lock()
        self._shutting_down = False

        self.http_server: ThreadingHTTPServer | None = None
        self.lua_server: WebSocketServer | None = None
        self.status_server: WebSocketServer | None = None

        self.runtime = LuaRuntime(
            lua_executable=args.lua,
            shim_path=str(SHIM_PATH),
            callbacks=self,
            llm_url=args.llm_url,
            llm_model=args.llm_model,
            loop_delay_ms=args.loop_delay_ms,
            http_timeout=args.http_timeout,
        )

    # -- RuntimeCallbacks ---------------------------------------------------

    def on_lua_data(self, text: str) -> None:
        self.lua_hub.broadcast_text(
            json.dumps({"type": "data", "data": text}, ensure_ascii=False)
        )

    def on_lua_error(self, text: str) -> None:
        self.lua_hub.broadcast_text(
            json.dumps({"type": "error", "data": text}, ensure_ascii=False)
        )

    def on_lua_status(self, data) -> None:
        if not isinstance(data, list):
            data = []
        self.lua_hub.broadcast_text(
            json.dumps({"type": "status", "data": data}, ensure_ascii=False)
        )

    def on_log(self, text: str) -> None:
        print(f"[webide] {text}", flush=True)

    def on_state_change(self) -> None:
        self.broadcast_status()

    # -- status -------------------------------------------------------------

    def status_payload(self) -> str:
        return json.dumps(
            {
                "running": self.runtime.is_running(),
                "free_heap": self.runtime.free_heap(),
            },
            separators=(",", ":"),
        )

    def broadcast_status(self) -> None:
        self.status_hub.broadcast_text(self.status_payload())

    def _status_loop(self) -> None:
        while not self._stop.wait(1.0):
            self.broadcast_status()

    def _status_on_open(self, client) -> None:
        try:
            client.send_text(self.status_payload())
        except Exception:
            pass

    # -- filesystem ---------------------------------------------------------

    def _resolve(self, raw: str | None) -> Path | None:
        if raw is None:
            return None
        name = raw.strip().lstrip("/")
        if not name or name in (".", ".."):
            return None
        if "/" in name or "\\" in name or "\x00" in name:
            return None
        path = (self.data_dir / name).resolve()
        try:
            path.relative_to(self.data_dir)
        except ValueError:
            return None
        return path

    def list_files(self) -> list[dict[str, str]]:
        with self._file_lock:
            names = sorted(
                entry.name
                for entry in self.data_dir.iterdir()
                if entry.is_file()
            )
        return [{"name": name} for name in names]

    def read_file(self, raw: str | None) -> str:
        path = self._resolve(raw)
        if path is None:
            return ""
        with self._file_lock:
            if not path.is_file():
                return ""
            return path.read_text(encoding="utf-8", errors="replace")

    def write_file(self, raw: str | None, content: str) -> bool:
        path = self._resolve(raw or "/main.lua")
        if path is None:
            return False
        with self._file_lock:
            try:
                path.write_text(content, encoding="utf-8")
                return True
            except OSError as exc:
                self.on_log(f"cannot write {path}: {exc}")
                return False

    def create_file(self, raw: str | None) -> bool:
        path = self._resolve(raw)
        if path is None:
            return False
        with self._file_lock:
            try:
                path.write_text("", encoding="utf-8")
                return True
            except OSError as exc:
                self.on_log(f"cannot create {path}: {exc}")
                return False

    def delete_file(self, raw: str | None) -> bool:
        path = self._resolve(raw)
        if path is None:
            return False
        with self._file_lock:
            try:
                path.unlink()
                return True
            except FileNotFoundError:
                return False
            except OSError as exc:
                self.on_log(f"cannot delete {path}: {exc}")
                return False

    def index_html(self) -> bytes | None:
        path = self.data_dir / "index.html"
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            return None

        # The firmware hardcodes the WebSocket ports; rewrite them so the
        # stock data/index.html works with configurable local ports.
        text = re.sub(
            r'(\+\s*":)82(/")',
            lambda m: f"{m.group(1)}{self.args.status_port}{m.group(2)}",
            text,
        )
        text = re.sub(
            r'(\+\s*":)81(")',
            lambda m: f"{m.group(1)}{self.args.lua_port}{m.group(2)}",
            text,
        )
        return text.encode("utf-8")

    # -- actions ------------------------------------------------------------

    def run_lua(self, code: str) -> None:
        self.on_log(f"running Lua ({len(code)} bytes)")
        if self.args.verbose:
            self.on_log("code:\n" + code)
        self.runtime.run(code)

    def stop_lua(self) -> None:
        self.on_log("stopping Lua")
        self.runtime.stop()

    # -- lifecycle ----------------------------------------------------------

    def start(self) -> None:
        address = (self.args.host, self.args.http_port)
        try:
            self.http_server = WebIDEHTTPServer(address, WebIDEHandler, self)
            self.lua_server = WebSocketServer(
                (self.args.host, self.args.lua_port),
                self.lua_hub,
                log=self.on_log,
            )
            self.status_server = WebSocketServer(
                (self.args.host, self.args.status_port),
                self.status_hub,
                on_open=self._status_on_open,
                log=self.on_log,
            )
        except Exception:
            for server in (self.http_server, self.lua_server, self.status_server):
                if server is not None:
                    try:
                        server.server_close()
                    except Exception:
                        pass
            self.http_server = None
            self.lua_server = None
            self.status_server = None
            raise

        threading.Thread(
            target=self.http_server.serve_forever,
            kwargs={"poll_interval": 0.2},
            name="webide-http",
            daemon=True,
        ).start()
        threading.Thread(
            target=self.lua_server.serve_forever,
            kwargs={"poll_interval": 0.2},
            name="webide-lua-ws",
            daemon=True,
        ).start()
        threading.Thread(
            target=self.status_server.serve_forever,
            kwargs={"poll_interval": 0.2},
            name="webide-status-ws",
            daemon=True,
        ).start()
        self._status_thread = threading.Thread(
            target=self._status_loop,
            name="webide-status",
            daemon=True,
        )
        self._status_thread.start()

        shown_host = "127.0.0.1" if self.args.host in ("0.0.0.0", "::") else self.args.host
        print("Pico web IDE emulator", flush=True)
        print(f"  UI:        http://{shown_host}:{self.args.http_port}/", flush=True)
        print(f"  Lua WS:    ws://{shown_host}:{self.args.lua_port}/", flush=True)
        print(f"  Status WS: ws://{shown_host}:{self.args.status_port}/", flush=True)
        print(f"  Data dir:  {self.data_dir}", flush=True)
        print(f"  Lua:       {self.args.lua}", flush=True)
        print("Press Ctrl+C to stop.", flush=True)

    def shutdown(self) -> None:
        with self._shutdown_lock:
            if self._shutting_down:
                return
            self._shutting_down = True

        self.on_log("shutting down")
        self._stop.set()
        try:
            self.runtime.stop()
        except Exception:
            pass
        self.lua_hub.close_all()
        self.status_hub.close_all()

        for server in (self.http_server, self.lua_server, self.status_server):
            if server is None:
                continue
            try:
                server.shutdown()
            except Exception:
                pass
        for server in (self.http_server, self.lua_server, self.status_server):
            if server is None:
                continue
            try:
                server.server_close()
            except Exception:
                pass


class WebIDEHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    block_on_close = False

    def __init__(self, address, handler, app: WebIDE) -> None:
        super().__init__(address, handler)
        self.app = app


class WebIDEHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "PicoWebIDE/1.0"

    def log_message(self, fmt: str, *args) -> None:
        self.server.app.on_log("http: " + (fmt % args))

    def _send(
        self,
        status: int,
        body: bytes,
        content_type: str = "text/plain; charset=utf-8",
    ) -> None:
        self.send_response(status)
        if status != 204:
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body and status != 204:
            self.wfile.write(body)

    def _send_text(
        self,
        status: int,
        text: str,
        content_type: str = "text/plain; charset=utf-8",
    ) -> None:
        self._send(status, text.encode("utf-8"), content_type)

    def _query_path(self, parsed) -> str:
        return parse_qs(parsed.query).get("path", [""])[0]

    def do_GET(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path
        app = self.server.app

        if path == "/":
            html = app.index_html()
            if html is None:
                self._send_text(404, "index.html not found")
            else:
                self._send(200, html, "text/html; charset=utf-8")
            return

        if path == "/list_files":
            body = json.dumps(
                app.list_files(), separators=(",", ":"), ensure_ascii=False
            ).encode("utf-8")
            self._send(200, body, "application/json; charset=utf-8")
            return

        if path == "/read":
            try:
                text = app.read_file(self._query_path(parsed))
            except OSError:
                self._send_text(500, "Error opening file")
                return
            self._send_text(200, text)
            return

        if path == "/favicon.ico":
            self._send(204, b"")
            return

        self._send_text(404, "Not found")

    def do_POST(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path
        app = self.server.app

        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            length = 0
        body = self.rfile.read(length) if length > 0 else b""

        if path == "/upload":
            raw = self._query_path(parsed) or "/main.lua"
            content = body.decode("utf-8", "replace")
            ok = app.write_file(raw, content)
            self._send_text(200 if ok else 500, "Saved" if ok else "Error")
            return

        if path == "/create":
            ok = app.create_file(self._query_path(parsed))
            self._send_text(200 if ok else 500, "OK" if ok else "Error")
            return

        if path == "/delete":
            ok = app.delete_file(self._query_path(parsed))
            self._send_text(200 if ok else 500, "OK" if ok else "Error")
            return

        if path == "/run":
            code = body.decode("utf-8", "replace")
            try:
                app.run_lua(code)
            except Exception as exc:
                app.on_log(f"run failed: {exc}")
                self._send_text(500, "Error")
                return
            self._send_text(200, "OK")
            return

        if path == "/stop":
            app.stop_lua()
            self._send_text(200, "Stop Issued")
            return

        self._send_text(404, "Not found")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Emulate the Pico Lua web IDE (HTTP + Lua/status WebSockets).",
    )
    parser.add_argument(
        "--host",
        default="127.0.0.1",
        help="address to bind (default: 127.0.0.1; use 0.0.0.0 for LAN access)",
    )
    parser.add_argument("--http-port", type=int, default=8080)
    parser.add_argument("--lua-port", type=int, default=8081)
    parser.add_argument("--status-port", type=int, default=8082)
    parser.add_argument(
        "--data-dir",
        default=str(ROOT_DIR / "data"),
        help="directory used as the emulated LittleFS (default: ./data)",
    )
    parser.add_argument(
        "--lua",
        default=None,
        help="Lua 5.4 interpreter (default: $WEBIDE_LUA or lua from PATH)",
    )
    parser.add_argument(
        "--llm-url",
        default=os.environ.get("WEBIDE_LLM_URL", DEFAULT_LLM_URL),
        help="URL used by agentic.send()",
    )
    parser.add_argument(
        "--llm-model",
        default=os.environ.get("WEBIDE_LLM_MODEL", DEFAULT_LLM_MODEL),
        help="model sent by agentic.send()",
    )
    parser.add_argument(
        "--loop-delay-ms",
        type=float,
        default=10.0,
        help="idle delay between loop() calls (default: 10 ms)",
    )
    parser.add_argument(
        "--http-timeout",
        type=float,
        default=30.0,
        help="timeout for agentic HTTP requests (default: 30 s)",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="log the full Lua source when Run is pressed",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if not args.lua:
        args.lua = find_lua()
    if not args.lua:
        print(
            "error: no Lua interpreter found.\n"
            "Run `nix develop` in this repository first, or install Lua 5.4\n"
            "and pass --lua /path/to/lua (or set WEBIDE_LUA).",
            file=sys.stderr,
        )
        return 2
    if not Path(args.lua).exists() and shutil.which(args.lua) is None:
        print(f"error: Lua interpreter not found: {args.lua}", file=sys.stderr)
        return 2
    if not SHIM_PATH.is_file():
        print(f"error: missing Lua shim: {SHIM_PATH}", file=sys.stderr)
        return 2

    ports = [args.http_port, args.lua_port, args.status_port]
    if len(set(ports)) != 3:
        parser.error("--http-port, --lua-port and --status-port must differ")
    for port in ports:
        if not (1 <= port <= 65535):
            parser.error(f"invalid port: {port}")

    app = WebIDE(args)
    try:
        app.start()
    except OSError as exc:
        print(f"error: cannot start server: {exc}", file=sys.stderr)
        app.shutdown()
        return 1

    stop_event = threading.Event()

    def handle_signal(signum, frame) -> None:
        stop_event.set()

    signal.signal(signal.SIGINT, handle_signal)
    signal.signal(signal.SIGTERM, handle_signal)

    try:
        while not stop_event.is_set():
            signal.pause()
    finally:
        app.shutdown()
    return 0
