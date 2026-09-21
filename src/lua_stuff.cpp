#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebSocketsServer.h>
#include <WiFiClient.h>
#include <HTTPClient.h>
#include <lua.hpp>

#include "utils.hpp"
#include "server.hpp"
#include "http_clients.hpp"

#include "lua_lib/sen66.hpp"
#include "lua_lib/mcp.hpp"

// static void printSenErr(uint16_t err, const char *name) {
//     char buf[256];
//     errorToString(err, buf, 256);
//     Serial.printf("%s err: %s\n", name, buf);
// }

#define NO_ERROR 0
#define TASK_NOTIFY_LUA 0

static void printTabs(int tab);
static void printValue(int tab, const JsonVariant &value);
static void printArray(int tab, const JsonArray &arr);
static void printObject(int tab, const JsonObject &obj);
static void pushJsonVariant(lua_State *L, const JsonVariant &value);
static void pushJsonArray(lua_State *L, const JsonArray &arr);
static void pushJsonObject(lua_State *L, const JsonObject &obj);
static int lua_agentic_wait(lua_State *L);

enum Type {
    NONE,
    ARRAY,
    OBJECT,
};

enum LuaOp {
    START_LUA,
    STOP_LUA,
    CHECK_LUA,
};

struct LuaWork {
    TaskHandle_t from;
    LuaOp op;
    void *req;
};

static TaskHandle_t taskHandle = nullptr;
static QueueHandle_t luaQueue = nullptr;
static lua_State *runningLua = nullptr;

static void printTabs(int tab) {
    for (int i = 0; i < tab; i++)
        Serial.print("\t");
}

static void printValue(int tab, const JsonVariant &value) {
    if (value.isNull()) {
        Serial.print("null");
    } else if (value.is<int>()) { // must be before float
        Serial.print(value.as<int>());
    } else if (value.is<float>()) { // must be after int
        Serial.print(value.as<float>());
    } else if (value.is<const char*>()) {
        Serial.printf("\"%s\"", value.as<const char*>());
    } else if (value.is<bool>()) {
        Serial.print(value.as<bool>());
    } else if (value.is<JsonArray>()) {
        Serial.print("[\n");
        printArray(tab + 1, value.as<JsonArray>());
        printTabs(tab);
        Serial.print("]");
    } else if (value.is<JsonObject>()) {
        Serial.print("{\n");
        printObject(tab + 1, value.as<JsonObject>());
        printTabs(tab);
        Serial.print("}");
    }
    Serial.print("\n");
}

static void printArray(int tab, const JsonArray &arr) {
    for (JsonVariant value : arr) {
        printTabs(tab);
        printValue(tab, value);
    }
}

static void printObject(int tab, const JsonObject &obj) {
    for (JsonPair kv : obj) {
        const auto key = kv.key();
        const auto value = kv.value();
        printTabs(tab);
        Serial.printf("%s: ", key);
        printValue(tab, value);
    }
}

static void sendStatus(JsonDocument pins) {
    Serial.print("Lua status: ");
    printValue(0, pins.as<JsonVariant>());
    Serial.print("\n");

    JsonDocument doc;
    doc["type"] = "status";
    if (pins.is<JsonArray>()) {
        doc["data"] = pins;
    } else {
        doc["data"].to<JsonArray>();
    }

    String output;
    serializeJson(doc, output);
    luaWebSocketSend(output);
}

static void sendError(const String &errmsg) {
    Serial.printf("Lua error: %s\n", errmsg.c_str());

    JsonDocument doc;
    doc["type"] = "error";
    doc["data"] = errmsg;

    String output;
    serializeJson(doc, output);
    luaWebSocketSend(output);
}

static void sendData(const String &data) {
    Serial.printf("Lua data: %s\n", data.c_str());

    JsonDocument doc;
    doc["type"] = "data";
    doc["data"] = data;

    String output;
    serializeJson(doc, output);
    luaWebSocketSend(output);
}

