// SPDX-License-Identifier: GPL-2.0-or-later
#include "watchdog.h"
#include "eventlog.h"
#include <esp_attr.h>
#include <esp_timer.h>

namespace wdog
{
    enum Reason : uint32_t
    {
        NONE = 0,
        LOOP_HANG,
        NO_UPS_DATA,
        NO_NETWORK,
    };

    // Survive the restart (not a power loss), like the event log.
    static const uint32_t MAGIC = 0x57444F31; // "WDO1"
    RTC_NOINIT_ATTR static uint32_t r_magic;
    RTC_NOINIT_ATTR static uint32_t r_strikes;
    RTC_NOINIT_ATTR static uint32_t r_reason;

    static volatile uint32_t s_lastLoop = 0;
    static uint32_t s_lastUpsOk = 0;
    static uint32_t s_lastNetUp = 0;
    static Reason s_previous = NONE;
    static esp_timer_handle_t s_timer = nullptr;

    static uint32_t limitMs()
    {
        return NO_DATA_MS << (r_strikes < 5 ? r_strikes : 5);
    }

    static void restart(Reason why, const char *text)
    {
        evlog::add("Watchdog restart: %s", text);
        r_reason = why;
        if (r_strikes < 100)
            r_strikes++;
        delay(200); // let the serial line drain
        esp_restart();
    }

    static void onTimer(void *)
    {
        if (millis() - s_lastLoop > LOOP_HANG_MS)
            restart(LOOP_HANG, "main loop stuck for 2 min");
    }

    void begin()
    {
        if (r_magic != MAGIC)
        {
            r_magic = MAGIC;
            r_strikes = 0;
            r_reason = NONE;
        }
        if (esp_reset_reason() == ESP_RST_SW && r_reason <= NO_NETWORK)
            s_previous = (Reason)r_reason;
        r_reason = NONE;

        uint32_t now = millis();
        s_lastLoop = s_lastUpsOk = s_lastNetUp = now;

        esp_timer_create_args_t args = {};
        args.callback = onTimer;
        args.name = "wdog";
        if (esp_timer_create(&args, &s_timer) == ESP_OK)
            esp_timer_start_periodic(s_timer, 5ULL * 1000 * 1000);
    }

    void loopAlive() { s_lastLoop = millis(); }

    void upsOk(bool networkUp)
    {
        s_lastUpsOk = millis();
        if (networkUp)
            r_strikes = 0;
    }

    void check(bool networkUp)
    {
        uint32_t now = millis();
        if (networkUp)
            s_lastNetUp = now;
        uint32_t limit = limitMs();
        char text[48];
        if (now - s_lastUpsOk > limit)
        {
            snprintf(text, sizeof(text), "no UPS data for %lu min", (unsigned long)(limit / 60000));
            restart(NO_UPS_DATA, text);
        }
        if (now - s_lastNetUp > limit)
        {
            snprintf(text, sizeof(text), "no network for %lu min", (unsigned long)(limit / 60000));
            restart(NO_NETWORK, text);
        }
    }

    const char *previousRestart()
    {
        switch (s_previous)
        {
        case LOOP_HANG: return "watchdog (main loop stuck)";
        case NO_UPS_DATA: return "watchdog (no UPS data)";
        case NO_NETWORK: return "watchdog (no network)";
        default: return nullptr;
        }
    }
}
