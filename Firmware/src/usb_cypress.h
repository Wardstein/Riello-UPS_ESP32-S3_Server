// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// USB host transport for Riello UPS units that use the Cypress HID-to-serial
// bridge (VID 04B4, PID 5500). Mirrors NUT's drivers/riello_usb.c:
//  - line setup via HID SET_REPORT (feature) B0 04 00 00 03 -> 1200 baud 8N1
//  - every 8-byte packet = [0x30 + payload length][up to 7 payload bytes]

#include <Arduino.h>

namespace cyp
{
    // Install USB host stack and start the USB tasks.
    bool begin();

    // True while a device is opened, claimed and the IN pipe is running.
    bool isReady();

    // Increments every time a new device has been attached and opened.
    uint32_t attachCount();

    // Send the Cypress feature report (serial line settings).
    bool setLineCoding();

    // Send raw serial bytes; split into 7-byte packets like NUT does.
    bool write(const uint8_t *data, size_t len);

    // Read received serial bytes (payload only, length headers stripped).
    size_t read(uint8_t *buf, size_t maxLen, uint32_t timeoutMs);

    // Drop all bytes currently buffered from the UPS.
    void flush();
}
