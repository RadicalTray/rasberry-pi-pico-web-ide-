#include <Arduino.h>
#include <LittleFS.h>
#include <WebServer.h>
#include <FreeRTOS.h>
#include <WiFiClient.h>

#include "utils.hpp"
#include "lua_stuff.hpp"
#include "server.hpp"

#if defined(USE_LAN8651) && !defined(USE_ETHUSB)
#include <lwip/dhcp.h>
#include <dhcpserver/dhcpserver.h>
#include "phy.hpp"
static dhcp_server_t my_dhcp_server;
static struct dhcp netif_dhcp;
static TaskHandle_t loopPhyHandle = NULL;
static void initDHCPServer() {
    const IPAddress ip = PHY_IP_ADDR;
    const IPAddress subnet = PHY_NETWORK_MASK;
    ip_addr_t lwip_ip, lwip_mask;
    IP_ADDR4(&lwip_ip, ip[0], ip[1], ip[2], ip[3]);
    IP_ADDR4(&lwip_mask, subnet[0], subnet[1], subnet[2], subnet[3]);
    dhcp_server_init(&my_dhcp_server, &lwip_ip, &lwip_mask, netif_default);
}
static void initDHCPClient() {
    dhcp_set_struct(netif_default, &netif_dhcp);
    err_t err = dhcp_start(netif_default);
    if (err != ERR_OK) {
        Serial.print("Failed to start dhcp client");
        return;
    }
    while (!dhcp_supplied_address(netif_default)) {
        Serial.print("Waiting for dhcp to supply ip address...\n");
        delay(1000);
    }
}
static void setupNetwork() {
  // WARN: dunno if constantly servicing PHY in another core will be good
  //  since it also interacts with LWIP even though it should be thread-safe
  //  because LWIP in earlephilhower runs in its own thread.
  //  (LWIP functions call earlephilhower's wrappers which queue calls
  //  to the LWIP thread)
  //
  // 1024-word stack size is random, should probably check if it's too big or too small.
  // Currently works tho
  initPhy();
  xTaskCreate(loopPhy, "loopPhy", 1024, NULL, 1, &loopPhyHandle);
  initDHCPClient();
  Serial.printf("IP address: %s\n", ip4addr_ntoa(netif_ip4_addr(netif_default)));
}
#elif defined(USE_ETHUSB) && !defined(USE_LAN8651)
#include <NCMEthernetlwIP.h>
static NCMEthernetlwIP eth;
static void setupNetwork() {
  eth.begin();
  while (!eth.connected()) {
    Serial.print("Trying to connect to Ethernet over USB\n");
    delay(1000);
  }
  Serial.print("IP address: ");
  Serial.println(eth.localIP());
}
#else
#error Choose either -DUSE_LAN8651 or -DUSE_ETHUSB
static void setupNetwork() {}
#endif

void setup() {
    Serial.begin(115200);
    while (!Serial) {}

    LittleFS.begin();

    Serial.print("/\n");
    Dir root = LittleFS.openDir("/");
    while (root.next()) {
        Serial.printf("|- %s\n", root.fileName().c_str());
    }

    setupNetwork();
    initLua();
    initServer();
}

void loop() {
    loopServer();
}
