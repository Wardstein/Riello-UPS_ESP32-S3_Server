// SPDX-License-Identifier: GPL-2.0-or-later
#include "nut_server.h"
#include "usb_cypress.h"
#include "eventlog.h"
#include "version.h"
#include <WiFi.h>
#include <vector>
#include <errno.h>
#include <lwip/sockets.h>

namespace nutsrv
{
    static const uint16_t PORT = 3493;

    static bool sockAlive(WiFiClient &s);
    static const int MAX_CLIENTS = 8;
    static const size_t MAX_LINE = 256;
    static const uint32_t IDLE_TIMEOUT_MS = 120000; // drop silent clients after 2 min
    // Connections open at least this long are logged as events (connect + disconnect).
    static const uint32_t ANNOUNCE_AFTER_MS = 60000;

    struct Client
    {
        WiFiClient sock;
        String line;
        uint32_t lastActivity = 0;
        bool loggedIn = false;
        bool active = false;    // slot holds a connection (until dropClient)
        bool announced = false; // "connected" event logged (long-lived connection)
        IPAddress ip;           // kept, the socket forgets it once closed
        uint32_t since = 0;     // millis() at connect
        uint32_t requests = 0;
    };

    static WiFiServer s_server(PORT);
    static Client s_clients[MAX_CLIENTS];
    static String s_upsName;
    static String s_modelOverride;
    static String s_desc;
    static const riello::Info *s_info = nullptr;
    static const riello::Status *s_status = nullptr;
    static int s_numLogins = 0;
    static uint32_t s_rejected = 0; // connections refused because all slots were busy

    struct Var
    {
        String name;
        String value;
        bool number;
    };

    static String trim(const char *s)
    {
        String r(s);
        r.trim();
        return r;
    }

    static bool dataOk()
    {
        return s_info && s_status && s_info->valid && s_status->valid && cyp::isReady() &&
               millis() - s_status->timestampMs < STALE_AFTER_MS;
    }

    static void buildVars(std::vector<Var> &v)
    {
        const riello::Info &i = *s_info;
        const riello::Status &s = *s_status;
        auto str = [&v](const char *n, const String &val) { v.push_back({n, val, false}); };
        auto num = [&v](const char *n, const String &val) { v.push_back({n, val, true}); };

        String model = s_modelOverride.length() ? s_modelOverride : trim(i.model);
        str("device.mfr", "Riello");
        str("device.model", model);
        str("device.part", trim(i.model)); // model code reported by GI
        str("device.type", "ups");
        str("driver.name", "riello-esp32s3");
        str("driver.version", FW_VERSION);
        str("ups.mfr", "Riello");
        str("ups.model", model);
        str("ups.firmware", trim(i.version));
        str("ups.status", s.nutStatus());

        // Diagnostics of the ESP32 bridge itself
        num("device.uptime", String(millis() / 1000));
        num("driver.debug.reset_reason", String((int)esp_reset_reason()));
        num("driver.debug.wifi_rssi", String(WiFi.RSSI()));
        num("driver.debug.free_heap", String(ESP.getFreeHeap()));
        char raw[16];
        snprintf(raw, sizeof(raw), "%02X %02X %02X %02X %02X", s.statusCode[0], s.statusCode[1],
                 s.statusCode[2], s.statusCode[3], s.statusCode[4]);
        str("driver.debug.status_raw", raw);
        num("driver.debug.chrg_last_seen_s",
            s.chrgSeen ? String((millis() - s.chrgLastSeenMs) / 1000) : String(-1));
        num("driver.debug.data_age_s", String((millis() - s.timestampMs) / 1000));
        int active = 0;
        for (auto &o : s_clients)
            if (sockAlive(o.sock))
                active++;
        num("driver.debug.nut_clients", String(active));
        num("driver.debug.nut_rejected", String(s_rejected));

        num("input.voltage", String(s.inputVoltage, 0));
        num("input.frequency", String(s.inputFreq, 1));
        num("output.voltage", String(s.outputVoltage, 0));
        num("output.frequency", String(s.outputFreq, 1));
        if (s.bypassVoltage >= 0)
        {
            num("input.bypass.voltage", String(s.bypassVoltage, 0));
            num("input.bypass.frequency", String(s.bypassFreq, 1));
        }
        num("ups.load", String(s.load));
        if (s.temperature >= 0)
            num("ups.temperature", String(s.temperature));

        num("battery.voltage", String(s.batteryVoltage, 1));
        num("battery.voltage.low", String(i.battVoltLow, 1));
        num("battery.voltage.high", String(i.battVoltHigh, 1));
        if (s.batteryCharge >= 0)
            num("battery.charge", String(s.batteryCharge));
        if (s.runtimeSec >= 0)
            num("battery.runtime", String(s.runtimeSec));

        if (i.nominalValid)
        {
            num("ups.power.nominal", String(i.nomVA));
            num("ups.realpower.nominal", String(i.nomW));
            num("battery.voltage.nominal", String(i.nomBatV));
            num("battery.capacity", String(i.nomBatAh));
            num("output.voltage.nominal", String(i.nomOutV));
            num("output.frequency.nominal", String(i.nomOutFreq, 1));
        }
    }

