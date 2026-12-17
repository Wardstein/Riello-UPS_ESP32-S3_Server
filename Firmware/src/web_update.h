// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Firmware update over HTTP (port 80). The PC only makes an outgoing
// connection, so no firewall rule is needed (unlike espota):
//   curl -F "firmware=@.pio/build/esp32s3/firmware.bin" http://<esp-ip>/update
// With OTA_PASSWORD set, add: -u admin:<OTA_PASSWORD>

#include <Arduino.h>

namespace webupd
{
    void begin(const char *password); // empty = no authentication
    void handle();                    // call often from loop()
}
