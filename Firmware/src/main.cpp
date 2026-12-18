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
#include "eventlog.h"
#include "watchdog.h"
#include <time.h>
#include <esp_sntp.h>
#include "version.h"

static const char *HOSTNAME = "riello-ups";
// Time zone for the event log (POSIX TZ string; this one is Central Europe).
static const char *TIMEZONE = "CET-1CEST,M3.5.0,M10.5.0/3";
// Time servers (at most 3 are used): an NTP server from DHCP (option 42) comes
// first, then NTP_SERVER1, then the router. Without one from DHCP:
// NTP_SERVER1, NTP_SERVER2, router.
static const char *NTP_SERVER1 = "pool.ntp.org";
static const char *NTP_SERVER2 = "time.cloudflare.com";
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
static uint32_t g_failStreak = 0;   // consecutive failed polls
static bool g_upsConnected = false; // USB device present (for events)
static String g_ntpServers;            // for the status page
static String g_ntpSource;             // server that set the clock last
static volatile bool g_ntpSynced = false;

static void onNtpSync(struct timeval *) { g_ntpSynced = true; } // lwIP task

static String ntpServerName(int i)
{
    const char *n = sntp_getservername(i);
    if (n && *n)
        return n;
    const ip_addr_t *a = sntp_getserver(i);
    if (a && !ip_addr_isany(a))
        return ipaddr_ntoa(a);
    return "";
}

// The first server whose last request was answered.
static String ntpAnswering()
{
    for (int i = 0; i < SNTP_MAX_SERVERS; i++)
        if (sntp_getreachability(i) & 1)
            return ntpServerName(i);
    return "";
}

// Before (re)connecting: clear the server list and let DHCP fill in option 42,
// so ntpStart() can tell whether the network offers its own NTP server.
static void ntpPrepare()
{
    if (sntp_enabled())
        sntp_stop();
    for (int i = 0; i < SNTP_MAX_SERVERS; i++)
        sntp_setserver(i, nullptr);
    sntp_servermode_dhcp(1);
}

static void ntpStart()
{
    static String s[3]; // SNTP keeps the pointers
    const ip_addr_t *d = sntp_getserver(0);
    bool fromDhcp = d && !ip_addr_isany(d);
    String dhcpServer = fromDhcp ? String(ipaddr_ntoa(d)) : String();
    sntp_servermode_dhcp(0); // DHCP renewals must not replace the list below
    String gw = WiFi.gatewayIP().toString();
    s[0] = fromDhcp ? dhcpServer : String(NTP_SERVER1);
    s[1] = fromDhcp ? String(NTP_SERVER1) : String(NTP_SERVER2);
    s[2] = gw;
    sntp_set_time_sync_notification_cb(onNtpSync);
    configTzTime(TIMEZONE, s[0].c_str(), s[1].c_str(), s[2].c_str());
    g_ntpServers = s[0] + (fromDhcp ? " (DHCP)" : "") + ", " + s[1] + ", " + s[2] + " (router)";
    g_ntpSource = "";
    evlog::add("NTP servers: %s", g_ntpServers.c_str());
}

static const char *resetReasonText(esp_reset_reason_t r)
{
    switch (r)
    {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "hardware watchdog";
    case ESP_RST_BROWNOUT: return "brownout (supply voltage dip)";
    case ESP_RST_EXT: return "reset pin";
    default: return "other";
    }
}

static String fmtDuration(uint32_t s);

static bool upsFresh()
{
    return cyp::isReady() && g_status.valid &&
           millis() - g_status.timestampMs < nutsrv::STALE_AFTER_MS;
}

// Onboard WS2812 RGB LED: green = all fine, blinking blue = on battery,
// fast blinking red = battery low, red = no UPS data, yellow = no Wi-Fi.
static const uint8_t LED_PIN = 48;
static const uint8_t LED_LEVEL = 12; // 0..255, kept dim for the rack

static void updateLed()
{
    static uint32_t last = 0xFFFFFFFF;
    bool blinkSlow = millis() / 500 % 2, blinkFast = millis() / 150 % 2;
    uint8_t r = 0, g = 0, b = 0;
    if (!upsFresh())
        r = LED_LEVEL;
    else if (g_status.lb)
        r = blinkFast ? LED_LEVEL : 0;
    else if (g_status.ob)
        b = blinkSlow ? LED_LEVEL : 0;
    else if (WiFi.status() != WL_CONNECTED)
        r = g = LED_LEVEL;
    else
        g = LED_LEVEL;
    uint32_t rgb = (uint32_t)r << 16 | g << 8 | b;
    if (rgb != last) // only send when the colour changes
    {
        last = rgb;
        neopixelWrite(LED_PIN, r, g, b);
    }
}