    // Split a protocol line into words, honouring "quoted strings" and \ escapes.
    static std::vector<String> tokenize(const String &line)
    {
        std::vector<String> out;
        String cur;
        bool inQuote = false, have = false;
        for (size_t k = 0; k < line.length(); k++)
        {
            char c = line[k];
            if (c == '\\' && k + 1 < line.length())
            {
                cur += line[++k];
                have = true;
            }
            else if (c == '"')
            {
                inQuote = !inQuote;
                have = true;
            }
            else if (!inQuote && (c == ' ' || c == '\t'))
            {
                if (have)
                    out.push_back(cur);
                cur = "";
                have = false;
            }
            else
            {
                cur += c;
                have = true;
            }
        }
        if (have)
            out.push_back(cur);
        return out;
    }

    static String quote(const String &s)
    {
        String r = "\"";
        for (size_t k = 0; k < s.length(); k++)
        {
            if (s[k] == '"' || s[k] == '\\')
                r += '\\';
            r += s[k];
        }
        return r + "\"";
    }

    static void send(Client &c, const String &s)
    {
        c.sock.print(s);
        c.sock.print("\n");
    }

    static bool checkUps(Client &c, const std::vector<String> &t, size_t idx)
    {
        if (t.size() <= idx)
        {
            send(c, "ERR INVALID-ARGUMENT");
            return false;
        }
        if (t[idx] != s_upsName)
        {
            send(c, "ERR UNKNOWN-UPS");
            return false;
        }
        return true;
    }

    static void emptyList(Client &c, const String &what)
    {
        send(c, "BEGIN LIST " + what);
        send(c, "END LIST " + what);
    }

