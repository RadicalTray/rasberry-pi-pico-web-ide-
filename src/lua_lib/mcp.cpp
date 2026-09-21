#include <MCP23017.h>
#include <Wire.h>
#include <lua.hpp>

// FIXME: check conflicting wire vs sen66? (can probably run simultaneously though, depends on addr)

static TwoWire *mcpWire = nullptr;
static MCP23017 *mcpDev = nullptr;

// FIXME: THIS IS NOT DRY AT ALL
static void checkGPIO(lua_State *L, int pin) {
    if (pin < 20 || 29 < pin) {
        String err = "Only GPIO 20 - 29 can be accessed! Got " + String(pin);
        lua_pushstring(L, err.c_str());
        lua_error(L); // never returns
    }
}

static bool caseInsensitiveEquals(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a;
        char cb = *b;
        if ('A' <= ca && ca <= 'Z') ca += ('a' - 'A');
        if ('A' <= cb && cb <= 'Z') cb += ('a' - 'A');
        if (ca != cb) return false;
        a++;
        b++;
    }
    return *a == *b;
}

static void checkMCPPin(lua_State *L, int pin) {
    if (pin < 0 || 15 < pin) {
        String err = "MCP23017 pins go from 0 to 15! Got " + String(pin);
        lua_pushstring(L, err.c_str());
        lua_error(L); // never returns
    }
}

static void checkMCP(lua_State *L) {
    if (!mcpDev) {
        lua_pushstring(L, "MCP23017 uninitialized, call mcp.begin() first");
        lua_error(L); // never returns
    }
}

static MCP23017Port checkMCPPort(lua_State *L, int idx) {
    if (lua_type(L, idx) == LUA_TSTRING) {
        const char *port = lua_tostring(L, idx);
        if (caseInsensitiveEquals(port, "A")) return MCP23017Port::A;
        if (caseInsensitiveEquals(port, "B")) return MCP23017Port::B;
    } else if (lua_type(L, idx) == LUA_TNUMBER) {
        int port = luaL_checkinteger(L, idx);
        if (port == 0) return MCP23017Port::A;
        if (port == 1) return MCP23017Port::B;
    }
    lua_pushstring(L, "Invalid port, expected 'A'/'B' or 0/1");
    lua_error(L); // never returns
    return MCP23017Port::A; // unreachable
}

static MCP23017Register checkMCPRegister(lua_State *L, int idx) {
    if (lua_type(L, idx) != LUA_TSTRING) {
        lua_pushstring(L, "Register should be a name string like \"IODIR_A\"");
        lua_error(L); // never returns
    }

    const char *name = lua_tostring(L, idx);
#define MCP_REG(name_) if (caseInsensitiveEquals(name, #name_)) return MCP23017Register::name_;
    MCP_REG(IODIR_A) MCP_REG(IODIR_B)
    MCP_REG(IPOL_A) MCP_REG(IPOL_B)
    MCP_REG(GPINTEN_A) MCP_REG(GPINTEN_B)
    MCP_REG(DEFVAL_A) MCP_REG(DEFVAL_B)
    MCP_REG(INTCON_A) MCP_REG(INTCON_B)
    MCP_REG(IOCON)
    MCP_REG(GPPU_A) MCP_REG(GPPU_B)
    MCP_REG(INTF_A) MCP_REG(INTF_B)
    MCP_REG(INTCAP_A) MCP_REG(INTCAP_B)
    MCP_REG(GPIO_A) MCP_REG(GPIO_B)
    MCP_REG(OLAT_A) MCP_REG(OLAT_B)
#undef MCP_REG

    String err = "Unknown register \"" + String(name) + "\"";
    lua_pushstring(L, err.c_str());
    lua_error(L); // never returns
    return MCP23017Register::GPIO_A; // unreachable
}

static int lua_mcp_begin(lua_State *L) {
    int sda = luaL_checkinteger(L, 1);
    checkGPIO(L, sda);
    int scl = luaL_checkinteger(L, 2);
    checkGPIO(L, scl);

    if (sda % 4 != 0 && sda % 4 != 2) {
        lua_pushstring(L, "Invalid SDA Pin (got SCL)");
        lua_error(L); // noreturn
    }

    if (scl % 4 != 1 && scl % 4 != 3) {
        lua_pushstring(L, "Invalid SCL Pin (got SDA)");
        lua_error(L); // noreturn
    }

    uint8_t addr = MCP23017_I2C_ADDRESS;
    if (lua_gettop(L) >= 3) {
        addr = (uint8_t)luaL_checkinteger(L, 3);
    }
    if (addr < 0x20 || 0x27 < addr) {
        lua_pushstring(L, "Invalid MCP23017 address, use 0x20 - 0x27");
        lua_error(L); // noreturn
    }

    TwoWire *wire;
    if (sda % 4 == 0 && scl % 4 == 1) {
        Wire.setSDA(sda);
        Wire.setSCL(scl);
        Wire.begin();
        wire = &Wire;
    } else if (sda % 4 == 2 && scl % 4 == 3) {
        Wire1.setSDA(sda);
        Wire1.setSCL(scl);
        Wire1.begin();
        wire = &Wire1;
    } else {
        lua_pushstring(L, "SDA and SCL on different I2C");
        lua_error(L); // noreturn
    }

    if (mcpDev) {
        delete mcpDev;
        mcpDev = nullptr;
    }
    mcpDev = new MCP23017(addr, *wire);
    mcpWire = wire;
    mcpDev->begin();

    Serial.printf("Initialized MCP23017 at address 0x%02X\n", addr);

    return 0;
}

