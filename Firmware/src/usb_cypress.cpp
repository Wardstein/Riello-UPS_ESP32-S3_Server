// SPDX-License-Identifier: GPL-2.0-or-later
#include "usb_cypress.h"

extern "C"
{
#include "usb/usb_host.h"
#include "freertos/stream_buffer.h"
#include "freertos/semphr.h"
}

namespace cyp
{
    static const uint16_t RIELLO_VID = 0x04B4;
    static const uint16_t RIELLO_PID = 0x5500;

    // NUT waits 200 ms after every 8-byte packet (USB_WRITE_DELAY).
    static const uint32_t WRITE_DELAY_MS = 200;
    static const uint32_t XFER_TIMEOUT_MS = 1000;

    static usb_host_client_handle_t s_client = nullptr;
    static usb_device_handle_t s_dev = nullptr;

    static uint8_t s_ifNum = 0;
    static uint8_t s_epIn = 0;
    static uint8_t s_epOut = 0;
    static uint16_t s_mpsIn = 8;
    static uint16_t s_mpsOut = 8;

    static usb_transfer_t *s_inXfer = nullptr;
    static usb_transfer_t *s_outXfer = nullptr;
    static usb_transfer_t *s_ctrlXfer = nullptr;
    static volatile bool s_inActive = false;

    static volatile bool s_ready = false;
    static volatile uint32_t s_attachCount = 0;

    static StreamBufferHandle_t s_rx = nullptr;
    static SemaphoreHandle_t s_xferDone = nullptr;
    static SemaphoreHandle_t s_ioLock = nullptr;
    static volatile usb_transfer_status_t s_lastStatus = USB_TRANSFER_STATUS_COMPLETED;

    // ------------------------------------------------------------------
    // Transfer callbacks (run in the client task context)
    // ------------------------------------------------------------------

    static void inCallback(usb_transfer_t *t)
    {
        if (t->status == USB_TRANSFER_STATUS_COMPLETED)
        {
            if (t->actual_num_bytes > 0)
            {
                int n = t->data_buffer[0] & 0x07;
                if (n > t->actual_num_bytes - 1)
                    n = t->actual_num_bytes - 1;
                if (n > 0)
                {
                    if (xStreamBufferSend(s_rx, &t->data_buffer[1], n, 0) != (size_t)n)
                        Serial.println("[USB] RX buffer overflow");
                }
            }
        }
        else if (t->status != USB_TRANSFER_STATUS_TIMED_OUT)
        {
            Serial.printf("[USB] IN transfer ended, status=%d\n", t->status);
            s_inActive = false;
            return;
        }

        if (!s_ready)
        {
            s_inActive = false;
            return;
        }

        esp_err_t err = usb_host_transfer_submit(t);
        if (err != ESP_OK)
        {
            Serial.printf("[USB] IN resubmit failed: %s\n", esp_err_to_name(err));
            s_inActive = false;
        }
    }

    static void doneCallback(usb_transfer_t *t)
    {
        s_lastStatus = t->status;
        xSemaphoreGive(s_xferDone);
    }

    static bool submitAndWait(usb_transfer_t *t, bool control)
    {
        xSemaphoreTake(s_xferDone, 0); // clear stale completion

        esp_err_t err = control
            ? usb_host_transfer_submit_control(s_client, t)
            : usb_host_transfer_submit(t);

        if (err != ESP_OK)
        {
            Serial.printf("[USB] submit failed: %s\n", esp_err_to_name(err));
            return false;
        }

        if (xSemaphoreTake(s_xferDone, pdMS_TO_TICKS(XFER_TIMEOUT_MS)) != pdTRUE)
        {
            Serial.println("[USB] transfer timeout");
            return false;
        }

        if (s_lastStatus != USB_TRANSFER_STATUS_COMPLETED)
        {
            Serial.printf("[USB] transfer status=%d\n", s_lastStatus);
            return false;
        }
        return true;
    }

