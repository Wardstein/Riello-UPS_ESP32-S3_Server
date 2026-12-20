// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Small event log (power lost/back, USB, network, restarts) for the status page.
// Working copy in RTC memory (survives restarts), every change is also written
// to flash (NVS), so the log survives a power loss of the ESP32, too. Each event
// is its own NVS entry: a few hundred bytes per event, negligible flash wear.

#include <Arduino.h>

namespace evlog
{
    static const int MAX_EVENTS = 32;

    void begin();         // call first in setup(): restores the log, counts the boot
    void add(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    uint32_t bootCount(); // boots since the log was created
    bool timeValid();     // true once NTP has set the clock
    String htmlRows();    // <tr> rows, newest first
}
