// SPDX-License-Identifier: GPL-2.0-or-later
// Riello UPS (Cypress USB HID-serial) monitor on ESP32-S3 USB host,
// exposed to the network as a read-only NUT server (TCP 3493).
//
// Serial commands (115200 baud on the UART/"COM" port):
//   i = send GI (identification)     s = send RS (status, full print)
//   e = send RE (extended)           n = send GN (nominal values)
//   p = toggle automatic polling     d = toggle TX/RX frame dumps
//   v = toggle status print per poll w = Wi-Fi info
//   l = resend line coding (feature report)

#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include "secrets.h"
#include "usb_cypress.h"
#include "riello.h"
#include "nut_server.h"
#include "web_update.h"

static const char *HOSTNAME = "riello-ups";
static const char *NUT_UPS_NAME = "riello";
// The UPS reports the model code "USC6" in GI; the unit itself is an NPW600.
static const char *UPS_MODEL = "NPW600";
static const char *UPS_DESC = "Riello NPW600 in DG rack (ESP32 bridge)";
static const uint32_t POLL_INTERVAL_MS = 3000;

static riello::Info g_info;
static riello::Status g_status;
static bool g_polling = true;
static bool g_verbose = false;
static bool g_wifiWasUp = false;
static uint32_t g_seenAttach = 0;
static uint32_t g_lastPoll = 0;
static uint32_t g_okCount = 0, g_errCount = 0;

static void initDevice()
{
    Serial.println("\n== Device attached, initialising ==");
    vTaskDelay(pdMS_TO_TICKS(300));

    bool ok = cyp::setLineCoding();
    Serial.printf("Line coding (1200 8N1): %s\n", ok ? "OK" : "FAILED");
    vTaskDelay(pdMS_TO_TICKS(200));

    g_info = riello::Info();
    for (int attempt = 1; attempt <= 3 && !g_info.valid; attempt++)
    {
        riello::Result r = riello::readInfo(g_info);
        Serial.printf("GI attempt %d: %s\n", attempt, riello::resultName(r));
    }
    if (g_info.valid)
    {
        riello::Result r = riello::readNominal(g_info);
        Serial.printf("GN: %s\n", riello::resultName(r));
        riello::printInfo(g_info);
    }
    else
        Serial.println("GI failed - use 'i' to retry manually");
}

static void rawCommand(char c1, char c2)
{
    uint8_t buf[220];
    size_t len;
    bool saved = riello::debugFrames;
    riello::debugFrames = true;
    riello::Result r = riello::command(c1, c2, c1 == 'G' && c2 == 'I' ? 0 : g_info.crcMode,
                                       buf, sizeof(buf), len);
    riello::debugFrames = saved;
    Serial.printf("%c%c -> %s\n", c1, c2, riello::resultName(r));
}

static void poll()
{
    if (!g_info.valid)
    {
        if (riello::readInfo(g_info) == riello::OK)
        {
            riello::readNominal(g_info);
            riello::printInfo(g_info);
        }
        return;
    }

    String before = g_status.valid ? g_status.nutStatus() : String();
    riello::Result r = riello::readStatus(g_info, g_status);
    if (r == riello::OK)
    {
        g_okCount++;
        String now = g_status.nutStatus();
        if (now != before)
            Serial.printf("[UPS] status %s -> %s\n", before.length() ? before.c_str() : "-", now.c_str());
        if (g_verbose)
        {
            riello::printStatus(g_status);
            Serial.printf("  (polls ok=%lu err=%lu)\n", g_okCount, g_errCount);
        }
    }
    else
    {
        g_errCount++;
        Serial.printf("RS failed: %s (polls ok=%lu err=%lu)\n",
                      riello::resultName(r), g_okCount, g_errCount);
    }
}

static void printWifi()
{
    if (WiFi.status() == WL_CONNECTED)
        Serial.printf("[WiFi] connected to '%s', IP %s, RSSI %d dBm, host %s.local\n",
                      WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(),
                      WiFi.RSSI(), HOSTNAME);
    else
        Serial.printf("[WiFi] not connected (status %d)\n", WiFi.status());
}