// NOTE: assumes number indices in a lua table guarantees the order
static void luaTableToJson(JsonDocument &doc, lua_State *L, int tbl) {
    Type type = NONE;

    lua_pushnil(L);
    while (lua_next(L, tbl) != 0) {
        switch (lua_type(L, -2)) {
            case LUA_TNUMBER:
                {
                    // Technically, it could be a float index
                    // but ehh, stupid edge case
                    if (type == NONE) {
                        type = ARRAY;
                        doc.to<JsonArray>();
                    }
                    if (type != ARRAY) {
                        goto skip;
                    }
                    break;
                }
            case LUA_TSTRING:
                {
                    if (type == NONE) {
                        type = OBJECT;
                        doc.to<JsonObject>();
                    }
                    if (type != OBJECT) {
                        goto skip;
                    }
                    break;
                }
            case LUA_TNIL:
            case LUA_TBOOLEAN:
            case LUA_TTABLE:
            case LUA_TFUNCTION:
            case LUA_TUSERDATA:
            case LUA_TTHREAD:
            case LUA_TLIGHTUSERDATA:
            case LUA_TNONE:
                goto skip;
                break;
        }

#define ASSIGN(value) do { if (type == ARRAY) {doc.add((value));} else {doc[lua_tostring(L, -2)] = (value);} } while (0)
        switch (lua_type(L, -1)) {
            case LUA_TNUMBER:
                {
                    ASSIGN((double)lua_tonumber(L, -1));
                    break;
                }
            case LUA_TBOOLEAN:
                {
                    ASSIGN((bool)lua_toboolean(L, -1));
                    break;
                }
            case LUA_TSTRING:
                {
                    ASSIGN(lua_tostring(L, -1));
                    break;
                }
            case LUA_TTABLE:
                {
                    JsonDocument value;
                    luaTableToJson(value, L, lua_gettop(L));
                    ASSIGN(value);
                    break;
                }
            case LUA_TNIL:
                {
                    // think in lua, nil value means this key doesn't exist
                    break;
                }
            case LUA_TFUNCTION:
            case LUA_TUSERDATA:
            case LUA_TTHREAD:
            case LUA_TLIGHTUSERDATA:
            case LUA_TNONE:
                break; // ignore
        }
#undef ASSIGN

skip:
        lua_pop(L, 1);
    }
}

static void pushJsonVariant(lua_State *L, const JsonVariant &value) {
    if (value.isNull()) {
        lua_pushnil(L);
    } else if (value.is<long long>()) { // must be before float
        lua_pushinteger(L, value.as<long long>());
    } else if (value.is<double>()) { // must be after int
        lua_pushnumber(L, value.as<double>());
    } else if (value.is<const char*>()) {
        lua_pushstring(L, value.as<const char*>());
    } else if (value.is<bool>()) {
        lua_pushboolean(L, value.as<bool>());
    } else if (value.is<JsonArray>()) {
        pushJsonArray(L, value.as<JsonArray>());
    } else if (value.is<JsonObject>()) {
        pushJsonObject(L, value.as<JsonObject>());
    } else {
        // unreachable
    }
}

static void pushJsonArray(lua_State *L, const JsonArray &arr) {
    lua_newtable(L);
    int tbl = lua_gettop(L);
    int key = 1;
    for (JsonVariant value : arr) {
        lua_pushinteger(L, key);
        pushJsonVariant(L, value);
        lua_settable(L, tbl);
        key++;
    }
}

static void pushJsonObject(lua_State *L, const JsonObject &obj) {
    lua_newtable(L);
    int tbl = lua_gettop(L);
    for (JsonPair kv : obj) {
        const auto key = kv.key();
        const auto value = kv.value();
        pushJsonVariant(L, value);
        lua_setfield(L, tbl, key.c_str());
    }
}

static void checkGPIO(lua_State *L, int pin) {
    if (pin < 20 || 29 < pin) {
        String err = "Only GPIO 20 - 29 can be accessed! Got " + String(pin);
        lua_pushstring(L, err.c_str());
        lua_error(L); // never returns
    }
}

static int lua_print(lua_State *L) {
    int n = lua_gettop(L);
    String out = "";
    for (int i = 1; i <= n; i++) {
        const char *s = lua_tostring(L, i);
        if (s) out += s;
        if (i < n) out += "\t";
    }
    out += "\n";
    sendData(out);
    return 0;
}

static int lua_digitalWrite(lua_State *L) {
    int pin = luaL_checkinteger(L, 1);
    checkGPIO(L, pin);

    int val = luaL_checkinteger(L, 2);
    digitalWrite(pin, val);

    return 0;
}

