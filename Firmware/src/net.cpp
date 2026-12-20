// SPDX-License-Identifier: GPL-2.0-or-later
#include "net.h"
#include "eventlog.h"
#include <WiFi.h>
#include <esp_eth.h>
#include <esp_netif.h>
#include <esp_event.h>
#include <esp_mac.h>
#include <driver/spi_master.h>
#include <driver/gpio.h>
#include <esp_attr.h>

bool tcpipInit(); // Arduino core: esp_netif + default event loop

namespace net
{
    static String s_host, s_ssid, s_pass;
    static void (*s_beforeDhcp)() = nullptr;

    static bool s_ethPresent = false;
    static esp_eth_handle_t s_eth = nullptr;
    static esp_netif_t *s_ethNetif = nullptr;
    static String s_ethMac;
    static volatile bool s_ethLink = false;      // cable plugged, link up
    static volatile bool s_ethHasIp = false;
    static volatile bool s_ethLinkEvent = false; // link came up (for beforeDhcp)
    static uint32_t s_ethNoIpSince = 0;          // start of the time without an IP

    static bool s_wifiOn = false;

    // Crash counter across restarts (RTC memory), see begin().
    RTC_NOINIT_ATTR static uint32_t r_crashMagic;
    RTC_NOINIT_ATTR static uint32_t r_crashes;