    static void process(Client &c, const String &line)
    {
        c.requests++;
        std::vector<String> t = tokenize(line);
        if (t.empty())
            return;
        String cmd = t[0];
        cmd.toUpperCase();

        if (cmd == "VER")
            send(c, "Network UPS Tools upsd 2.8.0 - ESP32-S3 Riello bridge");
        else if (cmd == "NETVER")
            send(c, "1.3");
        else if (cmd == "HELP")
            send(c, "Commands: HELP VER NETVER GET LIST USERNAME PASSWORD LOGIN LOGOUT");
        else if (cmd == "STARTTLS")
            send(c, "ERR FEATURE-NOT-CONFIGURED");
        else if (cmd == "USERNAME" || cmd == "PASSWORD")
            send(c, "OK"); // read-only server: no authentication
        else if (cmd == "LOGIN")
        {
            if (!checkUps(c, t, 1))
                return;
            if (!c.loggedIn)
            {
                c.loggedIn = true;
                s_numLogins++;
            }
            send(c, "OK");
        }
        else if (cmd == "PRIMARY" || cmd == "MASTER")
            send(c, "OK");
        else if (cmd == "LOGOUT")
        {
            send(c, "OK Goodbye");
            c.sock.stop();
        }
        else if (cmd == "LIST")
        {
            if (t.size() < 2)
            {
                send(c, "ERR INVALID-ARGUMENT");
                return;
            }
            String sub = t[1];
            sub.toUpperCase();
            if (sub == "UPS")
            {
                send(c, "BEGIN LIST UPS");
                send(c, "UPS " + s_upsName + " " + quote(s_desc));
                send(c, "END LIST UPS");
                return;
            }
            if (!checkUps(c, t, 2))
                return;
            if (sub == "VAR")
            {
                if (!dataOk())
                {
                    send(c, "ERR DATA-STALE");
                    return;
                }
                std::vector<Var> vars;
                buildVars(vars);
                send(c, "BEGIN LIST VAR " + s_upsName);
                for (auto &v : vars)
                    send(c, "VAR " + s_upsName + " " + v.name + " " + quote(v.value));
                send(c, "END LIST VAR " + s_upsName);
            }
            else if (sub == "CLIENT")
            {
                send(c, "BEGIN LIST CLIENT " + s_upsName);
                for (auto &o : s_clients)
                    if (sockAlive(o.sock))
                        send(c, "CLIENT " + s_upsName + " " + o.sock.remoteIP().toString());
                send(c, "END LIST CLIENT " + s_upsName);
            }
            else if (sub == "CMD" || sub == "RW")
                emptyList(c, sub + " " + s_upsName);
            else if ((sub == "ENUM" || sub == "RANGE") && t.size() >= 4)
                emptyList(c, sub + " " + s_upsName + " " + t[3]);
            else
                send(c, "ERR INVALID-ARGUMENT");
        }
        else if (cmd == "GET")
        {
            if (t.size() < 3)
            {
                send(c, "ERR INVALID-ARGUMENT");
                return;
            }
            String sub = t[1];
            sub.toUpperCase();
            if (!checkUps(c, t, 2))
                return;

            if (sub == "NUMLOGINS")
                send(c, "NUMLOGINS " + s_upsName + " " + String(s_numLogins));
            else if (sub == "UPSDESC")
                send(c, "UPSDESC " + s_upsName + " " + quote(s_desc));
            else if (sub == "VAR" || sub == "TYPE" || sub == "DESC")
            {
                if (t.size() < 4)
                {
                    send(c, "ERR INVALID-ARGUMENT");
                    return;
                }
                if (!dataOk())
                {
                    send(c, "ERR DATA-STALE");
                    return;
                }
                std::vector<Var> vars;
                buildVars(vars);
                for (auto &v : vars)
                {
                    if (v.name != t[3])
                        continue;
                    if (sub == "VAR")
                        send(c, "VAR " + s_upsName + " " + v.name + " " + quote(v.value));
                    else if (sub == "TYPE")
                        send(c, "TYPE " + s_upsName + " " + v.name + (v.number ? " NUMBER" : " STRING:64"));
                    else
                        send(c, "DESC " + s_upsName + " " + v.name + " " + quote("Description unavailable"));
                    return;
                }
                send(c, "ERR VAR-NOT-SUPPORTED");
            }
            else if (sub == "CMDDESC")
                send(c, "ERR CMD-NOT-SUPPORTED");
            else
                send(c, "ERR INVALID-ARGUMENT");
        }
        else if (cmd == "INSTCMD" || cmd == "SET" || cmd == "FSD")
            send(c, "ERR ACCESS-DENIED"); // read-only for now
        else
            send(c, "ERR UNKNOWN-COMMAND");
    }

    // WiFiClient::connected() in Arduino core 2.0.x probes with a zero-length
    // recv() and then reads a stale errno, so a fresh connection can be
    // reported as dead and never served. Probe the socket ourselves instead.
    static bool sockAlive(WiFiClient &s)
    {
        int fd = s.fd();
        if (fd < 0)
            return false;
        uint8_t b;
        errno = 0;
        int r = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
        if (r > 0)
            return true; // data waiting
        if (r == 0)
            return false; // orderly close by the peer
        return errno == EWOULDBLOCK || errno == EAGAIN; // idle but open
    }

