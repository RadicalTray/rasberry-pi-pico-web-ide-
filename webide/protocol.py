"""Helpers for talking to the Lua shim.

Lua -> Python messages are JSON.  Python -> Lua replies are tiny Lua chunks
(`return {id = 1, ok = true, value = ...}`), which avoids needing a JSON
parser inside the sandbox.
"""

from __future__ import annotations

import math
from typing import Any


def lua_quote(value: str) -> str:
    """Return a Lua string literal for *value*."""
    out = ['"']
    for ch in value:
        code = ord(ch)
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\r":
            out.append("\\r")
        elif ch == "\t":
            out.append("\\t")
        elif code < 32 or code == 127:
            out.append(f"\\{code:03d}")
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


def lua_literal(value: Any) -> str:
    """Convert a JSON-compatible Python value to a Lua literal."""
    if value is None:
        return "nil"
    if value is True:
        return "true"
    if value is False:
        return "false"
    if isinstance(value, int):
        return str(value)
    if isinstance(value, float):
        if math.isnan(value) or math.isinf(value):
            return "nil"
        return repr(value)
    if isinstance(value, str):
        return lua_quote(value)
    if isinstance(value, (list, tuple)):
        return "{" + ",".join(lua_literal(item) for item in value) + "}"
    if isinstance(value, dict):
        parts = []
        for key, item in value.items():
            parts.append(f"[{lua_quote(str(key))}]={lua_literal(item)}")
        return "{" + ",".join(parts) + "}"
    return "nil"


def lua_response(request_id: int, ok: bool = True, **fields: Any) -> str:
    """Build the one-line Lua chunk sent back to the shim."""
    parts = [f"id={lua_literal(request_id)}", f"ok={lua_literal(ok)}"]
    for key, value in fields.items():
        parts.append(f"{key}={lua_literal(value)}")
    return "return {" + ",".join(parts) + "}"
