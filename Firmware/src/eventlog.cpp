// SPDX-License-Identifier: GPL-2.0-or-later
#include "eventlog.h"
#include <esp_attr.h>
#include <Preferences.h>
#include <time.h>

namespace evlog
{
    struct Event
    {
        uint32_t epoch;   // 0 = clock not set yet
        uint32_t uptimeS; // seconds since that boot
        uint16_t boot;
        char text[86];
    };

    struct Log
    {
        uint32_t magic;
        uint32_t boots;
        uint32_t head;  // next slot
        uint32_t count;
        Event ev[MAX_EVENTS];
        uint32_t sum;
    };

    // Change the magic (RTC) and NVS_VERSION (flash) when the layout changes,
    // so an old log is discarded instead of misread.
    static const uint32_t MAGIC = 0x45564C32; // "EVL2"
    static const uint32_t NVS_VERSION = 2;
    RTC_NOINIT_ATTR static Log r_log;

    struct Meta
    {
        uint32_t version, boots, head, count;
    };
    static Preferences s_nvs;
    static bool s_nvsOk = false;

    static uint32_t checksum()
    {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(&r_log);
        uint32_t s = 0x1234;
        for (size_t i = 0; i < offsetof(Log, sum); i++)
            s = s * 31 + p[i];
        return s;
    }

    // ---- flash copy (one NVS entry per event slot plus "meta") ----

    static void saveMeta()
    {
        if (!s_nvsOk)
            return;
        Meta m = {NVS_VERSION, r_log.boots, r_log.head, r_log.count};
        s_nvs.putBytes("meta", &m, sizeof(m));
    }

    static void saveEvent(uint32_t slot)
    {
        if (!s_nvsOk)
            return;
        char key[6];
        snprintf(key, sizeof(key), "e%lu", (unsigned long)slot);
        s_nvs.putBytes(key, &r_log.ev[slot], sizeof(Event));
    }

    static bool loadFromFlash()
    {
        Meta m;
        if (!s_nvsOk || s_nvs.getBytes("meta", &m, sizeof(m)) != sizeof(m) ||
            m.version != NVS_VERSION || m.head >= MAX_EVENTS || m.count > MAX_EVENTS)
            return false;
        r_log.boots = m.boots;
        r_log.head = m.head;
        r_log.count = m.count;
        for (uint32_t i = 0; i < MAX_EVENTS; i++)
        {
            char key[6];
            snprintf(key, sizeof(key), "e%lu", (unsigned long)i);
            s_nvs.getBytes(key, &r_log.ev[i], sizeof(Event));
        }
        return true;
    }

    // ----

    void begin()
    {
        s_nvsOk = s_nvs.begin("evlog", false);
        bool rtcOk = r_log.magic == MAGIC && r_log.head < MAX_EVENTS &&
                     r_log.count <= MAX_EVENTS && r_log.sum == checksum();
        if (!rtcOk)
        {
            // Power-on: RTC memory is empty, take the log from flash.
            memset(&r_log, 0, sizeof(r_log));
            r_log.magic = MAGIC;
            loadFromFlash();
        }
        else if (s_nvsOk && s_nvs.getBytesLength("meta") == 0)
        {
            // First start of a firmware with flash storage: keep the RTC log.
            for (uint32_t i = 0; i < MAX_EVENTS; i++)
                saveEvent(i);
        }
        r_log.boots++;
        r_log.sum = checksum();
        saveMeta();
    }

    uint32_t bootCount() { return r_log.boots; }

    bool timeValid() { return time(nullptr) > 1700000000; }

    // Once the clock is set, give this boot's earlier events their real time.
    static void backfillTimes()
    {
        if (!timeValid())
            return;
        uint32_t now = time(nullptr);
        uint32_t upNow = millis() / 1000;
        for (uint32_t i = 0; i < MAX_EVENTS; i++)
        {
            Event &e = r_log.ev[i];
            if (!e.epoch && e.boot == r_log.boots && e.uptimeS <= upNow)
            {
                e.epoch = now - (upNow - e.uptimeS);
                saveEvent(i);
            }
        }
    }

    void add(const char *fmt, ...)
    {
        backfillTimes();
        uint32_t slot = r_log.head;
        Event &e = r_log.ev[slot];
        e.epoch = timeValid() ? (uint32_t)time(nullptr) : 0;
        e.uptimeS = millis() / 1000;
        e.boot = (uint16_t)r_log.boots;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(e.text, sizeof(e.text), fmt, ap);
        va_end(ap);
        r_log.head = (r_log.head + 1) % MAX_EVENTS;
        if (r_log.count < MAX_EVENTS)
            r_log.count++;
        r_log.sum = checksum();
        saveEvent(slot);
        saveMeta();
        Serial.printf("[EVT] %s\n", e.text);
    }

    static void escape(String &out, const char *s)
    {
        for (; *s; s++)
        {
            if (*s == '<') out += "&lt;";
            else if (*s == '>') out += "&gt;";
            else if (*s == '&') out += "&amp;";
            else out += *s;
        }
    }

    String htmlRows()
    {
        String out;
        backfillTimes();
        r_log.sum = checksum();
        for (uint32_t i = 0; i < r_log.count; i++)
        {
            const Event &e = r_log.ev[(r_log.head + MAX_EVENTS - 1 - i) % MAX_EVENTS];
            char when[40];
            time_t t = e.epoch;
            if (t)
            {
                struct tm tm;
                localtime_r(&t, &tm);
                strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
            }
            else
                snprintf(when, sizeof(when), "boot %u + %lus", e.boot, (unsigned long)e.uptimeS);
            char text[sizeof(e.text) + 1];
            memcpy(text, e.text, sizeof(e.text));
            text[sizeof(e.text)] = 0; // the buffer may hold garbage after a crash
            out += "<tr><td>";
            out += when;
            out += "</td><td>";
            escape(out, text);
            out += "</td></tr>\n";
        }
        return out;
    }
}
