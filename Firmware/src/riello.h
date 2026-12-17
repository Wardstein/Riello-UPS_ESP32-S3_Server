// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Riello GPSER protocol (as used by NUT drivers/riello.c + riello_usb.c).
// Request frame: STX 0x20 0x22 <C1> <C2> '0' '0' <CRC x4> ETX
// Numbers in replies are "nibble + 0x30" digits (0x3A..0x3F = 10..15).

#include <Arduino.h>

namespace riello
{
    enum Result
    {
        OK,
        IO_ERROR,
        TIMEOUT,
        NAK,
        BAD_CRC,
    };
    const char *resultName(Result r);

    extern bool debugFrames; // dump TX/RX frames to Serial

    struct Info
    {
        bool valid = false;
        char ident[17] = {};
        char model[17] = {};
        char version[13] = {};
        char idBytes[13] = {};
        uint8_t crcMode = 0; // gpser_error_control
        bool inputMono = true;
        bool outputMono = true;
        int numBat = 0;

        // Nominal values from GN (nominalValid=false -> NUT 12 V defaults)
        bool nominalValid = false;
        int nomVA = 0, nomW = 0;
        int nomBatV = 12, nomBatAh = 0;
        int nomOutV = 0;
        float nomOutFreq = 0;

        // Range for the local battery charge estimate (NUT riello_usb defaults)
        float battVoltLow = 10.4f, battVoltHigh = 13.0f;
    };

    // CHRG is kept until the charging bit has been off this long (float flicker).
    static const uint32_t CHRG_OFF_HOLD_MS = 30000;

    struct Status
    {
        bool valid = false;
        uint32_t timestampMs = 0;
        uint8_t statusCode[5] = {};
        float inputFreq = 0, inputVoltage = 0;
        float outputFreq = 0, outputVoltage = 0;
        float bypassFreq = -1, bypassVoltage = -1; // -1 = not available
        float batteryVoltage = 0;
        int load = 0;            // %
        int batteryCharge = -1;  // %, -1 = unknown
        int runtimeSec = -1;     // -1 = unknown
        bool chargeEstimated = false;  // computed from voltage, not reported
        bool runtimeEstimated = false;
        int temperature = -1;    // degC, -1 = unknown
        bool ol = false, ob = false, lb = false, off = false, bypass = false;
        bool over = false, trim = false, boost = false, rb = false, chrg = false;
        bool chrgSeen = false;       // raw charging bit seen at least once
        uint32_t chrgLastSeenMs = 0; // last poll with the raw charging bit on
        String nutStatus() const; // e.g. "OL CHRG"
    };

    // Send a 2-letter command and receive the reply frame (STX..ETX).
    // GI is always sent with crcMode 0; other commands use info.crcMode.
    Result command(char c1, char c2, uint8_t crcMode,
                   uint8_t *reply, size_t replyMax, size_t &replyLen);

    Result readInfo(Info &info);    // GI
    Result readNominal(Info &info); // GN (needs GI first)
    Result readStatus(const Info &info, Status &st);

    void dumpFrame(const char *label, const uint8_t *buf, size_t len);
    void printInfo(const Info &info);
    void printStatus(const Status &st);
}