    // ------------------------------------------------------------------
    // Device open / close
    // ------------------------------------------------------------------

    static bool parseConfig(const usb_config_desc_t *cfg)
    {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(cfg);
        uint16_t total = cfg->wTotalLength;
        uint16_t off = 0;
        int curIf = -1;
        int chosenIf = -1;

        s_epIn = s_epOut = 0;

        while (off + 2 <= total)
        {
            uint8_t len = p[off];
            uint8_t type = p[off + 1];
            if (len < 2)
                break;

            if (type == 0x04 && len >= 9) // interface
            {
                curIf = p[off + 2];
                Serial.printf("  IF %d alt=%d eps=%d class=%02X sub=%02X proto=%02X\n",
                              p[off + 2], p[off + 3], p[off + 4],
                              p[off + 5], p[off + 6], p[off + 7]);
            }
            else if (type == 0x05 && len >= 7) // endpoint
            {
                uint8_t addr = p[off + 2];
                uint8_t attr = p[off + 3];
                uint16_t mps = p[off + 4] | (p[off + 5] << 8);
                static const char *kinds[] = {"CTRL", "ISO", "BULK", "INT"};
                Serial.printf("    EP 0x%02X %s mps=%u interval=%u\n",
                              addr, kinds[attr & 3], mps, p[off + 6]);

                if (chosenIf < 0)
                    chosenIf = curIf;
                if (curIf == chosenIf)
                {
                    if ((addr & 0x80) && !s_epIn)
                    {
                        s_epIn = addr;
                        s_mpsIn = mps;
                    }
                    else if (!(addr & 0x80) && !s_epOut)
                    {
                        s_epOut = addr;
                        s_mpsOut = mps;
                    }
                }
            }
            off += len;
        }

        s_ifNum = chosenIf < 0 ? 0 : chosenIf;
        return s_epIn && s_epOut;
    }

    static void freeTransfers()
    {
        if (s_inXfer && !s_inActive)
        {
            usb_host_transfer_free(s_inXfer);
            s_inXfer = nullptr;
        }
        if (s_outXfer)
        {
            usb_host_transfer_free(s_outXfer);
            s_outXfer = nullptr;
        }
        if (s_ctrlXfer)
        {
            usb_host_transfer_free(s_ctrlXfer);
            s_ctrlXfer = nullptr;
        }
    }

    static void closeDevice()
    {
        s_ready = false;

        // Wait (bounded) for a write in progress to finish.
        bool locked = xSemaphoreTake(s_ioLock, pdMS_TO_TICKS(2000)) == pdTRUE;

        if (s_dev)
        {
            usb_host_interface_release(s_client, s_dev, s_ifNum);
            freeTransfers();
            usb_host_device_close(s_client, s_dev);
            s_dev = nullptr;
        }

        if (locked)
            xSemaphoreGive(s_ioLock);
    }