static int lua_analogWrite(lua_State *L) {
    int pin = luaL_checkinteger(L, 1);
    checkGPIO(L, pin);

    int val = luaL_checkinteger(L, 2);
    analogWrite(pin, val);

    return 0;
}

static int lua_digitalRead(lua_State *L) {
    int pin = luaL_checkinteger(L, 1);
    checkGPIO(L, pin);

    int val = digitalRead(pin);
    lua_pushinteger(L, val);

    return 1;
}

static int lua_analogRead(lua_State *L) {
    int pin = luaL_checkinteger(L, 1);
    checkGPIO(L, pin);

    int val = analogRead(pin);
    lua_pushinteger(L, val);

    return 1;
}

static int lua_pinMode(lua_State *L) {
    int pin = luaL_checkinteger(L, 1);
    checkGPIO(L, pin);

    int mode = luaL_checkinteger(L, 2);
    pinMode(pin, mode);

    return 0;
}

static int lua_delay(lua_State *L) {
    int ms = luaL_checkinteger(L, 1);
    delay(ms);
    return 0;
}

static int lua_getPinMode(lua_State *L) {
    int pin = luaL_checkinteger(L, 1);
    checkGPIO(L, pin);
    lua_pushinteger(L, getPinMode(pin));
    return 1;
}

static int lua_agentic_send(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE); // messages
    luaL_checktype(L, 2, LUA_TTABLE); // options

    JsonDocument messages;
    luaTableToJson(messages, L, 1);

    JsonDocument opts;
    luaTableToJson(opts, L, 2);

    // DEBUGGING STUFF
    String tmp;
    serializeJson(messages, tmp);
    Serial.printf("Messages: %s\n", tmp.c_str());
    serializeJson(opts, tmp);
    Serial.printf("Opts: %s\n", tmp.c_str());

    JsonDocument doc;
    doc["model"] = "/models/NVIDIA-Nemotron-3.5-Lightning-30B-A3B-NVFP4";
    doc["messages"] = messages;
    doc["stream"] = false;

    String request;
    serializeJson(doc, request);
    Serial.printf("Request: %s\n", request.c_str());

    const String url = "http://vaam01.3bbddns.com:43954/v1/chat/completions";
    int handle = postHttp(url, "application/json", request);
    if (handle < 0) {
        String err = "postHttp() failed with error code " + String(handle);
        lua_pushstring(L, err.c_str());
        lua_error(L); // never returns
        return 0;
    }

    lua_newtable(L);
    lua_pushinteger(L, handle); lua_setfield(L, -2, "handle");
    lua_pushcfunction(L, lua_agentic_wait); lua_setfield(L, -2, "wait");
    return 1;
}

static int lua_agentic_wait(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);

    lua_getfield(L, 1, "handle");
    int handle = luaL_checkinteger(L, -1);
    lua_pop(L, 1);

    int httpCode;
    String response;
    int err = waitHttp(handle, &httpCode, response);
    if (err) {
        String errmsg = "waitHttp() failed with error code " + String(err);
        lua_pushstring(L, errmsg.c_str());
        lua_error(L);
        return 0;
    }

    Serial.printf("Response: %s\n", response.c_str());

    JsonDocument doc;
    deserializeJson(doc, response);
    pushJsonVariant(L, doc.as<JsonVariant>());
    return 1;
}

static int lua_status_update(lua_State *L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    JsonDocument pins;
    luaTableToJson(pins, L, 1);
    sendStatus(pins);
    return 0;
}

static void initLuaLib(lua_State *L) {
    luaL_openlibs(L);

    lua_register(L, "print", lua_print);
    lua_register(L, "digitalWrite", lua_digitalWrite);
    lua_register(L, "analogWrite", lua_analogWrite);
    lua_register(L, "digitalRead", lua_digitalRead);
    lua_register(L, "analogRead", lua_analogRead);
    lua_register(L, "pinMode", lua_pinMode);
    lua_register(L, "delay", lua_delay);

    lua_register(L, "getPinMode", lua_getPinMode);

    initLuaLibMCP(L);
    initLuaLibSen66(L);

    lua_pushinteger(L, HIGH); lua_setglobal(L, "HIGH");
    lua_pushinteger(L, LOW); lua_setglobal(L, "LOW");
    lua_pushinteger(L, LED_BUILTIN); lua_setglobal(L, "LED_BUILTIN");
    lua_pushinteger(L, INPUT); lua_setglobal(L, "INPUT");
    lua_pushinteger(L, OUTPUT); lua_setglobal(L, "OUTPUT");
    lua_pushinteger(L, INPUT_PULLUP); lua_setglobal(L, "INPUT_PULLUP");
    lua_pushinteger(L, INPUT_PULLDOWN); lua_setglobal(L, "INPUT_PULLDOWN");

    // there's luaL_openlib() or something that does exactly this
    lua_newtable(L);
    lua_pushcfunction(L, lua_agentic_send); lua_setfield(L, -2, "send");
    lua_setglobal(L, "agentic");

    lua_newtable(L);
    lua_pushcfunction(L, lua_status_update); lua_setfield(L, -2, "update");
    lua_setglobal(L, "status");
}

