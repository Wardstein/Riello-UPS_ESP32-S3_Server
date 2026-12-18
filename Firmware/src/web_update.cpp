// SPDX-License-Identifier: GPL-2.0-or-later
#include "web_update.h"
#include <WebServer.h>
#include <Update.h>
#include "eventlog.h"

namespace webupd
{
    static WebServer s_web(80);
    static String s_password;
    static bool s_rejected = false;
    static size_t s_written = 0;
    static String (*s_page)() = nullptr;
    static String s_restartToken;

    const String &restartToken() { return s_restartToken; }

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
        evlog::add("Firmware update installed (%u bytes), restarting", (unsigned)s_written);
        s_web.send(200, "text/plain", "Update OK, rebooting\n");
        delay(500);
        ESP.restart();
    }

    void begin(const char *password, String (*page)())
    {
        s_password = password ? password : "";
        s_page = page;
        s_web.on("/", HTTP_GET, []() {
            s_web.send(200, "text/html; charset=utf-8", s_page ? s_page() : String("Riello UPS NUT bridge"));
        });
        s_web.on("/update", HTTP_POST, onUploadDone, onUpload);
        // Restart button on the status page (POST, so link previews can't trigger it).
        // The form carries a random token that changes at every start: a bare
        // POST, an old browser tab, or another website can't restart the bridge.
        char token[17];
        snprintf(token, sizeof(token), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
        s_restartToken = token;
        s_web.on("/restart", HTTP_POST, []() {
            if (s_web.arg("token") != s_restartToken)
            {
                s_web.send(403, "text/plain; charset=utf-8",
                           "Restart refused: invalid or outdated token. Reload the status page and try again.\n");
                return;
            }
            evlog::add("Restart requested on the status page from %s",
                       s_web.client().remoteIP().toString().c_str());
            s_web.send(200, "text/html; charset=utf-8",
                       "<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
                       "<meta http-equiv=\"refresh\" content=\"20;url=/\"></head>"
                       "<body style=\"font-family:system-ui,sans-serif;margin:1.5em\">"
                       "<p>Restarting. This page reloads in 20 s.</p></body></html>");
            delay(500);
            ESP.restart();
        });
        s_web.begin();
    }

    void handle()
    {
        s_web.handleClient();
    }
}