// Outage tracking (since this boot; the event log keeps older ones).
static bool g_onBattery = false;
static uint32_t g_obSinceMs = 0;
static bool g_obPartial = false;       // already on battery at boot/USB connect
static bool g_haveLastOutage = false;
static uint32_t g_lastOutageS = 0;
static uint32_t g_lastOutageEndMs = 0;
static bool g_lastOutagePartial = false;

static void trackOutage(bool ob, bool firstStatus)
{
    if (ob && !g_onBattery)
    {
        g_onBattery = true;
        g_obSinceMs = millis();
        g_obPartial = firstStatus;
    }
    else if (!ob && g_onBattery)
    {
        g_onBattery = false;
        g_lastOutageS = (millis() - g_obSinceMs) / 1000;
        g_lastOutageEndMs = millis();
        g_lastOutagePartial = g_obPartial;
        g_haveLastOutage = true;
    }
}

// Status change as a readable event, e.g. "Mains power lost (OL CHRG -> OB)".
static void logStatusChange(const String &before, const String &now)
{
    auto has = [](const String &s, const char *flag) {
        return (" " + s + " ").indexOf(String(" ") + flag + " ") >= 0;
    };
    const char *what = "UPS status";
    if (has(now, "OB") && !has(before, "OB"))
        what = "Mains power lost";
    else if (has(before, "OB") && !has(now, "OB"))
    {
        evlog::add("Mains power back after %s%s (%s -> %s)", g_lastOutagePartial ? "at least " : "",
                   fmtDuration(g_lastOutageS).c_str(), before.c_str(), now.c_str());
        return;
    }
    else if (has(now, "LB") && !has(before, "LB"))
        what = "Battery low";
    else if (has(now, "RB") && !has(before, "RB"))
        what = "Replace battery";
    else if (has(now, "OVER") && !has(before, "OVER"))
        what = "Overload";
    evlog::add("%s (%s -> %s)", what, before.c_str(), now.c_str());
}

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
        String model = g_info.model, version = g_info.version;
        model.trim();
        version.trim();
        evlog::add("UPS identified: %s, firmware %s", model.c_str(), version.c_str());
    }
    else
    {
        Serial.println("GI failed - use 'i' to retry manually");
        evlog::add("UPS connected, but does not answer identification (GI)");
    }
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
        wdog::upsOk(WiFi.status() == WL_CONNECTED);
        if (g_failStreak >= 3)
            evlog::add("UPS answering again after %lu failed polls", (unsigned long)g_failStreak);
        g_failStreak = 0;
        trackOutage(g_status.ob, before.length() == 0);
        String now = g_status.nutStatus();
        if (now != before)
        {
            Serial.printf("[UPS] status %s -> %s\n", before.length() ? before.c_str() : "-", now.c_str());
            if (before.length())
                logStatusChange(before, now);
            else
                evlog::add("UPS status: %s", now.c_str());
        }
        if (g_verbose)
        {
            riello::printStatus(g_status);
            Serial.printf("  (polls ok=%lu err=%lu)\n", g_okCount, g_errCount);
        }
    }
    else
    {
        g_errCount++;
        g_failStreak++;
        Serial.printf("RS failed: %s (polls ok=%lu err=%lu)\n",
                      riello::resultName(r), g_okCount, g_errCount);
        // A single failed poll happens now and then; log only real outages.
        if (g_failStreak == 3)
            evlog::add("UPS not answering (status poll: %s)", riello::resultName(r));
    }
}

static void addRow(String &out, const char *name, const String &value)
{
    out += "<tr><th>";
    out += name;
    out += "</th><td>";
    out += value;
    out += "</td></tr>\n";
}

static String fmtDuration(uint32_t s)
{
    char buf[32];
    if (s >= 86400)
        snprintf(buf, sizeof(buf), "%lud %luh %lum", s / 86400, s / 3600 % 24, s / 60 % 60);
    else if (s >= 3600)
        snprintf(buf, sizeof(buf), "%luh %lum", s / 3600, s / 60 % 60);
    else
        snprintf(buf, sizeof(buf), "%lum %lus", s / 60, s % 60);
    return buf;
}

