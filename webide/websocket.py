"""Small dependency-free WebSocket server used by the emulator."""

from __future__ import annotations

import base64
import hashlib
import socket
import struct
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
MAX_FRAME = 4 * 1024 * 1024


def encode_frame(opcode: int, payload: bytes) -> bytes:
    header = bytearray()
    header.append(0x80 | (opcode & 0x0F))
    length = len(payload)
    if length < 126:
        header.append(length)
    elif length < 65536:
        header.append(126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(127)
        header.extend(struct.pack("!Q", length))
    return bytes(header) + payload


class Hub:
    """Set of connected clients that can be broadcast to."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._clients: set[WSConnection] = set()

    def add(self, client: "WSConnection") -> None:
        with self._lock:
            self._clients.add(client)

    def remove(self, client: "WSConnection") -> None:
        with self._lock:
            self._clients.discard(client)

    def broadcast_text(self, text: str) -> None:
        data = encode_frame(0x1, text.encode("utf-8", "replace"))
        with self._lock:
            clients = list(self._clients)
        for client in clients:
            try:
                client.send_raw(data)
            except Exception:
                self.remove(client)
                client.close()

    def close_all(self) -> None:
        with self._lock:
            clients = list(self._clients)
            self._clients.clear()
        for client in clients:
            client.close()

    def __len__(self) -> int:
        with self._lock:
            return len(self._clients)


class WSConnection:
    def __init__(self, sock: socket.socket, rfile, hub: Hub) -> None:
        self.sock = sock
        self.rfile = rfile
        self.hub = hub
        self._send_lock = threading.Lock()
        self._closed = False

    def send_text(self, text: str) -> None:
        self.send_raw(encode_frame(0x1, text.encode("utf-8", "replace")))

    def send_raw(self, data: bytes) -> None:
        with self._send_lock:
            if self._closed:
                raise ConnectionError("websocket is closed")
            self.sock.sendall(data)

    def close(self, code: int = 1000) -> None:
        with self._send_lock:
            if self._closed:
                return
            self._closed = True
            try:
                self.sock.sendall(encode_frame(0x8, struct.pack("!H", code)))
            except Exception:
                pass
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def _read_exact(self, count: int) -> bytes:
        data = b""
        while len(data) < count:
            chunk = self.rfile.read(count - len(data))
            if not chunk:
                return b""
            data += chunk
        return data

    def read_loop(self) -> None:
        try:
            while not self._closed:
                header = self._read_exact(2)
                if len(header) < 2:
                    break
                first, second = header
                opcode = first & 0x0F
                masked = bool(second & 0x80)
                length = second & 0x7F
                if length == 126:
                    raw = self._read_exact(2)
                    if len(raw) < 2:
                        break
                    length = struct.unpack("!H", raw)[0]
                elif length == 127:
                    raw = self._read_exact(8)
                    if len(raw) < 8:
                        break
                    length = struct.unpack("!Q", raw)[0]

                if length > MAX_FRAME:
                    self.close(1009)
                    break

                if masked:
                    mask = self._read_exact(4)
                    if len(mask) < 4:
                        break
                else:
                    mask = b"\x00\x00\x00\x00"

                payload = self._read_exact(length)
                if len(payload) < length:
                    break
                if masked:
                    payload = bytes(
                        byte ^ mask[index % 4]
                        for index, byte in enumerate(payload)
                    )

                if opcode == 0x8:  # close
                    self.close()
                    break
                elif opcode == 0x9:  # ping
                    self.send_raw(encode_frame(0xA, payload))
                elif opcode == 0xA:  # pong
                    pass
                # Text/binary/continuation frames from the UI are ignored.
        except (OSError, ValueError):
            pass
        finally:
            self.close()


class WebSocketHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "PicoWebIDE/1.0"

    def log_message(self, fmt: str, *args) -> None:
        logger = getattr(self.server, "log", None)
        if logger is not None:
            logger("websocket: " + (fmt % args))

    def do_GET(self) -> None:
        if self.headers.get("Upgrade", "").lower() != "websocket":
            self.send_error(426, "WebSocket upgrade required")
            return

        key = self.headers.get("Sec-WebSocket-Key")
        version = self.headers.get("Sec-WebSocket-Version")
        if not key or version != "13":
            self.send_error(400, "Bad WebSocket handshake")
            return

        accept = base64.b64encode(
            hashlib.sha1((key + GUID).encode("ascii")).digest()
        ).decode("ascii")

        self.send_response_only(101)
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        offered = self.headers.get("Sec-WebSocket-Protocol")
        if offered:
            protocol = offered.split(",")[0].strip()
            if protocol:
                self.send_header("Sec-WebSocket-Protocol", protocol)
        self.end_headers()
        self.close_connection = True

        client = WSConnection(self.connection, self.rfile, self.server.hub)
        self.server.hub.add(client)
        try:
            on_open = getattr(self.server, "on_open", None)
            if on_open is not None:
                on_open(client)
            client.read_loop()
        finally:
            self.server.hub.remove(client)
            client.close()


class WebSocketServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True
    block_on_close = False

    def __init__(self, address, hub: Hub, on_open=None, log=None) -> None:
        super().__init__(address, WebSocketHandler)
        self.hub = hub
        self.on_open = on_open
        self.log = log