    static String fmtAge(uint32_t s)
    {
        char buf[24];
        if (s >= 86400)
            snprintf(buf, sizeof(buf), "%lud %luh", s / 86400, s / 3600 % 24);
        else if (s >= 3600)
            snprintf(buf, sizeof(buf), "%luh %lum", s / 3600, s / 60 % 60);
        else
            snprintf(buf, sizeof(buf), "%lum", s / 60);
        return buf;
    }

    static void dropClient(Client &c)
    {
        // Only long-lived connections (NUT server, upsmon) are logged, so
        // short upsc-style queries don't flood the event log.
        if (c.active && c.announced)
            evlog::add("NUT client %s disconnected after %s", c.ip.toString().c_str(),
                       fmtAge((millis() - c.since) / 1000).c_str());
        c.active = false;
        c.announced = false;
        if (c.loggedIn && s_numLogins > 0)
            s_numLogins--;
        c.loggedIn = false;
        c.line = "";
        c.sock.stop();
    }

    int clients(ClientInfo *out, int max)
    {
        int n = 0;
        uint32_t now = millis();
        for (auto &c : s_clients)
        {
            if (n >= max || !c.active || !sockAlive(c.sock))
                continue;
            out[n].ip = c.ip;
            out[n].connectedS = (now - c.since) / 1000;
            out[n].idleS = (now - c.lastActivity) / 1000;
            out[n].requests = c.requests;
            out[n].loggedIn = c.loggedIn;
            n++;
        }
        return n;
    }

    void begin(const char *upsName, const char *model, const char *desc,
               const riello::Info *info, const riello::Status *status)
    {
        s_upsName = upsName;
        s_modelOverride = model ? model : "";
        s_desc = desc ? desc : "";
        s_info = info;
        s_status = status;
        s_server.begin();
        s_server.setNoDelay(true);
    }

    void handle()
    {
        // Accept new connections
        while (s_server.hasClient())
        {
            WiFiClient incoming = s_server.available();
            bool placed = false;
            for (auto &c : s_clients)
            {
                if (!sockAlive(c.sock))
                {
                    dropClient(c);
                    c.sock = incoming;
                    c.lastActivity = c.since = millis();
                    c.ip = incoming.remoteIP();
                    c.requests = 0;
                    c.active = true;
                    placed = true;
                    Serial.printf("[NUT] client %s connected\n", incoming.remoteIP().toString().c_str());
                    break;
                }
            }
            if (!placed)
            {
                s_rejected++;
                Serial.printf("[NUT] rejecting %s: all %d client slots busy\n",
                              incoming.remoteIP().toString().c_str(), MAX_CLIENTS);
                incoming.print("ERR MAX-CLIENTS\n");
                incoming.stop();
            }
        }

        // Service clients
        for (auto &c : s_clients)
        {
            if (!sockAlive(c.sock))
            {
                if (c.sock.fd() >= 0 || c.loggedIn || c.line.length())
                    dropClient(c); // release the socket of a closed client
                continue;
            }
            while (c.sock.available())
            {
                char ch = c.sock.read();
                c.lastActivity = millis();
                if (ch == '\r')
                    continue;
                if (ch == '\n')
                {
                    process(c, c.line);
                    c.line = "";
                    if (!sockAlive(c.sock))
                        break;
                }
                else if (c.line.length() < MAX_LINE)
                    c.line += ch;
            }
            if (c.active && !c.announced && millis() - c.since >= ANNOUNCE_AFTER_MS)
            {
                c.announced = true;
                evlog::add("NUT client %s connected", c.ip.toString().c_str());
            }
            if (sockAlive(c.sock) && millis() - c.lastActivity > IDLE_TIMEOUT_MS)
            {
                Serial.println("[NUT] dropping idle client");
                dropClient(c);
            }
        }
    }
}