// Status page for GET / (auto-refreshes every 30 s).
static String statusPage()
{
    String p;
    p.reserve(4096);
    p += "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
         "<meta http-equiv=\"refresh\" content=\"30\">"
         "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
         "<title>";
    p += UPS_MODEL;
    p += " UPS bridge</title><style>"
         "body{font-family:system-ui,sans-serif;margin:1.5em;max-width:46em;color:#222}"
         "table{border-collapse:collapse;margin-bottom:1.5em;width:100%}"
         "th,td{text-align:left;padding:.25em .8em .25em 0;border-bottom:1px solid #ddd;vertical-align:top}"
         "th{font-weight:600;width:12em}h2{font-size:1.1em;margin-top:1.5em}"
         ".big{font-size:1.4em;font-weight:700}small{color:#777}"
         "</style></head><body>";
    p += "<h1>";
    p += UPS_DESC;
    p += "</h1>";

    char buf[64];
    p += "<h2>UPS</h2><table>";
    bool fresh = upsFresh();
    if (!cyp::isReady())
        addRow(p, "Status", "<span class=\"big\">no UPS on USB</span>");
    else if (!fresh)
        addRow(p, "Status", "<span class=\"big\">no data</span>");
    else
    {
        const riello::Status &s = g_status;
        addRow(p, "Status", "<span class=\"big\">" + s.nutStatus() + "</span>");
        snprintf(buf, sizeof(buf), "%.0f V, %.1f Hz", s.inputVoltage, s.inputFreq);
        addRow(p, "Input", buf);
        snprintf(buf, sizeof(buf), "%.0f V, %.1f Hz", s.outputVoltage, s.outputFreq);
        addRow(p, "Output", buf);
        addRow(p, "Load", String(s.load) + " %");
        snprintf(buf, sizeof(buf), "%.1f V", s.batteryVoltage);
        addRow(p, "Battery voltage", buf);
        if (s.batteryCharge >= 0)
            addRow(p, "Battery charge", String(s.batteryCharge) + " %" +
                                            (s.chargeEstimated ? " <small>(estimated)</small>" : ""));
        if (s.runtimeSec >= 0)
            addRow(p, "Runtime", fmtDuration(s.runtimeSec) +
                                     (s.runtimeEstimated ? " <small>(estimated)</small>" : ""));
        if (s.temperature >= 0)
            addRow(p, "Temperature", String(s.temperature) + " &deg;C");
    }
    if (g_onBattery)
        addRow(p, "On battery for", String(g_obPartial ? "at least " : "") +
                                        fmtDuration((millis() - g_obSinceMs) / 1000));
    if (g_haveLastOutage)
        addRow(p, "Last outage", String(g_lastOutagePartial ? "at least " : "") +
                                     fmtDuration(g_lastOutageS) + ", ended " +
                                     fmtDuration((millis() - g_lastOutageEndMs) / 1000) + " ago");
    if (g_info.valid)
        addRow(p, "Model code", String(g_info.model) + " <small>firmware " + g_info.version + "</small>");
    p += "</table>";

    p += "<h2>Bridge</h2><table>";
    addRow(p, "Uptime", fmtDuration(millis() / 1000));
    if (evlog::timeValid())
    {
        time_t now = time(nullptr);
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
        addRow(p, "Time", String(buf) + (g_ntpSource.length() ? " <small>via " + g_ntpSource + "</small>" : ""));
    }
    addRow(p, "Time servers", g_ntpServers.length() ? g_ntpServers : String("-"));
    addRow(p, "Last restart", resetReasonText(esp_reset_reason()));
    snprintf(buf, sizeof(buf), "%s, %d dBm", WiFi.localIP().toString().c_str(), WiFi.RSSI());
    addRow(p, "Wi-Fi", buf);
    addRow(p, "NUT", String("UPS name <code>") + NUT_UPS_NAME + "</code>, port 3493");
    addRow(p, "Firmware", String(FW_VERSION) + " <small>built " __DATE__ " " __TIME__ "</small>");
    p += "</table>";
    p += "<form method=\"post\" action=\"/restart\" "
         "onsubmit=\"return confirm('Restart the bridge? NUT has no UPS data for about 15 s.')\">"
         "<input type=\"hidden\" name=\"token\" value=\"" + webupd::restartToken() + "\">"
         "<button type=\"submit\">Restart bridge</button></form>";

    p += "<h2>NUT clients</h2>";
    nutsrv::ClientInfo cl[8];
    int ncl = nutsrv::clients(cl, 8);
    if (ncl == 0)
        p += "<p>No client connected. Your NUT server polls over one open connection, "
             "so it should normally be listed here.</p>";
    else
    {
        p += "<table><tr><th>Address</th><th>Connected for</th><th>Last request</th>"
             "<th>Requests</th></tr>\n";
        for (int i = 0; i < ncl; i++)
        {
            p += "<tr><td>";
            p += cl[i].ip.toString();
            if (cl[i].loggedIn)
                p += " <small>(upsmon login)</small>";
            p += "</td><td>";
            p += fmtDuration(cl[i].connectedS);
            p += "</td><td>";
            p += String(cl[i].idleS) + " s ago";
            p += "</td><td>";
            p += String(cl[i].requests);
            p += "</td></tr>\n";
        }
        p += "</table>";
    }

    p += "<h2>Events</h2><table>";
    p += evlog::htmlRows();
    p += "</table><p><small>Newest first. Kept across restarts, cleared by a power loss.</small></p>";
    p += "</body></html>";
    return p;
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
    ntpPrepare();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.printf("[WiFi] connecting to '%s'...\n", WIFI_SSID);

    ArduinoOTA.setHostname(HOSTNAME);
    if (strlen(OTA_PASSWORD))
        ArduinoOTA.setPassword(OTA_PASSWORD);
    ArduinoOTA.onStart([]() { Serial.println("[OTA] update starting"); });
    ArduinoOTA.onEnd([]() { evlog::add("Firmware update installed (espota), restarting"); });
    ArduinoOTA.onError([](ota_error_t e) { Serial.printf("[OTA] error %u\n", e); });

    nutsrv::begin(NUT_UPS_NAME, UPS_MODEL, UPS_DESC, &g_info, &g_status);
    webupd::begin(OTA_PASSWORD, statusPage);
}

