// SPDX-License-Identifier: GPL-2.0-or-later
#include "web_update.h"
#include <WebServer.h>
#include <Update.h>

namespace webupd
{
    static WebServer s_web(80);
    static String s_password;
    static bool s_rejected = false;
    static size_t s_written = 0;

    static bool authorized()
    {
        return s_password.isEmpty() || s_web.authenticate("admin", s_password.c_str());
    }

    static void onUpload()
    {
        HTTPUpload &up = s_web.upload();
        switch (up.status)
        {
        case UPLOAD_FILE_START:
            s_rejected = !authorized();
            s_written = 0;
            if (s_rejected)
                return;
            Serial.printf("[WEB-OTA] receiving %s\n", up.filename.c_str());
            if (!Update.begin(UPDATE_SIZE_UNKNOWN))
                Update.printError(Serial);
            break;
        case UPLOAD_FILE_WRITE:
            if (s_rejected || Update.hasError())
                return;
            if (Update.write(up.buf, up.currentSize) != up.currentSize)
                Update.printError(Serial);
            s_written += up.currentSize;
            break;
        case UPLOAD_FILE_END:
            if (s_rejected)
                return;
            if (Update.end(true))
                Serial.printf("[WEB-OTA] %u bytes written OK\n", (unsigned)s_written);
            else
                Update.printError(Serial);
            break;
        case UPLOAD_FILE_ABORTED:
            if (!s_rejected)
            {
                Update.abort();
                Serial.println("[WEB-OTA] upload aborted");
            }
            break;
        }
    }

    static void onUploadDone()
    {
        if (s_rejected || !authorized())
        {
            s_web.requestAuthentication();
            return;
        }
        if (Update.hasError() || s_written == 0)
        {
            s_web.send(500, "text/plain", "Update FAILED (see serial log)\n");
            return;
        }
        s_web.send(200, "text/plain", "Update OK, rebooting\n");
        delay(500);
        ESP.restart();
    }

    void begin(const char *password)
    {
        s_password = password ? password : "";
        s_web.on("/", HTTP_GET, []() {
            s_web.send(200, "text/plain",
                       "Riello UPS NUT bridge\n"
                       "Firmware update: POST multipart field 'firmware' to /update\n");
        });
        s_web.on("/update", HTTP_POST, onUploadDone, onUpload);
        s_web.begin();
    }

    void handle()
    {
        s_web.handleClient();
    }
}
