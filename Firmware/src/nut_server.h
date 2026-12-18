// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Minimal read-only NUT network server (upsd protocol, TCP 3493).
// Enough for: upsc, upsmon (secondary), and dummy-ups in repeater mode
// (ups.conf: driver = dummy-ups, port = <name>@<esp-ip>).

#include <Arduino.h>
#include <IPAddress.h>
#include "riello.h"

namespace nutsrv
{
    // Data older than this is reported as ERR DATA-STALE.
    static const uint32_t STALE_AFTER_MS = 30000;

    // model: shown as device.model / ups.model (empty = use the GI model code)
    void begin(const char *upsName, const char *model, const char *desc,
               const riello::Info *info, const riello::Status *status);
    void handle(); // call often from loop()

    struct ClientInfo
    {
        IPAddress ip;
        uint32_t connectedS; // seconds since connect
        uint32_t idleS;      // seconds since its last request
        uint32_t requests;
        bool loggedIn;       // LOGIN sent (upsmon)
    };
    int clients(ClientInfo *out, int max); // currently open connections
}