static int lua_mcp_pinMode(lua_State *L) {
    checkMCP(L);
    int pin = luaL_checkinteger(L, 1);
    checkMCPPin(L, pin);
    int mode = luaL_checkinteger(L, 2);
    bool inverted = false;
    if (lua_gettop(L) >= 3) {
        inverted = luaL_checkinteger(L, 3) != 0;
    }
    mcpDev->pinMode((uint8_t)pin, mode, inverted);
    return 0;
}

static int lua_mcp_digitalWrite(lua_State *L) {
    checkMCP(L);
    int pin = luaL_checkinteger(L, 1);
    checkMCPPin(L, pin);
    int state = luaL_checkinteger(L, 2);
    mcpDev->digitalWrite((uint8_t)pin, state);
    return 0;
}

static int lua_mcp_digitalRead(lua_State *L) {
    checkMCP(L);
    int pin = luaL_checkinteger(L, 1);
    checkMCPPin(L, pin);
    lua_pushinteger(L, mcpDev->digitalRead((uint8_t)pin));
    return 1;
}

static int lua_mcp_writePort(lua_State *L) {
    checkMCP(L);
    MCP23017Port port = checkMCPPort(L, 1);
    int value = luaL_checkinteger(L, 2);
    mcpDev->writePort(port, (uint8_t)value);
    return 0;
}

static int lua_mcp_readPort(lua_State *L) {
    checkMCP(L);
    MCP23017Port port = checkMCPPort(L, 1);
    lua_pushinteger(L, mcpDev->readPort(port));
    return 1;
}

static int lua_mcp_write(lua_State *L) {
    checkMCP(L);
    int value = luaL_checkinteger(L, 1);
    mcpDev->write((uint16_t)value);
    return 0;
}

static int lua_mcp_read(lua_State *L) {
    checkMCP(L);
    lua_pushinteger(L, mcpDev->read());
    return 1;
}

static int lua_mcp_writeRegister(lua_State *L) {
    checkMCP(L);
    MCP23017Register reg = checkMCPRegister(L, 1);
    int value = luaL_checkinteger(L, 2);
    mcpDev->writeRegister(reg, (uint8_t)value);
    return 0;
}

static int lua_mcp_readRegister(lua_State *L) {
    checkMCP(L);
    MCP23017Register reg = checkMCPRegister(L, 1);
    lua_pushinteger(L, mcpDev->readRegister(reg));
    return 1;
}

void initLuaLibMCP(lua_State *L) {
    lua_newtable(L);
    lua_pushcfunction(L, lua_mcp_begin); lua_setfield(L, -2, "begin");
    lua_pushcfunction(L, lua_mcp_pinMode); lua_setfield(L, -2, "pinMode");
    lua_pushcfunction(L, lua_mcp_digitalWrite); lua_setfield(L, -2, "digitalWrite");
    lua_pushcfunction(L, lua_mcp_digitalRead); lua_setfield(L, -2, "digitalRead");
    lua_pushcfunction(L, lua_mcp_writePort); lua_setfield(L, -2, "writePort");
    lua_pushcfunction(L, lua_mcp_readPort); lua_setfield(L, -2, "readPort");
    lua_pushcfunction(L, lua_mcp_write); lua_setfield(L, -2, "write");
    lua_pushcfunction(L, lua_mcp_read); lua_setfield(L, -2, "read");
    lua_pushcfunction(L, lua_mcp_writeRegister); lua_setfield(L, -2, "writeRegister");
    lua_pushcfunction(L, lua_mcp_readRegister); lua_setfield(L, -2, "readRegister");
    lua_setglobal(L, "mcp");
}

void closeLuaLibMCP() {
    if (mcpDev) {
        // FIXME FIXME FIXME
        // if (mcpWire && mcpWire != sen66Wire) {
        //     mcpWire->end();
        // }
        if (mcpWire) {
            mcpWire->end();
        }
        delete mcpDev;
        mcpDev = nullptr;
        mcpWire = nullptr;
    }
}