    static void openDevice(uint8_t address)
    {
        if (s_dev)
        {
            Serial.printf("[USB] already have a device, ignoring addr %d\n", address);
            return;
        }

        esp_err_t err = usb_host_device_open(s_client, address, &s_dev);
        if (err != ESP_OK)
        {
            Serial.printf("[USB] device_open failed: %s\n", esp_err_to_name(err));
            s_dev = nullptr;
            return;
        }

        const usb_device_desc_t *dd;
        usb_host_get_device_descriptor(s_dev, &dd);
        Serial.printf("[USB] New device addr=%d VID=%04X PID=%04X\n",
                      address, dd->idVendor, dd->idProduct);
        if (dd->idVendor != RIELLO_VID || dd->idProduct != RIELLO_PID)
            Serial.println("[USB] WARNING: not the expected Riello/Cypress 04B4:5500, trying anyway");

        const usb_config_desc_t *cfg;
        err = usb_host_get_active_config_descriptor(s_dev, &cfg);
        if (err != ESP_OK || !parseConfig(cfg))
        {
            Serial.println("[USB] could not find IN/OUT endpoints");
            usb_host_device_close(s_client, s_dev);
            s_dev = nullptr;
            return;
        }
        Serial.printf("[USB] using IF %d, IN 0x%02X (mps %u), OUT 0x%02X (mps %u)\n",
                      s_ifNum, s_epIn, s_mpsIn, s_epOut, s_mpsOut);

        err = usb_host_interface_claim(s_client, s_dev, s_ifNum, 0);
        if (err != ESP_OK)
        {
            Serial.printf("[USB] interface_claim failed: %s\n", esp_err_to_name(err));
            usb_host_device_close(s_client, s_dev);
            s_dev = nullptr;
            return;
        }

        usb_host_transfer_alloc(s_mpsIn, 0, &s_inXfer);
        usb_host_transfer_alloc(s_mpsOut < 8 ? 8 : s_mpsOut, 0, &s_outXfer);
        usb_host_transfer_alloc(64, 0, &s_ctrlXfer);
        if (!s_inXfer || !s_outXfer || !s_ctrlXfer)
        {
            Serial.println("[USB] transfer_alloc failed");
            closeDevice();
            return;
        }

        s_outXfer->device_handle = s_dev;
        s_outXfer->bEndpointAddress = s_epOut;
        s_outXfer->callback = doneCallback;

        s_ctrlXfer->device_handle = s_dev;
        s_ctrlXfer->bEndpointAddress = 0;
        s_ctrlXfer->callback = doneCallback;

        s_inXfer->device_handle = s_dev;
        s_inXfer->bEndpointAddress = s_epIn;
        s_inXfer->callback = inCallback;
        s_inXfer->num_bytes = s_mpsIn;

        flush();
        s_ready = true;

        err = usb_host_transfer_submit(s_inXfer);
        if (err != ESP_OK)
        {
            Serial.printf("[USB] IN submit failed: %s\n", esp_err_to_name(err));
            closeDevice();
            return;
        }
        s_inActive = true;
        s_attachCount = s_attachCount + 1;
        Serial.println("[USB] device ready");
    }

    // ------------------------------------------------------------------
    // Tasks
    // ------------------------------------------------------------------

    static void clientEventCallback(const usb_host_client_event_msg_t *ev, void *)
    {
        switch (ev->event)
        {
        case USB_HOST_CLIENT_EVENT_NEW_DEV:
            openDevice(ev->new_dev.address);
            break;
        case USB_HOST_CLIENT_EVENT_DEV_GONE:
            Serial.println("[USB] device gone");
            closeDevice();
            break;
        default:
            break;
        }
    }