static void setupNetwork()
{
    WiFi.mode(WIFI_STA);
    WiFi.setHostname(HOSTNAME);
    WiFi.setAutoReconnect(true);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("[WiFi] connecting to '%s'...\n", WIFI_SSID);

    ArduinoOTA.setHostname(HOSTNAME);
    if (strlen(OTA_PASSWORD))
        ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.onStart([]() { Serial.println("[OTA] update starting"); });
    ArduinoOTA.onEnd([]() { Serial.println("[OTA] done, rebooting"); });
    ArduinoOTA.onError([](ota_error_t e) { Serial.printf("[OTA] error %u\n", e); });

    nutsrv::begin(NUT_UPS_NAME, UPS_MODEL, UPS_DESC, &g_info, &g_status);
    webupd::begin(OTA_PASSWORD);
}

static void handleNetwork()
{
    bool up = WiFi.status() == WL_CONNECTED;
    if (up && !g_wifiWasUp)
    {
        printWifi();
        MDNS.end();
        if (MDNS.begin(HOSTNAME))
            MDNS.addService("nut", "tcp", 3493);
        ArduinoOTA.begin();
        Serial.printf("[NUT] serving UPS '%s' on %s:3493\n",
                      NUT_UPS_NAME, WiFi.localIP().toString().c_str());
    }
    else if (!up && g_wifiWasUp)
        Serial.println("[WiFi] connection lost, reconnecting...");
    g_wifiWasUp = up;

    if (up)
    {
        ArduinoOTA.handle();
        nutsrv::handle();
        webupd::handle();
    }
}

static void handleSerial()
{
    while (Serial.available())
    {
        char c = Serial.read();
        if (!cyp::isReady() && strchr("isenl", c))
        {
            Serial.println("No UPS connected");
            continue;
        }
        switch (c)
        {
        case 'i':
            if (riello::readInfo(g_info) == riello::OK)
            {
                riello::readNominal(g_info);
                riello::printInfo(g_info);
            }
            else
                Serial.println("GI failed");
            break;
        case 's':
            poll();
            if (g_status.valid)
                riello::printStatus(g_status);
            break;
        case 'v':
            g_verbose = !g_verbose;
            Serial.printf("Status print per poll %s\n", g_verbose ? "ON" : "OFF");
            break;
        case 'w': printWifi(); break;
        case 'e': rawCommand('R', 'E'); break;
        case 'n':
            Serial.printf("GN: %s\n", riello::resultName(riello::readNominal(g_info)));
            riello::printInfo(g_info);
            break;
        case 'l':
            Serial.printf("Line coding: %s\n", cyp::setLineCoding() ? "OK" : "FAILED");
            break;
        case 'p':
            g_polling = !g_polling;
            Serial.printf("Polling %s\n", g_polling ? "ON" : "OFF");
            break;
        case 'd':
            riello::debugFrames = !riello::debugFrames;
            Serial.printf("Frame dumps %s\n", riello::debugFrames ? "ON" : "OFF");
            break;
        default:
            break;
        }
    }
}

void setup()
{
    Serial.begin(115200);
    delay(1500);
    Serial.println("\n==============================");
    Serial.println(" Riello UPS USB monitor (ESP32-S3)");
    Serial.println("==============================");
    Serial.println("Keys: i=GI s=RS e=RE n=GN p=poll d=dumps v=verbose w=wifi l=line coding");

    if (!cyp::begin())
        Serial.println("USB host init FAILED");
    else
        Serial.println("Waiting for UPS on USB...");

    setupNetwork();
}

void loop()
{
    handleSerial();
    handleNetwork();

    if (!cyp::isReady())
    {
        g_info.valid = false;
        g_status.valid = false;
        delay(20);
        return;
    }

    if (cyp::attachCount() != g_seenAttach)
    {
        g_seenAttach = cyp::attachCount();
        initDevice();
        g_lastPoll = millis();
    }

    if (g_polling && millis() - g_lastPoll >= POLL_INTERVAL_MS)
    {
        g_lastPoll = millis();
        poll();
    }

    delay(10);
}
