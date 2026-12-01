-- Lua side of the Pico web IDE emulator.
--
-- The Python server starts this script with the path to the user's Lua file
-- as arg[1].  Requests are sent to Python as JSON lines on a dedicated pipe
-- (fd from $WEBIDE_FD).  Python answers with a Lua chunk of the form
--     return {id = 1, ok = true, ...}
-- which is loaded and executed here.  Using Lua chunks for the response
-- avoids needing a JSON parser in Lua.

local function fatal(msg)
    io.stderr:write("webide: ", tostring(msg), "\n")
    os.exit(1)
end

local fd = tonumber(os.getenv("WEBIDE_FD") or "")
if not fd then
    fatal("WEBIDE_FD is not set")
end

local protocol_out, open_err = io.open("/proc/self/fd/" .. fd, "w")
if not protocol_out then
    fatal("cannot open protocol fd: " .. tostring(open_err))
end
protocol_out:setvbuf("line")

-- Keep the protocol's stdin private so user code cannot steal responses.
local protocol_in = io.stdin
local devnull = io.open("/dev/null", "r")
if devnull then
    io.stdin = devnull
    io.input(devnull)
end

local code_path = arg[1]
if not code_path then
    fatal("missing code path")
end

-- ---------------------------------------------------------------------------
-- Tiny JSON encoder (Lua -> Python)
-- ---------------------------------------------------------------------------

