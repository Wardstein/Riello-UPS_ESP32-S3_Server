// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Firmware update over HTTP (port 80). The PC only makes an outgoing
// connection, so no firewall rule is needed (unlike espota):
//   curl -F "firmware=@.pio/build/esp32s3/firmware.bin" http://<esp-ip>/update
// With OTA_PASSWORD set, add: -u admin:<OTA_PASSWORD>
// Also serves GET / (status page) and POST /restart (no password, the page
// asks for confirmation and sends a per-boot random token).

#include <Arduino.h>

namespace webupd
{
    // page builds the HTML for GET / (status page); empty password = no auth
    void begin(const char *password, String (*page)());
    void handle();                    // call often from loop()
    const String &restartToken();     // hidden field "token" of the restart form
}
