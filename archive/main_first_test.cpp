#include <Arduino.h>

extern "C"
{
#include "usb/usb_host.h"
}

usb_host_client_handle_t client_hdl = nullptr;
usb_device_handle_t g_dev_hdl = nullptr;

void startRead();

static uint8_t rielloBuffer[512];
static uint16_t rielloPos = 0;
static uint32_t packetCount = 0;

static void transfer_cb(usb_transfer_t *transfer)
{
    Serial.printf(
        "\nTransfer Status=%d actual=%d EP=0x%02X\n",
        transfer->status,
        transfer->actual_num_bytes,
        transfer->bEndpointAddress
    );

    //
    // RX Endpoint
    //
    if (transfer->bEndpointAddress == 0x81)
    {
        packetCount++;

        uint8_t payloadLen =
            transfer->data_buffer[0] & 0x07;

        Serial.printf(
            "Packet #%lu payloadLen=%u\n",
            packetCount,
            payloadLen
        );

        Serial.print("RAW: ");

        for (int i = 0; i < transfer->actual_num_bytes; i++)
        {
            Serial.printf(
                "%02X ",
                transfer->data_buffer[i]
            );
        }
        Serial.println();

        
        Serial.print("ASCII: ");

        for(uint8_t i = 0; i < payloadLen; i++)
        {
            char c =
                transfer->data_buffer[i + 1];

            if(c >= 32 && c <= 126)
                Serial.print(c);
            else
                Serial.print('.');
        }

        Serial.println();

        Serial.print("PAYLOAD: ");

        for (uint8_t i = 0; i < payloadLen; i++)
        {
            uint8_t b =
                transfer->data_buffer[i + 1];

            Serial.printf(
                "%02X ",
                b
            );

            if (rielloPos <
                sizeof(rielloBuffer))
            {
                rielloBuffer[
                    rielloPos++
                ] = b;
            }
        }

        Serial.println();

        //
        // ETX gefunden?
        //
        if (rielloPos > 0 &&
            rielloBuffer[rielloPos - 1] == 0x03)
        {
            Serial.println();
            Serial.println(
                "===== COMPLETE RIELLO FRAME ====="
            );

            for(uint16_t i=0; i<rielloPos; i++)
            {
                Serial.printf(
                    "%02X ",
                    rielloBuffer[i]
                );
            }

            Serial.println();
            Serial.println(
                "================================="
            );

            rielloPos = 0;
        }

        usb_host_transfer_free(
            transfer
        );

        // startRead();
        static bool reReadDone = false;
        if (!reReadDone)
        {
            reReadDone = true;

            delay(500);

            startRead();
        }        

        return;
    }

    //
    // OUT oder Control Transfers
    //
    usb_host_transfer_free(
        transfer
    );
}

void usbLibTask(void *arg)
{
    while (true)
    {
        uint32_t event_flags;

        usb_host_lib_handle_events(
            portMAX_DELAY,
            &event_flags
        );

        if (event_flags)
        {
            Serial.printf(
                "[LIB] Event Flags: 0x%08lX\n",
                event_flags
            );
        }
    }
}

bool sendFeatureReport()
{
    usb_transfer_t *transfer;

    esp_err_t err =
        usb_host_transfer_alloc(
            64,
            0,
            &transfer
        );

    if (err != ESP_OK)
        return false;

    transfer->callback = transfer_cb;

    uint8_t *buf =
        transfer->data_buffer;

    buf[0] = 0x21;
    buf[1] = 0x09;

    buf[2] = 0x00;
    buf[3] = 0x03;

    buf[4] = 0x00;
    buf[5] = 0x00;

    buf[6] = 0x05;
    buf[7] = 0x00;

    buf[8]  = 0xB0;
    buf[9]  = 0x04;
    buf[10] = 0x00;
    buf[11] = 0x00;
    buf[12] = 0x03;

    transfer->device_handle =
        g_dev_hdl;

    transfer->num_bytes = 13;

    err =
        usb_host_transfer_submit_control(
            client_hdl,
            transfer
        );

    Serial.printf(
        "submit_control=%d\n",
        err
    );

    return err == ESP_OK;
}

bool sendInterruptPacket(
    const uint8_t *data,
    size_t len)
{
    usb_transfer_t *transfer;

    esp_err_t err =
        usb_host_transfer_alloc(
            len,
            0,
            &transfer
        );

    if (err != ESP_OK)
    {
        Serial.printf(
            "transfer_alloc failed=%d\n",
            err
        );
        return false;
    }

    transfer->callback =
        transfer_cb;

    transfer->device_handle =
        g_dev_hdl;

    transfer->bEndpointAddress =
        0x02;

    memcpy(
        transfer->data_buffer,
        data,
        len
    );

    transfer->num_bytes = len;

    err =
        usb_host_transfer_submit(
            transfer
        );

    Serial.printf(
        "submit_interrupt_out=%d\n",
        err
    );

    return err == ESP_OK;
}