local function json_quote(s)
    local out = { '"' }
    for i = 1, #s do
        local b = s:byte(i)
        if b == 34 then
            out[#out + 1] = '\\"'
        elseif b == 92 then
            out[#out + 1] = "\\\\"
        elseif b == 10 then
            out[#out + 1] = "\\n"
        elseif b == 13 then
            out[#out + 1] = "\\r"
        elseif b == 9 then
            out[#out + 1] = "\\t"
        elseif b < 32 then
            out[#out + 1] = string.format("\\u%04x", b)
        else
            out[#out + 1] = string.char(b)
        end
    end
    out[#out + 1] = '"'
    return table.concat(out)
end

local function array_length(t)
    local n = 0
    for k in pairs(t) do
        if type(k) ~= "number" or k < 1 or k % 1 ~= 0 then
            return nil
        end
        if k > n then
            n = k
        end
    end
    for i = 1, n do
        if t[i] == nil then
            return nil
        end
    end
    return n
end

local function json_encode(value, seen)
    local tv = type(value)
    if value == nil then
        return "null"
    elseif tv == "boolean" then
        return value and "true" or "false"
    elseif tv == "number" then
        if value ~= value or value == math.huge or value == -math.huge then
            return "null"
        end
        if math.type(value) == "integer" then
            return string.format("%d", value)
        end
        return string.format("%.17g", value)
    elseif tv == "string" then
        return json_quote(value)
    elseif tv == "table" then
        seen = seen or {}
        if seen[value] then
            error("cannot encode a cyclic table", 0)
        end
        seen[value] = true
        local n = array_length(value)
        local parts = {}
        if n ~= nil then
            for i = 1, n do
                parts[#parts + 1] = json_encode(value[i], seen)
            end
            seen[value] = nil
            return "[" .. table.concat(parts, ",") .. "]"
        end
        for k, v in pairs(value) do
            local kt = type(k)
            if kt == "string" then
                parts[#parts + 1] = json_quote(k) .. ":" .. json_encode(v, seen)
            elseif kt == "number" then
                parts[#parts + 1] = json_quote(tostring(k)) .. ":" .. json_encode(v, seen)
            else
                error("cannot encode a table with " .. kt .. " keys", 0)
            end
        end
        seen[value] = nil
        return "{" .. table.concat(parts, ",") .. "}"
    else
        -- functions, userdata, threads are ignored, like the C++ bridge
        return "null"
    end
end

-- ---------------------------------------------------------------------------
-- Request / response plumbing
-- ---------------------------------------------------------------------------

local next_id = 0

local function request(tbl)
    next_id = next_id + 1
    tbl.id = next_id
    protocol_out:write(json_encode(tbl), "\n")
    protocol_out:flush()

    local line = protocol_in:read("*l")
    if not line then
        os.exit(1)
    end

    local chunk, load_err = load(line, "=webide-response", "t", {})
    if not chunk then
        fatal("bad response from server: " .. tostring(load_err))
    end
    local ok, resp = pcall(chunk)
    if not ok then
        fatal("bad response from server: " .. tostring(resp))
    end
    if type(resp) ~= "table" then
        fatal("bad response from server: not a table")
    end
    if resp.id ~= tbl.id then
        fatal("response id mismatch")
    end
    if not resp.ok then
        error(resp.error or "webide request failed", 2)
    end
    return resp
end

local function report_error(msg)
    pcall(request, { op = "error", text = tostring(msg) })
end

local function log(msg)
    pcall(request, { op = "log", text = tostring(msg) })
end

-- ---------------------------------------------------------------------------
-- Arduino-like globals
-- ---------------------------------------------------------------------------

local GPIO_MIN, GPIO_MAX = 20, 29

local function check_gpio(pin, argn)
    if type(pin) ~= "number" or pin % 1 ~= 0 then
        error("bad argument #" .. tostring(argn) .. " (integer expected, got " ..
              type(pin) .. ")", 3)
    end
    if pin < GPIO_MIN or GPIO_MAX < pin then
        error("Only GPIO 20 - 29 can be accessed! Got " .. tostring(pin), 3)
    end
end

local function check_number(value, argn, fname)
    if type(value) ~= "number" then
        error("bad argument #" .. tostring(argn) .. " to '" .. fname ..
              "' (number expected, got " .. type(value) .. ")", 3)
    end
end

local pin_modes = {}
local pin_outputs = {}
local pin_pwm = {}

function pinMode(pin, mode)
    check_gpio(pin, 1)
    check_number(mode, 2, "pinMode")
    pin_modes[pin] = mode
end

function digitalWrite(pin, value)
    check_gpio(pin, 1)
    check_number(value, 2, "digitalWrite")
    pin_outputs[pin] = value ~= 0 and 1 or 0
    pin_pwm[pin] = nil
end

function analogWrite(pin, value)
    check_gpio(pin, 1)
    check_number(value, 2, "analogWrite")
    value = math.floor(value)
    if value < 0 then value = 0 end
    if value > 255 then value = 255 end
    pin_pwm[pin] = value
end

function digitalRead(pin)
    check_gpio(pin, 1)
    local mode = pin_modes[pin] or INPUT
    if mode == OUTPUT then
        if pin_pwm[pin] ~= nil then
            return pin_pwm[pin] > 0 and 1 or 0
        end
        return pin_outputs[pin] or 0
    elseif mode == INPUT_PULLUP then
        return 1
    elseif mode == INPUT_PULLDOWN then
        return 0
    else
        return 0
    end
end

function analogRead(pin)
    check_gpio(pin, 1)
    -- No real ADC in the emulator; a steady zero is the least surprising.
    return 0
end

function getPinMode(pin)
    check_gpio(pin, 1)
    return pin_modes[pin] or INPUT
end

function delay(ms)
    check_number(ms, 1, "delay")
    request({ op = "delay", ms = ms })
end

function print(...)
    local n = select("#", ...)
    local parts = {}
    for i = 1, n do
        local v = select(i, ...)
        local tv = type(v)
        -- Match the C++ bridge: lua_tostring() only handles strings/numbers.
        if tv == "string" or tv == "number" then
            parts[#parts + 1] = tostring(v)
        end
    end
    request({ op = "print", text = table.concat(parts, "\t") .. "\n" })
end

status = {
    update = function(tbl)
        if type(tbl) ~= "table" then
            error("bad argument #1 to 'update' (table expected, got " ..
                  type(tbl) .. ")", 2)
        end
        request({ op = "status", data = tbl })
    end,
}

-- ---------------------------------------------------------------------------
-- agentic HTTP API
-- ---------------------------------------------------------------------------

local function agentic_wait(self)
    if type(self) ~= "table" then
        error("bad argument #1 to 'wait' (table expected, got " ..
              type(self) .. ")", 2)
    end
    if type(self.handle) ~= "number" then
        error("bad argument #1 to 'wait' (table expected)", 2)
    end
    local resp = request({ op = "http_wait", handle = self.handle })
    return resp.value
end

agentic = {
    send = function(messages, opts)
        if type(messages) ~= "table" then
            error("bad argument #1 to 'send' (table expected, got " ..
                  type(messages) .. ")", 2)
        end
        if type(opts) ~= "table" then
            error("bad argument #2 to 'send' (table expected, got " ..
                  type(opts) .. ")", 2)
        end
        local resp = request({
            op = "http_send",
            messages = messages,
            opts = opts,
        })
        return { handle = resp.handle, wait = agentic_wait }
    end,
}

-- ---------------------------------------------------------------------------
-- MCP23017 emulation
-- ---------------------------------------------------------------------------

local MCP_REGISTER_NAMES = {
    IODIR_A = true, IODIR_B = true,
    IPOL_A = true, IPOL_B = true,
    GPINTEN_A = true, GPINTEN_B = true,
    DEFVAL_A = true, DEFVAL_B = true,
    INTCON_A = true, INTCON_B = true,
    IOCON = true,
    GPPU_A = true, GPPU_B = true,
    INTF_A = true, INTF_B = true,
    INTCAP_A = true, INTCAP_B = true,
    GPIO_A = true, GPIO_B = true,
    OLAT_A = true, OLAT_B = true,
}

local mcp_ready = false
local mcp_addr = nil
local mcp_iodir = 0xFFFF
local mcp_ipol = 0
local mcp_gppu = 0
local mcp_latch = 0
local mcp_inputs = 0
local mcp_regs = {}

local function mcp_reset()
    mcp_iodir = 0xFFFF
    mcp_ipol = 0
    mcp_gppu = 0
    mcp_latch = 0
    mcp_inputs = 0
    mcp_regs = {
        IODIR_A = 0xFF, IODIR_B = 0xFF,
        IPOL_A = 0, IPOL_B = 0,
        GPINTEN_A = 0, GPINTEN_B = 0,
        DEFVAL_A = 0, DEFVAL_B = 0,
        INTCON_A = 0, INTCON_B = 0,
        IOCON = 0x20,
        GPPU_A = 0, GPPU_B = 0,
        INTF_A = 0, INTF_B = 0,
        INTCAP_A = 0, INTCAP_B = 0,
        GPIO_A = 0, GPIO_B = 0,
        OLAT_A = 0, OLAT_B = 0,
    }
end

local function mcp_check_ready()
    if not mcp_ready then
        error("MCP23017 uninitialized, call mcp.begin() first", 3)
    end
end

local function mcp_check_pin(pin)
    if type(pin) ~= "number" or pin % 1 ~= 0 then
        error("bad argument #1 (integer expected, got " .. type(pin) .. ")", 3)
    end
    if pin < 0 or 15 < pin then
        error("MCP23017 pins go from 0 to 15! Got " .. tostring(pin), 3)
    end
end

local function mcp_check_port(port)
    if type(port) == "string" then
        local upper = port:upper()
        if upper == "A" then return 0 end
        if upper == "B" then return 1 end
    elseif type(port) == "number" then
        if port == 0 then return 0 end
        if port == 1 then return 1 end
    end
    error("Invalid port, expected 'A'/'B' or 0/1", 3)
end

local function mcp_reg_name(name)
    if type(name) ~= "string" then
        error('Register should be a name string like "IODIR_A"', 3)
    end
    local upper = name:upper()
    if MCP_REGISTER_NAMES[upper] then
        return upper
    end
    error('Unknown register "' .. name .. '"', 3)
end

local function mcp_gpio_value()
    local inputs = mcp_inputs | (mcp_gppu & mcp_iodir)
    local outputs = mcp_latch & (~mcp_iodir & 0xFFFF)
    local value = (inputs & mcp_iodir) | outputs
    value = value ~ (mcp_ipol & mcp_iodir)
    return value & 0xFFFF
end

local function mcp_store_register(name, value)
    value = value & 0xFF
    mcp_regs[name] = value
    -- Port A is the low byte and port B is the high byte, matching
    -- MCP23017::write()/read() in the Arduino library.
    if name == "IODIR_A" then
        mcp_iodir = (mcp_iodir & 0xFF00) | value
    elseif name == "IODIR_B" then
        mcp_iodir = (mcp_iodir & 0x00FF) | (value << 8)
    elseif name == "IPOL_A" then
        mcp_ipol = (mcp_ipol & 0xFF00) | value
    elseif name == "IPOL_B" then
        mcp_ipol = (mcp_ipol & 0x00FF) | (value << 8)
    elseif name == "GPPU_A" then
        mcp_gppu = (mcp_gppu & 0xFF00) | value
    elseif name == "GPPU_B" then
        mcp_gppu = (mcp_gppu & 0x00FF) | (value << 8)
    elseif name == "OLAT_A" or name == "GPIO_A" then
        mcp_latch = (mcp_latch & 0xFF00) | value
        mcp_regs.OLAT_A = value
        mcp_regs.GPIO_A = value
    elseif name == "OLAT_B" or name == "GPIO_B" then
        mcp_latch = (mcp_latch & 0x00FF) | (value << 8)
        mcp_regs.OLAT_B = value
        mcp_regs.GPIO_B = value
    end
end

local function mcp_read_register(name)
    if name == "GPIO_A" then
        return mcp_gpio_value() & 0xFF
    elseif name == "GPIO_B" then
        return (mcp_gpio_value() >> 8) & 0xFF
    elseif name == "OLAT_A" then
        return mcp_latch & 0xFF
    elseif name == "OLAT_B" then
        return (mcp_latch >> 8) & 0xFF
    elseif name == "IODIR_A" then
        return mcp_iodir & 0xFF
    elseif name == "IODIR_B" then
        return (mcp_iodir >> 8) & 0xFF
    elseif name == "IPOL_A" then
        return mcp_ipol & 0xFF
    elseif name == "IPOL_B" then
        return (mcp_ipol >> 8) & 0xFF
    elseif name == "GPPU_A" then
        return mcp_gppu & 0xFF
    elseif name == "GPPU_B" then
        return (mcp_gppu >> 8) & 0xFF
    end
    return mcp_regs[name] or 0
end

mcp_reset()

mcp = {
    begin = function(sda, scl, addr)
        check_gpio(sda, 1)
        check_gpio(scl, 2)
        if sda % 4 ~= 0 and sda % 4 ~= 2 then
            error("Invalid SDA Pin (got SCL)", 2)
        end
        if scl % 4 ~= 1 and scl % 4 ~= 3 then
            error("Invalid SCL Pin (got SDA)", 2)
        end
        if not ((sda % 4 == 0 and scl % 4 == 1) or
                (sda % 4 == 2 and scl % 4 == 3)) then
            error("SDA and SCL on different I2C", 2)
        end
        if addr == nil then
            addr = 0x20
        end
        if type(addr) ~= "number" or addr < 0x20 or 0x27 < addr then
            error("Invalid MCP23017 address, use 0x20 - 0x27", 2)
        end
        mcp_reset()
        mcp_ready = true
        mcp_addr = addr
        log(string.format("Initialized MCP23017 (emulated) at address 0x%02X", addr))
    end,

    pinMode = function(pin, mode, inverted)
        mcp_check_ready()
        mcp_check_pin(pin)
        check_number(mode, 2, "mcp.pinMode")
        if inverted ~= nil then
            check_number(inverted, 3, "mcp.pinMode")
            inverted = inverted ~= 0
        else
            inverted = false
        end
        local bit = 1 << pin
        if mode == INPUT or mode == INPUT_PULLUP then
            mcp_iodir = mcp_iodir | bit
        else
            mcp_iodir = mcp_iodir & ~bit
        end
        if mode == INPUT_PULLUP then
            mcp_gppu = mcp_gppu | bit
        else
            mcp_gppu = mcp_gppu & ~bit
        end
        if inverted then
            mcp_ipol = mcp_ipol | bit
        else
            mcp_ipol = mcp_ipol & ~bit
        end
        mcp_regs.IODIR_A = mcp_iodir & 0xFF
        mcp_regs.IODIR_B = (mcp_iodir >> 8) & 0xFF
        mcp_regs.GPPU_A = mcp_gppu & 0xFF
        mcp_regs.GPPU_B = (mcp_gppu >> 8) & 0xFF
        mcp_regs.IPOL_A = mcp_ipol & 0xFF
        mcp_regs.IPOL_B = (mcp_ipol >> 8) & 0xFF
    end,

    digitalWrite = function(pin, state)
        mcp_check_ready()
        mcp_check_pin(pin)
        check_number(state, 2, "mcp.digitalWrite")
        local bit = 1 << pin
        if state ~= 0 then
            mcp_latch = mcp_latch | bit
        else
            mcp_latch = mcp_latch & ~bit
        end
        mcp_regs.OLAT_A = mcp_latch & 0xFF
        mcp_regs.OLAT_B = (mcp_latch >> 8) & 0xFF
    end,

    digitalRead = function(pin)
        mcp_check_ready()
        mcp_check_pin(pin)
        return (mcp_gpio_value() >> pin) & 1
    end,

    writePort = function(port, value)
        mcp_check_ready()
        local p = mcp_check_port(port)
        check_number(value, 2, "mcp.writePort")
        value = value & 0xFF
        if p == 0 then
            mcp_latch = (mcp_latch & 0xFF00) | value
        else
            mcp_latch = (mcp_latch & 0x00FF) | (value << 8)
        end
        mcp_regs.OLAT_A = mcp_latch & 0xFF
        mcp_regs.OLAT_B = (mcp_latch >> 8) & 0xFF
    end,

    readPort = function(port)
        mcp_check_ready()
        local p = mcp_check_port(port)
        local value = mcp_gpio_value()
        if p == 0 then
            return value & 0xFF
        end
        return (value >> 8) & 0xFF
    end,

    write = function(value)
        mcp_check_ready()
        check_number(value, 1, "mcp.write")
        mcp_latch = value & 0xFFFF
        mcp_regs.OLAT_A = mcp_latch & 0xFF
        mcp_regs.OLAT_B = (mcp_latch >> 8) & 0xFF
    end,

    read = function()
        mcp_check_ready()
        return mcp_gpio_value()
    end,

    writeRegister = function(name, value)
        mcp_check_ready()
        local reg = mcp_reg_name(name)
        check_number(value, 2, "mcp.writeRegister")
        mcp_store_register(reg, value)
    end,

    readRegister = function(name)
        mcp_check_ready()
        local reg = mcp_reg_name(name)
        return mcp_read_register(reg)
    end,
}

-- ---------------------------------------------------------------------------
-- Sensirion SEN66 emulation
-- ---------------------------------------------------------------------------

local sen66_ready = false

local function sen66_check_i2c(sda, scl)
    if sda % 4 ~= 0 and sda % 4 ~= 2 then
        error("Invalid SDA Pin (got SCL)", 3)
    end
    if scl % 4 ~= 1 and scl % 4 ~= 3 then
        error("Invalid SCL Pin (got SDA)", 3)
    end
    if not ((sda % 4 == 0 and scl % 4 == 1) or
            (sda % 4 == 2 and scl % 4 == 3)) then
        error("SDA and SCL on different I2C", 3)
    end
end

local function sen66_jitter(base, span)
    local t = os.time()
    return base + math.floor((t * 37 + math.random(0, span - 1)) % span)
end

sen66 = {
    beginI2C = function(sda, scl)
        check_gpio(sda, 1)
        check_gpio(scl, 2)
        sen66_check_i2c(sda, scl)
        sen66_ready = true
        log(string.format(
            "Initialized Sen66 (emulated) SDA=%d SCL=%d, firmware 1.0", sda, scl))
    end,

    read = function()
        if not sen66_ready then
            error("Sen66 I2C uninitialized", 2)
        end
        return {
            ["PM1.0"] = sen66_jitter(4, 12),
            ["PM2.5"] = sen66_jitter(7, 18),
            ["PM4.0"] = sen66_jitter(9, 20),
            ["PM10.0"] = sen66_jitter(11, 24),
            humidity = sen66_jitter(35, 20),
            temperature = sen66_jitter(20, 6),
            VOC = sen66_jitter(60, 80),
            NOx = sen66_jitter(1, 12),
            CO2 = sen66_jitter(420, 160),
        }
    end,
}

-- ---------------------------------------------------------------------------
-- Constants
-- ---------------------------------------------------------------------------

HIGH = 1
LOW = 0
LED_BUILTIN = 25
INPUT = 0
OUTPUT = 1
INPUT_PULLUP = 2
INPUT_PULLDOWN = 3

-- ---------------------------------------------------------------------------
-- Run the user program
-- ---------------------------------------------------------------------------

local file, file_err = io.open(code_path, "rb")
if not file then
    report_error("cannot open program: " .. tostring(file_err))
    os.exit(1)
end
local code = file:read("*a")
file:close()

local chunk, load_err = load(code, "@main.lua", "t", _ENV)
if not chunk then
    report_error(load_err)
    os.exit(1)
end

local ok, run_err = pcall(chunk)
if not ok then
    report_error(run_err)
    os.exit(1)
end

local setup = rawget(_G, "setup")
if type(setup) == "function" then
    local setup_ok, setup_err = pcall(setup)
    if not setup_ok then
        report_error(setup_err)
        os.exit(1)
    end
end

while true do
    local loop = rawget(_G, "loop")
    if type(loop) == "function" then
        local loop_ok, loop_err = pcall(loop)
        if not loop_ok then
            report_error(loop_err)
            os.exit(1)
        end
    end
    request({ op = "yield" })
end
