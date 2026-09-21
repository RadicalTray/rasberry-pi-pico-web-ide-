#include <SensirionI2cSen66.h>
#include <Wire.h>
#include <lua.hpp>

static TwoWire *sen66Wire = nullptr;
static SensirionI2cSen66 sensor;

// FIXME: THIS IS NOT DRY AT ALL
static void checkGPIO(lua_State *L, int pin) {
    if (pin < 20 || 29 < pin) {
        String err = "Only GPIO 20 - 29 can be accessed! Got " + String(pin);
        lua_pushstring(L, err.c_str());
        lua_error(L); // never returns
    }
}

static int lua_sen66_beginI2C(lua_State *L) {
    int sda = luaL_checkinteger(L, 1);
    checkGPIO(L, sda);
    int scl = luaL_checkinteger(L, 2);
    checkGPIO(L, scl);

    // gpio % 4
    //  0 -> I2C0 SDA
    //  1 -> I2C0 SCL
    //  2 -> I2C1 SDA
    //  3 -> I2C1 SCL
    // (at least gpio 20+)

    if (sda % 4 != 0 && sda % 4 != 2) {
        lua_pushstring(L, "Invalid SDA Pin (got SCL)");
        lua_error(L); // noreturn
    }

    if (scl % 4 != 1 && scl % 4 != 3) {
        lua_pushstring(L, "Invalid SCL Pin (got SDA)");
        lua_error(L); // noreturn
    }

    if (sda % 4 == 0 && scl % 4 == 1) {
        Wire.setSDA(sda);
        Wire.setSCL(scl);
        Wire.begin();
        sen66Wire = &Wire;
    } else if (sda % 4 == 2 && scl % 4 == 3) {
        Wire1.setSDA(sda);
        Wire1.setSCL(scl);
        Wire1.begin();
        sen66Wire = &Wire1;
    } else {
        lua_pushstring(L, "SDA and SCL on different I2C");
        lua_error(L); // noreturn
    }

    sensor.begin(*sen66Wire, SEN66_I2C_ADDR_6B);

    if (sensor.stopMeasurement()) {
        lua_pushstring(L, "Failed to stop measurement");
        lua_error(L);
    }

    delay(50); // why?

    uint8_t major, minor;
    if (sensor.getVersion(major, minor)) {
        lua_pushstring(L, "Failed to get Sen66 firmware version");
        lua_error(L);
    }

    Serial.printf("Initialized Sen66 Firmware version: %d.%d\n", major, minor);

    int8_t buf[32];
    if (sensor.getProductType(buf, 32)) {
        lua_pushstring(L, "Failed to get product type");
        lua_error(L);
    }

    Serial.printf("Sen66 product type: %s\n", buf);

    if (sensor.getSerialNumber(buf, 32)) {
        lua_pushstring(L, "Failed to get serial number");
        lua_error(L);
    }

    Serial.printf("Sen66 serial number: %s\n", buf);

    if (sensor.getProductName(buf, 32)) {
        lua_pushstring(L, "Failed to get product name");
        lua_error(L);
    }

    Serial.printf("Sen66 product name: %s\n", buf);

    if (sensor.startContinuousMeasurement()) {
        lua_pushstring(L, "Failed to start measurement");
        lua_error(L);
    }

    return 0;
}

static int lua_sen66_read(lua_State *L) {
    if (!sen66Wire) {
        lua_pushstring(L, "Sen66 I2C uninitialized");
        lua_error(L); // noreturn
    }

    uint8_t padding = 0;
    bool ready = false;
    while (!ready) {
        if (sensor.getDataReady(padding, ready)) {
            lua_pushstring(L, "Sen66: Failed to fetch data readiness");
            lua_error(L);
        }
    }

    uint16_t pm1_0 = 0;
    uint16_t pm2_5 = 0;
    uint16_t pm4_0 = 0;
    uint16_t pm10_0 = 0;
    int16_t humidity = 0;
    int16_t temperature = 0;
    int16_t voc = 0;
    int16_t nox = 0;
    uint16_t co2 = 0;

    if (sensor.readMeasuredValuesAsIntegers(
        pm1_0,
        pm2_5,
        pm4_0,
        pm10_0,
        humidity,
        temperature,
        voc,
        nox,
        co2
    )) {
        lua_pushstring(L, "Sen66: Failed to read values");
        lua_error(L);
    }

    Serial.printf("pm1_0: %d\n", pm1_0);
    Serial.printf("pm2_5: %d\n", pm2_5);
    Serial.printf("pm4_0: %d\n", pm4_0);
    Serial.printf("pm10_0: %d\n", pm10_0);
    Serial.printf("humidity: %d\n", humidity);
    Serial.printf("temperature: %d\n", temperature);
    Serial.printf("voc: %d\n", voc);
    Serial.printf("nox: %d\n", nox);
    Serial.printf("co2: %d\n", co2);

    // FIXME: it gives 0, printing issues perhaps?
    lua_newtable(L);
    lua_pushinteger(L, pm1_0); lua_setfield(L, -2, "PM1.0");
    lua_pushinteger(L, pm2_5); lua_setfield(L, -2, "PM2.5");
    lua_pushinteger(L, pm4_0); lua_setfield(L, -2, "PM4.0");
    lua_pushinteger(L, pm10_0); lua_setfield(L, -2, "PM10.0");
    lua_pushinteger(L, humidity); lua_setfield(L, -2, "humidity");
    lua_pushinteger(L, temperature); lua_setfield(L, -2, "temperature");
    lua_pushinteger(L, voc); lua_setfield(L, -2, "VOC");
    lua_pushinteger(L, nox); lua_setfield(L, -2, "NOx");
    lua_pushinteger(L, co2); lua_setfield(L, -2, "CO2");

    return 1;
}

void initLuaLibSen66(lua_State *L) {
    lua_newtable(L);
    lua_pushcfunction(L, lua_sen66_beginI2C); lua_setfield(L, -2, "beginI2C");
    lua_pushcfunction(L, lua_sen66_read); lua_setfield(L, -2, "read");
    lua_setglobal(L, "sen66");
}

void closeLuaLibSen66() {
    if (sen66Wire) {
        if (sensor.stopMeasurement()) {
            Serial.printf("Sen66: couldn't stop measurement while stopping lua\n");
        }
        (*sen66Wire).end();
        sen66Wire = nullptr;
    }
}
