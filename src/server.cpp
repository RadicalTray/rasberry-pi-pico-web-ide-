#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebSocketsServer.h>
#include <WiFiClient.h>
#include <WebServer.h>
#include <MQTT.h>
#include <LittleFS.h>

#include "utils.hpp"
#include "lua_stuff.hpp"

struct PinInfo {
    int mode;
    int value;

    bool equal(PinInfo rhs) {
        return this->mode == rhs.mode && this->value == rhs.value;
    }

    JsonDocument json() {
        JsonDocument doc;
        doc["mode"] = mode;
        doc["value"] = value;
        return doc;
    }
};

struct PinState {
    PinInfo d[6]; // Digital, GPIO 20 - 25
    PinInfo a[4]; // Analog, GPIO 26 - 29

    void poll() {
        for (int i = 0; i < 6; i++) {
            int pin = 20 + i;
            this->d[i].mode = getPinMode(pin);
            this->d[i].value = digitalRead(pin);
        }
        for (int i = 0; i < 4; i++) {
            int pin = 26 + i;
            this->a[i].mode = getPinMode(pin);
            this->a[i].value = analogRead(pin);
        }
    }

    bool equal(PinState rhs) {
        for (int i = 0; i < 6; i++) {
            if (!this->d[i].equal(rhs.d[i]))
                return false;
        }
        for (int i = 0; i < 4; i++) {
            if (!this->a[i].equal(rhs.a[i]))
                return false;
        }
        return true;
    }

    void dump() {
        Serial.print("Pin:\n");
        for (int i = 0; i < 6; i++) {
            Serial.printf("\tD%d = %d\n", i, d[i].value);
        }
        for (int i = 0; i < 4; i++) {
            Serial.printf("\tA%d = %d\n", i, a[i].value);
        }
    }
};

static QueueHandle_t luaWebSocketQueue = nullptr;
static WebServer server(80);
static WebSocketsServer statusWebSocket(82);
static WebSocketsServer luaWebSocket(81);
static WiFiClient net;
static MQTTClient mqttClient;

static void handleRoot() {
    File f = LittleFS.open("/index.html", "r");
    if (!f) {
        Serial.print("can't open /index.html\n");
        return;
    }

    Serial.print("Sending index.html\n");
    server.streamFile(f, "text/html", 200);
    Serial.print("Sent index.html\n");
}

static void handleList() {
    String json = "[";
    Dir root = LittleFS.openDir("/");
    bool first = true;
    while (root.next()) {
        if (!first)
            json += ",";
        json += "{\"name\":\"" + root.fileName() + "\"}";
        first = false;
    }
    json += "]";
    server.send(200, "application/json", json);
}

static void handleRead() {
    String path = server.arg("path");
    if (LittleFS.exists(path)) {
        File f = LittleFS.open(path, "r");
        if (f) {
            String content = f.readString();
            f.close();
            server.send(200, "text/plain", content);
        } else {
            server.send(500, "text/plain", "Error opening file");
        }
    } else {
        server.send(200, "text/plain", "");
    }
}

static void handleUpload() {
    String path = server.arg("path"); if (path == "") path = "/main.lua";
    File f = LittleFS.open(path, "w");
    if (f) {
        f.print(server.arg("plain"));
        f.close();
        server.send(200, "text/plain", "Saved");
    }
    else server.send(500, "text/plain", "Error");
}

static void handleCreate() {
    String path = server.arg("path");
    File f = LittleFS.open(path, "w");
    if (f) {
        f.close();
        server.send(200);
    } else {
        server.send(500);
    }
}

static void handleDelete() {
    String path = server.arg("path");
    if (LittleFS.remove(path))
        server.send(200);
    else
        server.send(500);
}

static void handleRun() {
    auto code = server.arg("plain");
    runLua(code);
    server.send(200, "text/plain", "OK");
}

static void handleStop() {
    stopLua();
    server.send(200, "text/plain", "Stop Issued");
}

static void luaWebSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            {
                Serial.printf("[%u] Disconnected!\n", num);
                break;
            }
        case WStype_CONNECTED:
            {
                IPAddress ip = luaWebSocket.remoteIP(num);
                Serial.printf("[%u] Connected from %d.%d.%d.%d url: %s\n", num, ip[0], ip[1], ip[2], ip[3], payload);
                break;
            }
    }
}

static void pinWebSocketEvent(uint8_t num, WStype_t type, uint8_t * payload, size_t length) {
    switch(type) {
        case WStype_DISCONNECTED:
            {
                Serial.printf("[%u] Disconnected!\n", num);
                break;
            }
        case WStype_CONNECTED:
            {
                IPAddress ip = statusWebSocket.remoteIP(num);
                Serial.printf("[%u] Connected from %d.%d.%d.%d url: %s\n", num, ip[0], ip[1], ip[2], ip[3], payload);
                break;
            }
    }
}

void initServer() {
    // FIXME: use a buffer not String*
    luaWebSocketQueue = xQueueCreate(64, sizeof(String*));
    if (!luaWebSocketQueue) {
        // TODO: should panic
        Serial.print("Failed to create luaWebSocketQueue\n");
    }

    luaWebSocket.begin();
    luaWebSocket.onEvent(luaWebSocketEvent);

    statusWebSocket.begin();
    statusWebSocket.onEvent(pinWebSocketEvent);

    int count = 0;
    mqttClient.begin("192.168.42.1", 1883, net);
    while (!mqttClient.connect("")) {
        Serial.print("MQTT connecting...\n");
        delay(1000);
        count += 1;
        if (count >= 5) {
            Serial.print("Can't connect to MQTT after 5 tries. Giving up...\n");
            break;
        }
    }
    if (mqttClient.connected()) {
        Serial.print("MQTT connected!\n");
    }

    server.on("/", handleRoot);
    server.on("/list_files", handleList);
    server.on("/read", handleRead);
    server.on("/upload", HTTP_POST, handleUpload);
    server.on("/create", HTTP_POST, handleCreate);
    server.on("/delete", HTTP_POST, handleDelete);
    server.on("/run", HTTP_POST, handleRun);
    server.on("/stop", HTTP_POST, handleStop);
    server.begin();
}

void loopServer() {
    static unsigned long prev = 0;
    auto now = millis();

    String *text;
    while (xQueueReceive(luaWebSocketQueue, &text, 0) == pdPASS) {
        luaWebSocket.broadcastTXT(*text);
        luaWebSocket.loop();
        delete text;
    }

    if (now - prev > 1000) {
        prev = now;

        JsonDocument doc;
        doc["running"] = checkLua();
        doc["free_heap"] = rp2040.getFreeHeap();
        String output;
        serializeJson(doc, output);
        statusWebSocket.broadcastTXT(output);

        if (mqttClient.connected()) {
            PinState pinState{};
            pinState.poll();
            mqttClient.publish("A/0", String(pinState.a[0].value));
            mqttClient.publish("A/1", String(pinState.a[1].value));
            mqttClient.publish("A/2", String(pinState.a[2].value));
            mqttClient.publish("A/3", String(pinState.a[3].value));
            mqttClient.loop();
        } else {
            Serial.print("MQTT Reconnecting...\n");
            if (mqttClient.connect("")) {
                Serial.print("MQTT connected!\n");
            }
        }
    }

    server.handleClient();
    statusWebSocket.loop();
}

bool luaWebSocketSend(const String &text) {
    String *ptr = new String(text);
    if (xQueueSend(luaWebSocketQueue, &ptr, 1000) != pdPASS) {
        Serial.print("Took too long to get a free luaWebSocketQueue slot, dropping...\n");
        delete ptr;
        return false;
    }
    return true;
}
