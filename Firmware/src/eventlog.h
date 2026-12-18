// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Small event log (power lost/back, USB, Wi-Fi, restarts) for the status page.
// Kept in RTC memory: survives restarts and watchdog resets, not a power loss.

#include <Arduino.h>

namespace evlog
{
    static const int MAX_EVENTS = 32;

    void begin();         // call first in setup(): validates the buffer, counts the boot
    void add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    uint32_t bootCount(); // boots since the last power loss
    bool timeValid();     // true once NTP has set the clock
    String htmlRows();    // <tr> rows, newest first
}
