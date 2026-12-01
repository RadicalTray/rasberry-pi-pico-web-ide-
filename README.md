# Pico Lua Web IDE — local emulator

This is a small, dependency-light Python emulator of the Raspberry Pi Pico
web IDE in this repository.  It serves the existing `data/index.html` UI,
speaks the same HTTP and WebSocket protocols, and runs Lua in a real Lua 5.4
interpreter while emulating the device API.

It is intended for working on the editor and Lua scripts on a normal Linux
machine (NixOS in this repo) without a Pico attached.

## Run

```sh
nix develop
python3 -m webide
```

Then open <http://127.0.0.1:8080/>.

The flake provides Python 3 and Lua 5.4.  If you already have Lua 5.4 in your
`PATH`, you can skip `nix develop` and run `python3 -m webide` directly.

### Options

```text
--host 127.0.0.1       bind address (use 0.0.0.0 for LAN access)
--http-port 8080       HTTP / editor port
--lua-port 8081        Lua output WebSocket
--status-port 8082     running / free-heap status WebSocket
--data-dir ./data      directory used as the emulated LittleFS
--lua PATH             Lua 5.4 interpreter (or $WEBIDE_LUA)
--llm-url URL          URL used by agentic.send()
--llm-model MODEL      model sent by agentic.send()
--loop-delay-ms 10     idle delay between loop() calls
--http-timeout 30      timeout for agentic HTTP requests
--verbose              log the full Lua source on Run
```

The firmware hardcodes WebSocket ports 81 and 82.  The emulator rewrites those
two references in the served HTML to the configured ports, so the stock
`data/index.html` works unchanged on disk.

## What is emulated

HTTP endpoints match `src/server.cpp`:

| Endpoint | Behaviour |
| --- | --- |
| `GET /` | serves `data/index.html` |
| `GET /list_files` | JSON list of files in the data directory |
| `GET /read?path=/main.lua` | returns file contents (empty if missing) |
| `POST /upload?path=/main.lua` | saves the request body |
| `POST /create?path=/new.lua` | creates/truncates a file |
| `POST /delete?path=/new.lua` | deletes a file |
| `POST /run` | runs the request body as Lua |
| `POST /stop` | stops the current Lua program |

Lua output WebSocket (`--lua-port`) sends the same JSON objects as the
firmware: `{"type":"data"}`, `{"type":"error"}` and `{"type":"status"}`.
The status WebSocket (`--status-port`) sends `{"running":bool,"free_heap":n}`
once per second (and immediately on connect).

The Lua API mirrors `src/lua_stuff.cpp`, `src/lua_lib/mcp.cpp` and
`src/lua_lib/sen66.cpp`:

- `print(...)`, `delay(ms)`
- `pinMode`, `digitalWrite`, `digitalRead`, `analogWrite`, `analogRead`,
  `getPinMode`
- `HIGH`, `LOW`, `LED_BUILTIN`, `INPUT`, `OUTPUT`, `INPUT_PULLUP`,
  `INPUT_PULLDOWN`
- `status.update(table)`
- `agentic.send(messages, opts)` returning `{handle=..., wait=...}`
- `mcp.begin/pinMode/digitalWrite/digitalRead/writePort/readPort/write/read/
  writeRegister/readRegister`
- `sen66.beginI2C/read`

### Emulation differences

- GPIO state lives in memory in the Lua process.  `analogRead()` returns `0`;
  `INPUT_PULLUP` reads as `1`.
- `delay()` really sleeps, but `loop()` is throttled by `--loop-delay-ms`
  (default 10 ms) instead of spinning as fast as the Pico can.
- The MCP23017 and SEN66 are simulated.  The SEN66 returns plausible changing
  integer values; the MCP23017 keeps its registers and latch bits in memory.
- MQTT publishing is not implemented.
- `agentic.send()` performs a real HTTP POST to `--llm-url` (the original
  hardcoded endpoint by default) and returns the parsed JSON.  Network errors
  produce `nil`, matching the firmware's failed-deserialization behaviour.
- The Chat panel in the stock UI still talks to its own hardcoded AI endpoint;
  only the Lua `agentic` API uses `--llm-url`.
- Lua runs as a child process.  Stop kills it, so a stuck `while true do end`
  can always be interrupted.

## Security

The editor runs arbitrary Lua code as your user.  The default bind address is
`127.0.0.1`; only use `--host 0.0.0.0` on a trusted network.

## Layout

```text
webide/
  __main__.py       `python3 -m webide`
  server.py         HTTP server, file API, status broadcaster
  websocket.py      small WebSocket implementation
  lua_runtime.py    Lua process, HTTP request pool, device callbacks
  lua_shim.lua      Lua-side Arduino/agentic/MCP/SEN66 API
  protocol.py       Python -> Lua literal responses
flake.nix           Python 3 + Lua 5.4 dev shell
```