static bool __checkLua() {
    return runningLua != nullptr;
}

static void __stopLua() {
    Serial.print("Stopping lua\n");
    if (runningLua) {
        lua_close(runningLua);
        clearHttp();
        closeLuaLibSen66();
        closeLuaLibMCP();
        for (int i = 20; i <= 29; i++) {
            digitalWrite(i, LOW);
            pinMode(i, INPUT);
        }
        runningLua = nullptr;
    }
}

static void __runLua(String code) {
    int err;

    __stopLua();

    Serial.print("Initializing lua\n");
    runningLua = luaL_newstate();
    if (!runningLua) {
        sendError("Failed to initialize lua");
        return;
    }

    auto L = runningLua;

    initLuaLib(L);

    Serial.printf("Running lua:\n```\n%s\n```\n", code.c_str());
    err = luaL_dostring(L, code.c_str());
    if (err) {
        sendError(lua_tostring(L, -1));
        __stopLua();
        return;
    }

    // Calls setup()
    // can still block the thread bruh
    Serial.printf("Running setup()\n", code.c_str());
    if (lua_getglobal(L, "setup") == LUA_TFUNCTION) {
        err = lua_pcall(L, 0, 0, 0);
        if (err) {
            sendError(lua_tostring(L, -1));
            __stopLua();
            return;
        }
    } else {
        lua_pop(L, 1);
    }
}

static void luaTask(void*) {
    LuaWork w;
    while (true) {
        while (xQueueReceive(luaQueue, &w, 0) == pdPASS) {
            switch (w.op) {
                case START_LUA:
                    {
                        auto code = (String*)w.req;
                        __runLua(*code);
                        break;
                    }
                case STOP_LUA:
                    {
                        __stopLua();
                        break;
                    }
                case CHECK_LUA:
                    {
                        auto ret = (bool*)w.req;
                        *ret = __checkLua();
                        break;
                    }
            }
            xTaskNotifyGiveIndexed(w.from, TASK_NOTIFY_LUA);
        }
        if (runningLua) {
            auto L = runningLua;
            if (lua_getglobal(L, "loop") == LUA_TFUNCTION) {
                int err = lua_pcall(L, 0, 0, 0);
                if (err) {
                    String errmsg = lua_tostring(L, -1);
                    sendError(errmsg);
                    __stopLua();
                    return;
                }
            } else {
                lua_pop(L, 1);
            }
        }
    }
}

void initLua() {
    initHttp();
    luaQueue = xQueueCreate(16, sizeof(LuaWork));
    if (!luaQueue) {
        // TODO: should panic
        Serial.print("Failed to create luaQueue\n");
    }
    xTaskCreate(luaTask, "luaTask", 8192, nullptr, 1, &taskHandle);
}

static void callLuaTask(LuaOp op, void *req) {
    TaskStatus_t t;
    vTaskGetInfo(nullptr, &t, pdFALSE, eInvalid);
    LuaWork w{
        .from = t.xHandle,
        .op = op,
        .req = req,
    };
    if (xQueueSend(luaQueue, &w, portMAX_DELAY) != pdPASS) {
        // TODO: panic
        Serial.print("luaQueue task send failed\n");
    }
    ulTaskNotifyTakeIndexed(TASK_NOTIFY_LUA, pdTRUE, portMAX_DELAY);
}

void runLua(String code) {
    callLuaTask(START_LUA, (void*)&code);
}

void stopLua() {
    callLuaTask(STOP_LUA, nullptr);
}

bool checkLua() {
    bool ret;
    callLuaTask(CHECK_LUA, (void*)&ret);
    return ret;
}
