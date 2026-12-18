// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Restarts the ESP32 when it is stuck, so the bridge recovers on its own:
//  - loop() has not run for LOOP_HANG_MS (checked from a timer)
//  - no UPS data for NO_DATA_MS, or no network for the same time
// After each such restart the limit doubles (10, 20, 40 ... 320 min), so a
// UPS that is simply unplugged doesn't cause a restart every 10 minutes.
// The backoff resets once UPS data arrives while the network is up.

#include <Arduino.h>

namespace wdog
{
    static const uint32_t LOOP_HANG_MS = 120000;
    static const uint32_t NO_DATA_MS = 10UL * 60 * 1000;

    void begin();               // call in setup(), after evlog::begin()
    void loopAlive();           // call every loop()
    void upsOk(bool networkUp); // call after each successful UPS poll
    void check(bool networkUp); // call every loop(); may restart
    const char *previousRestart(); // our reason for the last restart, or nullptr
}
