// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Network: wired Ethernet via a W5500 SPI module when one is connected,
// Wi-Fi otherwise.
//  - No W5500 found at boot: Wi-Fi only (as without the module).
//  - W5500 found: Ethernet. If it has no IP address for WIFI_FALLBACK_MS
//    (cable unplugged, switch down), Wi-Fi is started as a fallback and is
//    switched off again as soon as Ethernet has an address.
// Only one interface is active at a time. The servers (NUT, web) listen on
// all interfaces, so nothing else needs to know which one is in use.
// Note: Ethernet has its own MAC address, so DHCP gives it a different IP
// than Wi-Fi unless you reserve one.

#include <Arduino.h>
#include <IPAddress.h>

namespace net
{
    // W5500 wiring (SPI2), see README
    static const int PIN_SCLK = 7, PIN_MOSI = 5, PIN_MISO = 4;
    static const int PIN_CS = 6, PIN_INT = 16, PIN_RST = 15;
    static const int SPI_CLOCK_MHZ = 16; // W5500 allows more; 16 is safe with jumper wires
    // Switches with spanning tree hold a new link for ~30 s before DHCP works,
    // so wait a bit longer than that before falling back to Wi-Fi.
    static const uint32_t WIFI_FALLBACK_MS = 60000;

    enum Iface
    {
        NONE,
        WIFI,
        ETH,
    };

    // beforeDhcp: called before an interface starts DHCP (used to pick up the
    // NTP server from DHCP option 42).
    void begin(const char *hostname, const char *ssid, const char *password,
               void (*beforeDhcp)());
    void handle(); // call often from loop()

    Iface iface(); // interface with an IP address, NONE if offline
    inline bool up() { return iface() != NONE; }
    bool ethPresent(); // W5500 found at boot
    IPAddress localIP();
    IPAddress gatewayIP();
    String describe(); // e.g. "Ethernet 192.168.1.5, 100 Mbit/s full duplex"
    String ethMac();   // "" without W5500
}