static void handleNetwork()
{
    bool up = WiFi.status() == WL_CONNECTED;
    if (up && !g_wifiWasUp)
    {
        printWifi();
        evlog::add("Wi-Fi connected, IP %s, %d dBm, AP %s ch %d",
                   WiFi.localIP().toString().c_str(), WiFi.RSSI(),
                   WiFi.BSSIDstr().c_str(), WiFi.channel());
        ntpStart();
        MDNS.end();
        if (MDNS.begin(HOSTNAME))
            MDNS.addService("nut", "tcp", 3493);
        ArduinoOTA.begin();
        Serial.printf("[NUT] serving UPS '%s' on %s:3493\n",
                      NUT_UPS_NAME, WiFi.localIP().toString().c_str());
    }
    else if (!up && g_wifiWasUp)
    {
        evlog::add("Wi-Fi connection lost, reconnecting");
        ntpPrepare();
    }
    g_wifiWasUp = up;

    if (g_ntpSynced)
    {
        g_ntpSynced = false;
        String from = ntpAnswering();
        if (from != g_ntpSource) // first sync, or another server answers now
        {
            g_ntpSource = from;
            evlog::add("Clock set via NTP from %s", from.length() ? from.c_str() : "?");
        }
    }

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
    evlog::begin();
    wdog::begin();
    delay(1500);
    Serial.println("\n==============================");
    Serial.println(" Riello UPS USB monitor (ESP32-S3)");
    Serial.println("==============================");
    Serial.println("Keys: i=GI s=RS e=RE n=GN p=poll d=dumps v=verbose w=wifi l=line coding");

    const char *why = wdog::previousRestart();
    evlog::add("Started (boot %lu, firmware %s), reason: %s", (unsigned long)evlog::bootCount(), FW_VERSION,
               why ? why : resetReasonText(esp_reset_reason()));

    if (!cyp::begin())
        Serial.println("USB host init FAILED");
    else
        Serial.println("Waiting for UPS on USB...");

    setupNetwork();
}

void loop()
{
    wdog::loopAlive();
    handleSerial();
    handleNetwork();
    wdog::check(WiFi.status() == WL_CONNECTED);
    updateLed();

    if (!cyp::isReady())
    {
        if (g_upsConnected)
        {
            g_upsConnected = false;
            evlog::add("UPS disconnected from USB");
        }
        g_info.valid = false;
        g_status.valid = false;
        delay(20);
        return;
    }

    if (cyp::attachCount() != g_seenAttach)
    {
        g_seenAttach = cyp::attachCount();
        g_upsConnected = true;
        g_failStreak = 0;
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
