// SPDX-License-Identifier: GPL-2.0-or-later
#include "eventlog.h"
#include <esp_attr.h>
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

    // Change the magic when the layout changes, so an old buffer is discarded.
    static const uint32_t MAGIC = 0x45564C32; // "EVL2"
    RTC_NOINIT_ATTR static Log r_log;

    static uint32_t checksum()
    {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(&r_log);
        uint32_t s = 0x1234;
        for (size_t i = 0; i < offsetof(Log, sum); i++)
            s = s * 31 + p[i];
        return s;
    }

    void begin()
    {
        if (r_log.magic != MAGIC || r_log.head >= MAX_EVENTS ||
            r_log.count > MAX_EVENTS || r_log.sum != checksum())
        {
            memset(&r_log, 0, sizeof(r_log));
            r_log.magic = MAGIC;
        }
        r_log.boots++;
        r_log.sum = checksum();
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
        for (auto &e : r_log.ev)
            if (!e.epoch && e.boot == r_log.boots && e.uptimeS <= upNow)
                e.epoch = now - (upNow - e.uptimeS);
    }

    void add(const char *fmt, ...)
    {
        backfillTimes();
        Event &e = r_log.ev[r_log.head];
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