void startRead()
{
    usb_transfer_t *transfer;

    esp_err_t err =
        usb_host_transfer_alloc(
            8,
            0,
            &transfer
        );

    if (err != ESP_OK)
    {
        Serial.printf(
            "read alloc failed=%d\n",
            err
        );
        return;
    }

    transfer->callback =
        transfer_cb;

    transfer->context =
        nullptr;

    transfer->device_handle =
        g_dev_hdl;

    transfer->bEndpointAddress =
        0x81;

    transfer->num_bytes =
        8;

    memset(
        transfer->data_buffer,
        0,
        8
    );

    err =
        usb_host_transfer_submit(
            transfer
        );

    if (err != ESP_OK)
    {
        Serial.printf(
            "submit_interrupt_in=%d\n",
            err
        );

        usb_host_transfer_free(
            transfer
        );
    }
}

static void usb_client_event_cb(
    const usb_host_client_event_msg_t *event,
    void *arg)
{
    switch (event->event)
    {
        case USB_HOST_CLIENT_EVENT_NEW_DEV:
        {
            Serial.printf(
                "\n[CLIENT] NEW DEVICE addr=%d\n",
                event->new_dev.address
            );

            usb_device_handle_t dev_hdl;

            esp_err_t err =
                usb_host_device_open(
                    client_hdl,
                    event->new_dev.address,
                    &dev_hdl
                );

            Serial.printf(
                "usb_host_device_open() = %d\n",
                err
            );

            if (err != ESP_OK)
                break;

            g_dev_hdl = dev_hdl;

            const usb_device_desc_t *desc;

            err =
                usb_host_get_device_descriptor(
                    dev_hdl,
                    &desc
                );

            Serial.printf(
                "get_descriptor() = %d\n",
                err
            );

            if (err == ESP_OK)
            {
                Serial.printf(
                    "VID=%04X PID=%04X\n",
                    desc->idVendor,
                    desc->idProduct
                );
            }

            err =
                usb_host_interface_claim(
                    client_hdl,
                    dev_hdl,
                    0,
                    0
                );

            Serial.printf(
                "usb_host_interface_claim() = %d\n",
                err
            );

            if (err == ESP_OK)
            {
                Serial.println();
                Serial.println(
                    "Sending Cypress Feature Report..."
                );

                sendFeatureReport();

                delay(3000);

uint8_t gi[] =
{
    0x02,
    0x20,
    0x22,
    0x47,
    0x49,
    0x30,
    0x30,
    0x30,
    0x31,
    0x33,
    0x32,
    0x03
};

Serial.print("GI RAW: ");

for(int i=0;i<12;i++)
{
    Serial.printf("%02X ", gi[i]);
}

Serial.println();

                uint8_t frame1[8] =
                {
                    0x37,
                    0x02,
                    0x20,
                    0x22,
                    0x47,
                    0x49,
                    0x30,
                    0x30
                };

                uint8_t frame2[8] =
                {
                    0x35,
                    0x30,
                    0x31,
                    0x33,
                    0x32,
                    0x03,
                    0x00,
                    0x00
                };

                Serial.println(
                    "Sending GI frame #1"
                );

Serial.print("TX1: ");

for (int i = 0; i < 8; i++)
{
    Serial.printf(
        "%02X ",
        frame1[i]
    );
}

Serial.println();

                sendInterruptPacket(
                    frame1,
                    sizeof(frame1)
                );

                delay(2000);

                Serial.println(
                    "Sending GI frame #2"
                );

Serial.print("TX2: ");

for (int i = 0; i < 8; i++)
{
    Serial.printf(
        "%02X ",
        frame2[i]
    );
}

Serial.println();
                sendInterruptPacket(
                    frame2,
                    sizeof(frame2)
                );

                delay(5000);

                Serial.println(
                    "Starting RX..."
                );

                startRead();
            }

            break;
        }

        case USB_HOST_CLIENT_EVENT_DEV_GONE:
        {
            Serial.println(
                "[CLIENT] DEVICE GONE"
            );
            break;
        }

        default:
        {
            Serial.printf(
                "[CLIENT] UNKNOWN EVENT %d\n",
                event->event
            );
            break;
        }
    }
}

void usbClientTask(void *arg)
{
    while (true)
    {
        usb_host_client_handle_events(
            client_hdl,
            portMAX_DELAY
        );
    }
}

void setup()
{
    Serial.begin(115200);

    delay(2000);

    Serial.println();
    Serial.println("===========");
    Serial.println("Riello USB Test");
    Serial.println("===========");

    usb_host_config_t host_config =
    {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1
    };

    esp_err_t err =
        usb_host_install(
            &host_config
        );

    Serial.printf(
        "usb_host_install() = %d\n",
        err
    );

    xTaskCreatePinnedToCore(
        usbLibTask,
        "usb_lib",
        4096,
        nullptr,
        20,
        nullptr,
        0
    );

    usb_host_client_config_t client_config =
    {
        .is_synchronous = false,
        .max_num_event_msg = 10,
        .async =
        {
            .client_event_callback =
                usb_client_event_cb,

            .callback_arg = nullptr
        }
    };

    err =
        usb_host_client_register(
            &client_config,
            &client_hdl
        );

    Serial.printf(
        "usb_host_client_register() = %d\n",
        err
    );

    xTaskCreatePinnedToCore(
        usbClientTask,
        "usb_client",
        4096,
        nullptr,
        20,
        nullptr,
        0
    );

    Serial.println(
        "Waiting for USB device..."
    );
}

void loop()
{
    delay(1000);
}