    // Runs in the event task: only set flags, the loop does the work.
    static void onEvent(void *, esp_event_base_t base, int32_t id, void *)
    {
        if (base == ETH_EVENT && id == ETHERNET_EVENT_CONNECTED)
        {
            s_ethLink = true;
            s_ethLinkEvent = true;
        }
        else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED)
        {
            s_ethLink = false;
            s_ethHasIp = false;
        }
        else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP)
            s_ethHasIp = true;
        else if (base == IP_EVENT && id == IP_EVENT_ETH_LOST_IP)
            s_ethHasIp = false;
    }

    // Returns false (and frees everything) when no W5500 answers.
    static bool ethInit()
    {
        spi_bus_config_t bus = {};
        bus.mosi_io_num = PIN_MOSI;
        bus.miso_io_num = PIN_MISO;
        bus.sclk_io_num = PIN_SCLK;
        bus.quadwp_io_num = -1;
        bus.quadhd_io_num = -1;
        if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK)
            return false;

        spi_device_interface_config_t dev = {};
        dev.command_bits = 16; // W5500: 16-bit address phase + 8-bit control
        dev.address_bits = 8;
        dev.mode = 0;
        dev.clock_speed_hz = SPI_CLOCK_MHZ * 1000 * 1000;
        dev.spics_io_num = PIN_CS;
        dev.queue_size = 20;
        spi_device_handle_t spi = nullptr;
        if (spi_bus_add_device(SPI2_HOST, &dev, &spi) != ESP_OK)
        {
            spi_bus_free(SPI2_HOST);
            return false;
        }

        // This driver version doesn't check for the chip, so read the W5500's
        // version register (common block, address 0x0039, always 0x04) first.
        pinMode(PIN_RST, OUTPUT);
        digitalWrite(PIN_RST, LOW);
        delay(2);
        digitalWrite(PIN_RST, HIGH);
        delay(50);
        spi_transaction_t t = {};
        t.cmd = 0x0039;  // register address
        t.addr = 0x00;   // control byte: common registers, read, variable length
        t.length = 8;
        t.flags = SPI_TRANS_USE_RXDATA;
        uint8_t version = 0;
        if (spi_device_polling_transmit(spi, &t) == ESP_OK)
            version = t.rx_data[0];
        if (version != 0x04)
        {
            Serial.printf("[NET] no W5500 (version register 0x%02X)\n", version);
            spi_bus_remove_device(spi);
            spi_bus_free(SPI2_HOST);
            return false;
        }

        gpio_install_isr_service(0); // for the INT pin; fine if already installed

        eth_w5500_config_t w5500 = ETH_W5500_DEFAULT_CONFIG(spi);
        w5500.int_gpio_num = PIN_INT;
        eth_mac_config_t macCfg = ETH_MAC_DEFAULT_CONFIG();
        eth_phy_config_t phyCfg = ETH_PHY_DEFAULT_CONFIG();
        phyCfg.reset_gpio_num = PIN_RST;
        esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500, &macCfg);
        esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phyCfg);
        esp_eth_config_t ethCfg = ETH_DEFAULT_CONFIG(mac, phy);
        // The driver reads the W5500's version register: fails without a module.
        if (!mac || !phy || esp_eth_driver_install(&ethCfg, &s_eth) != ESP_OK)
        {
            if (mac)
                mac->del(mac);
            if (phy)
                phy->del(phy);
            spi_bus_remove_device(spi);
            spi_bus_free(SPI2_HOST);
            s_eth = nullptr;
            return false;
        }

        // The W5500 has no MAC address of its own: use the ESP32's Ethernet MAC.
        uint8_t m[6];
        esp_read_mac(m, ESP_MAC_ETH);
        esp_eth_ioctl(s_eth, ETH_CMD_S_MAC_ADDR, m);
        char buf[18];
        snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
        s_ethMac = buf;

        esp_netif_config_t netifCfg = ESP_NETIF_DEFAULT_ETH();
        s_ethNetif = esp_netif_new(&netifCfg);
        esp_netif_attach(s_ethNetif, esp_eth_new_netif_glue(s_eth));
        esp_netif_set_hostname(s_ethNetif, s_host.c_str());
        esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, onEvent, nullptr);
        esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, onEvent, nullptr);
        esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, onEvent, nullptr);
        esp_eth_start(s_eth);
        return true;
    }

    static void wifiStart()
    {
        WiFi.mode(WIFI_STA);
        WiFi.setHostname(s_host.c_str());
        WiFi.setAutoReconnect(true);
        if (s_beforeDhcp)
            s_beforeDhcp();
        WiFi.begin(s_ssid.c_str(), s_pass.c_str());
        s_wifiOn = true;
        Serial.printf("[NET] Wi-Fi: connecting to '%s'...\n", s_ssid.c_str());
    }

    static void wifiStop()
    {
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        s_wifiOn = false;
    }

    void begin(const char *hostname, const char *ssid, const char *password,
               void (*beforeDhcp)())
    {
        s_host = hostname;
        s_ssid = ssid;
        s_pass = password;
        s_beforeDhcp = beforeDhcp;
        tcpipInit();

        // Safety net: after 3 crashes in a row, skip Ethernet and use Wi-Fi only,
        // so a faulty module or driver can't lock the bridge out of the network.
        esp_reset_reason_t why = esp_reset_reason();
        bool crash = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT ||
                     why == ESP_RST_TASK_WDT || why == ESP_RST_WDT;
        if (r_crashMagic != 0x4E455431 || !crash)
            r_crashes = 0;
        r_crashMagic = 0x4E455431; // "NET1"
        if (crash)
            r_crashes++;
        if (r_crashes >= 3)
        {
            evlog::add("Ethernet skipped after %lu crashes in a row, using Wi-Fi",
                       (unsigned long)r_crashes);
            wifiStart();
            return;
        }

        s_ethPresent = ethInit();
        if (s_ethPresent)
        {
            evlog::add("Ethernet module (W5500) found, MAC %s", s_ethMac.c_str());
            s_ethNoIpSince = millis();
        }
        else
        {
            Serial.println("[NET] no W5500 found, using Wi-Fi");
            wifiStart();
        }
    }

    void handle()
    {
        if (!s_ethPresent)
            return;

        if (s_ethLinkEvent)
        {
            s_ethLinkEvent = false;
            // Ethernet DHCP is about to run. Only reset NTP when nothing else is
            // online, so a working Wi-Fi fallback keeps its time servers.
            if (!s_wifiOn && s_beforeDhcp)
                s_beforeDhcp();
        }

        if (s_ethHasIp)
        {
            s_ethNoIpSince = millis();
            if (s_wifiOn)
            {
                wifiStop();
                evlog::add("Ethernet is back, Wi-Fi switched off");
            }
        }
        else if (!s_wifiOn && millis() - s_ethNoIpSince > WIFI_FALLBACK_MS)
        {
            evlog::add("Ethernet without IP address for %lu s, switching to Wi-Fi",
                       (unsigned long)(WIFI_FALLBACK_MS / 1000));
            wifiStart();
        }
    }

    Iface iface()
    {
        if (s_ethPresent && s_ethHasIp)
            return ETH;
        if (s_wifiOn && WiFi.status() == WL_CONNECTED)
            return WIFI;
        return NONE;
    }

    bool ethPresent() { return s_ethPresent; }
    String ethMac() { return s_ethMac; }

    static bool ethIpInfo(esp_netif_ip_info_t &info)
    {
        return s_ethNetif && esp_netif_get_ip_info(s_ethNetif, &info) == ESP_OK;
    }

    IPAddress localIP()
    {
        esp_netif_ip_info_t info;
        if (iface() == ETH && ethIpInfo(info))
            return IPAddress(info.ip.addr);
        return WiFi.localIP();
    }

    IPAddress gatewayIP()
    {
        esp_netif_ip_info_t info;
        if (iface() == ETH && ethIpInfo(info))
            return IPAddress(info.gw.addr);
        return WiFi.gatewayIP();
    }

    String describe()
    {
        char buf[96];
        switch (iface())
        {
        case ETH:
        {
            eth_speed_t speed = ETH_SPEED_10M;
            eth_duplex_t duplex = ETH_DUPLEX_HALF;
            esp_eth_ioctl(s_eth, ETH_CMD_G_SPEED, &speed);
            esp_eth_ioctl(s_eth, ETH_CMD_G_DUPLEX_MODE, &duplex);
            snprintf(buf, sizeof(buf), "Ethernet %s, %s Mbit/s %s duplex",
                     localIP().toString().c_str(), speed == ETH_SPEED_100M ? "100" : "10",
                     duplex == ETH_DUPLEX_FULL ? "full" : "half");
            return buf;
        }
        case WIFI:
            snprintf(buf, sizeof(buf), "Wi-Fi %s, %d dBm, AP %s ch %d",
                     WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                     WiFi.BSSIDstr().c_str(), WiFi.channel());
            return buf;
        default:
            if (s_ethPresent && !s_wifiOn)
                return s_ethLink ? "Ethernet: link up, waiting for DHCP" : "Ethernet: no link (cable?)";
            return "Wi-Fi: not connected";
        }
    }
}