    static void usbLibTask(void *)
    {
        while (true)
        {
            uint32_t flags;
            usb_host_lib_handle_events(portMAX_DELAY, &flags);
            if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS)
                usb_host_device_free_all();
        }
    }

    // A device that finished enumeration before our client registered never
    // produces a NEW_DEV event for us, so also pick up devices already present.
    static void openPresentDevices()
    {
        uint8_t addrs[8];
        int n = 0;
        if (usb_host_device_addr_list_fill(sizeof(addrs), addrs, &n) != ESP_OK)
            return;
        for (int k = 0; k < n && !s_dev; k++)
        {
            Serial.printf("[USB] found already-attached device addr=%d\n", addrs[k]);
            openDevice(addrs[k]);
        }
    }

    static void usbClientTask(void *)
    {
        openPresentDevices();
        uint32_t lastScan = millis();
        while (true)
        {
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(500));
            if (s_dev)
                continue;
            // Safety net: periodically re-check while no device is open.
            if (millis() - lastScan > 2000)
            {
                lastScan = millis();
                usb_host_lib_info_t info;
                if (usb_host_lib_info(&info) == ESP_OK && info.num_devices > 0)
                    openPresentDevices();
            }
        }
    }

    // ------------------------------------------------------------------
    // Public API
    // ------------------------------------------------------------------

    bool begin()
    {
        s_rx = xStreamBufferCreate(1024, 1);
        s_xferDone = xSemaphoreCreateBinary();
        s_ioLock = xSemaphoreCreateMutex();

        usb_host_config_t hostCfg = {};
        hostCfg.skip_phy_setup = false;
        hostCfg.intr_flags = ESP_INTR_FLAG_LEVEL1;

        esp_err_t err = usb_host_install(&hostCfg);
        if (err != ESP_OK)
        {
            Serial.printf("[USB] host_install failed: %s\n", esp_err_to_name(err));
            return false;
        }

        xTaskCreatePinnedToCore(usbLibTask, "usb_lib", 4096, nullptr, 20, nullptr, 0);

        usb_host_client_config_t clientCfg = {};
        clientCfg.is_synchronous = false;
        clientCfg.max_num_event_msg = 10;
        clientCfg.async.client_event_callback = clientEventCallback;
        clientCfg.async.callback_arg = nullptr;

        err = usb_host_client_register(&clientCfg, &s_client);
        if (err != ESP_OK)
        {
            Serial.printf("[USB] client_register failed: %s\n", esp_err_to_name(err));
            return false;
        }

        xTaskCreatePinnedToCore(usbClientTask, "usb_client", 4096, nullptr, 19, nullptr, 0);
        return true;
    }

    bool isReady() { return s_ready && s_inActive; }

    uint32_t attachCount() { return s_attachCount; }

    bool setLineCoding()
    {
        if (!s_ready)
            return false;
        xSemaphoreTake(s_ioLock, portMAX_DELAY);

        uint8_t *b = s_ctrlXfer->data_buffer;
        usb_setup_packet_t *setup = reinterpret_cast<usb_setup_packet_t *>(b);
        setup->bmRequestType = 0x21; // OUT | class | interface
        setup->bRequest = 0x09;      // HID SET_REPORT
        setup->wValue = 0x0300;      // feature report, ID 0
        setup->wIndex = s_ifNum;
        setup->wLength = 5;
        const uint8_t data[5] = {0xB0, 0x04, 0x00, 0x00, 0x03}; // 1200 baud, 8 data bits
        memcpy(b + sizeof(usb_setup_packet_t), data, sizeof(data));
        s_ctrlXfer->num_bytes = sizeof(usb_setup_packet_t) + sizeof(data);

        bool ok = submitAndWait(s_ctrlXfer, true);
        xSemaphoreGive(s_ioLock);
        return ok;
    }

    bool write(const uint8_t *data, size_t len)
    {
        if (!s_ready)
            return false;
        xSemaphoreTake(s_ioLock, portMAX_DELAY);

        bool ok = true;
        for (size_t off = 0; off < len && ok && s_ready; off += 7)
        {
            size_t n = len - off < 7 ? len - off : 7;
            uint8_t *b = s_outXfer->data_buffer;
            memset(b, '0', 8); // NUT pads with ASCII '0'
            b[0] = 0x30 + n;
            memcpy(b + 1, data + off, n);
            s_outXfer->num_bytes = 8;

            ok = submitAndWait(s_outXfer, false);
            vTaskDelay(pdMS_TO_TICKS(WRITE_DELAY_MS));
        }

        xSemaphoreGive(s_ioLock);
        return ok && s_ready;
    }

    size_t read(uint8_t *buf, size_t maxLen, uint32_t timeoutMs)
    {
        return xStreamBufferReceive(s_rx, buf, maxLen, pdMS_TO_TICKS(timeoutMs));
    }

    void flush()
    {
        uint8_t tmp[64];
        while (xStreamBufferReceive(s_rx, tmp, sizeof(tmp), 0) > 0)
        {
        }
    }
}
