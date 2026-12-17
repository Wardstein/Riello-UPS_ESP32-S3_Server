// SPDX-License-Identifier: GPL-2.0-or-later
#include "riello.h"
#include "usb_cypress.h"

namespace riello
{
    static const uint8_t STX = 0x02;
    static const uint8_t ETX = 0x03;
    static const uint8_t NAK_BYTE = 0x15;
    static const uint32_t REPLY_TIMEOUT_MS = 3000;

    bool debugFrames = false;

    const char *resultName(Result r)
    {
        switch (r)
        {
        case OK: return "OK";
        case IO_ERROR: return "IO_ERROR";
        case TIMEOUT: return "TIMEOUT";
        case NAK: return "NAK";
        case BAD_CRC: return "BAD_CRC";
        }
        return "?";
    }

    // CRC over buf[1 .. size-1] (STX excluded), see riello_calc_CRC().
    static uint16_t calcCrc(const uint8_t *buf, size_t size, uint8_t mode)
    {
        uint16_t crc = 0;
        if (mode)
        {
            crc = 0x554D;
            for (size_t i = 1; i < size; i++)
            {
                uint16_t pom = (crc ^ buf[i]) & 0x00FF;
                pom = (pom ^ (pom << 4)) & 0x00FF;
                pom = (pom << 8) ^ (pom << 3) ^ (pom >> 4);
                crc = (crc >> 8) ^ pom;
            }
        }
        else
        {
            for (size_t i = 1; i < size; i++)
                crc += buf[i];
        }
        return crc;
    }

    // Decode n "nibble+0x30" digits starting at buf[off].
    static uint32_t digits(const uint8_t *buf, size_t off, size_t n)
    {
        uint32_t v = 0;
        for (size_t i = 0; i < n; i++)
            v = (v << 4) | ((buf[off + i] - 0x30) & 0x0F);
        return v;
    }

    static bool testBit(const uint8_t *bytes, int n)
    {
        return (bytes[n / 8] >> (n % 8)) & 1;
    }

    void dumpFrame(const char *label, const uint8_t *buf, size_t len)
    {
        Serial.printf("%s (%u bytes)\n  HEX: ", label, (unsigned)len);
        for (size_t i = 0; i < len; i++)
            Serial.printf("%02X ", buf[i]);
        Serial.print("\n  ASC: ");
        for (size_t i = 0; i < len; i++)
            Serial.print(buf[i] >= 32 && buf[i] < 127 ? (char)buf[i] : '.');
        Serial.println();
    }

    Result command(char c1, char c2, uint8_t crcMode,
                   uint8_t *reply, size_t replyMax, size_t &replyLen)
    {
        replyLen = 0;

        uint8_t req[12] = {STX, 0x20, 0x22, (uint8_t)c1, (uint8_t)c2, '0', '0'};
        uint16_t crc = calcCrc(req, 7, crcMode);
        req[7] = 0x30 + ((crc >> 12) & 0x0F);
        req[8] = 0x30 + ((crc >> 8) & 0x0F);
        req[9] = 0x30 + ((crc >> 4) & 0x0F);
        req[10] = 0x30 + (crc & 0x0F);
        req[11] = ETX;

        if (debugFrames)
            dumpFrame("TX", req, sizeof(req));

        cyp::flush();
        if (!cyp::write(req, sizeof(req)))
            return IO_ERROR;

        // Collect bytes until STX ... ETX.
        bool inFrame = false;
        uint32_t start = millis();
        while (millis() - start < REPLY_TIMEOUT_MS)
        {
            uint8_t tmp[16];
            size_t n = cyp::read(tmp, sizeof(tmp), 100);
            for (size_t i = 0; i < n; i++)
            {
                uint8_t b = tmp[i];
                if (!inFrame)
                {
                    if (b == STX)
                    {
                        inFrame = true;
                        replyLen = 0;
                        reply[replyLen++] = b;
                    }
                    continue;
                }
                if (replyLen < replyMax)
                    reply[replyLen++] = b;
                if (b == ETX)
                {
                    if (debugFrames)
                        dumpFrame("RX", reply, replyLen);

                    if (replyLen > 3 && reply[3] == NAK_BYTE)
                        return NAK;
                    if (replyLen < 12)
                        return BAD_CRC;

                    uint16_t want = calcCrc(reply, replyLen - 5, crcMode);
                    uint16_t got = digits(reply, replyLen - 5, 4);
                    if (want != got)
                    {
                        Serial.printf("CRC mismatch: calc=%04X frame=%04X\n", want, got);
                        return BAD_CRC;
                    }
                    // Bytes 5..6 of a reply carry the payload length (hex digits):
                    // frame = 7 header + payload + 4 CRC + ETX.
                    size_t payload = digits(reply, 5, 2);
                    if (replyLen != payload + 12)
                    {
                        Serial.printf("Length mismatch: frame=%u, header says payload=%u\n",
                                      (unsigned)replyLen, (unsigned)payload);
                        return BAD_CRC;
                    }
                    return OK;
                }
            }
            if (!cyp::isReady())
                return IO_ERROR;
        }

        if (debugFrames && replyLen)
            dumpFrame("RX (incomplete)", reply, replyLen);
        return TIMEOUT;
    }

    Result readInfo(Info &info)
    {
        uint8_t buf[220];
        size_t len;
        Result r = command('G', 'I', 0, buf, sizeof(buf), len);
        if (r != OK)
            return r;
        if (len < 63 + 5)
        {
            Serial.printf("GI reply too short (%u)\n", (unsigned)len);
            return BAD_CRC;
        }

        memcpy(info.ident, &buf[7], 16);
        info.ident[16] = 0;
        memcpy(info.model, &buf[23], 16);
        info.model[15] = 0;
        memcpy(info.version, &buf[39], 12);
        info.version[12] = 0;
        memcpy(info.idBytes, &buf[51], 12);
        info.idBytes[11] = 0;

        info.numBat = info.idBytes[7] - 0x30;
        info.crcMode = info.idBytes[4] - 0x30;
        info.inputMono = info.idBytes[0] == '1' || info.idBytes[0] == '2';
        info.outputMono = info.idBytes[0] == '1' || info.idBytes[0] == '3';
        info.valid = true;
        return OK;
    }

    static void applyBatteryRange(Info &info)
    {
        // NUT riello_usb: 10.4..13.0 V per 12 V block
        int times12 = info.nomBatV / 12;
        if (times12 < 1)
            times12 = 1;
        info.battVoltLow = 10.4f * times12;
        info.battVoltHigh = 13.0f * times12;
    }

    Result readNominal(Info &info)
    {
        uint8_t buf[220];
        size_t len;
        Result r = command('G', 'N', info.crcMode, buf, sizeof(buf), len);
        if (r != OK)
        {
            info.nominalValid = false;
            applyBatteryRange(info);
            return r;
        }
        if (len < 29 + 5)
        {
            Serial.printf("GN reply too short (%u)\n", (unsigned)len);
            return BAD_CRC;
        }

        uint32_t va = digits(buf, 7, 5);
        uint32_t w = digits(buf, 12, 5);
        if (info.idBytes[0] != '1') // as in NUT riello_parse_gn
        {
            va /= 100;
            w /= 100;
        }
        info.nomVA = va;
        info.nomW = w;
        info.nomBatV = digits(buf, 17, 3);
        info.nomBatAh = digits(buf, 20, 3);
        info.nomOutV = digits(buf, 23, 3);
        info.nomOutFreq = digits(buf, 26, 3) / 10.0f;
        info.nominalValid = true;
        applyBatteryRange(info);
        return OK;
    }

    Result readStatus(const Info &info, Status &st)
    {
        uint8_t buf[220];
        size_t len;
        Result r = command('R', 'S', info.crcMode, buf, sizeof(buf), len);
        if (r != OK)
            return r;
        // Single-phase payload ends at index 42, then 4 CRC + ETX.
        if (len < 43 + 5)
        {
            Serial.printf("RS reply too short (%u)\n", (unsigned)len);
            return BAD_CRC;
        }

        memcpy(st.statusCode, &buf[7], 5);
        const uint8_t *sc = st.statusCode;

        st.inputFreq = digits(buf, 12, 3) / 10.0f;
        st.inputVoltage = digits(buf, 15, 3);
        st.outputFreq = testBit(sc, 3) ? digits(buf, 18, 3) / 10.0f : 0;
        st.outputVoltage = digits(buf, 21, 3);
        st.load = digits(buf, 24, 2);
        // All-ones ("???" / "??") means "not available" on this model family.
        uint32_t fb = digits(buf, 26, 3), ub = digits(buf, 29, 3);
        st.bypassFreq = fb == 0xFFF ? -1 : fb / 10.0f;
        st.bypassVoltage = ub == 0xFFF ? -1 : (float)ub;
        st.batteryVoltage = digits(buf, 32, 4) / 10.0f;

        uint32_t cap = digits(buf, 36, 2);
        uint32_t rt = digits(buf, 38, 3);
        uint32_t t = digits(buf, 41, 2);
        st.temperature = t == 0xFF ? -1 : (int)t;

        st.chargeEstimated = cap == 0xFF;
        if (cap != 0xFF)
            st.batteryCharge = cap;
        else
        {
            // NUT "localcalculation": linear between battVoltLow..battVoltHigh
            float v = st.batteryVoltage, lo = info.battVoltLow, hi = info.battVoltHigh;
            st.batteryCharge = v >= hi ? 100 : v <= lo ? 0 : (int)((v - lo) * 100 / (hi - lo));
        }

        st.runtimeEstimated = rt == 0xFFF;
        if (rt != 0xFFF)
            st.runtimeSec = rt * 60;
        else if (info.nominalValid && info.nomW > 0)
        {
            // NUT: Ah * V * 3600 / W * charge, scaled by load (load 0 -> factor 1)
            float full = info.nomBatAh * info.nomBatV * 3600.0f / info.nomW;
            float loadFactor = st.load > 0 ? st.load / 100.0f : 1.0f;
            st.runtimeSec = (int)(full * st.batteryCharge / 100.0f / loadFactor);
        }
        else
            st.runtimeSec = -1;

        // Status bits as in NUT riello_usb.c parse_ups_status()
        st.ob = testBit(sc, 1);
        st.lb = testBit(sc, 0) && testBit(sc, 1);
        st.off = !testBit(sc, 3);
        st.bypass = testBit(sc, 8 + 3);
        st.over = testBit(sc, 32 + 2);
        // On the USC6 (SWM048) byte 1 bit 0 is also set while on battery,
        // so NUT's mapping would give "OB TRIM". AVR only applies on mains.
        st.trim = !st.ob && testBit(sc, 8 + 0);
        st.boost = !st.ob && testBit(sc, 8 + 1);
        st.rb = testBit(sc, 16 + 0);
        // NUT uses byte 2 bit 2; the USC6 sets byte 2 bit 1 while charging
        // (steady '2' after a discharge, flickers at float, '0' on battery).
        // At float charge the bit is on ~90 % of polls with single-poll
        // dropouts, so CHRG is cleared only after the bit has been off for
        // CHRG_OFF_HOLD_MS in a row. On battery it is cleared immediately.
        bool chrgNow = testBit(sc, 16 + 2) || testBit(sc, 16 + 1);
        uint32_t now = millis();
        if (chrgNow)
        {
            st.chrgSeen = true;
            st.chrgLastSeenMs = now;
        }
        st.chrg = !st.ob && st.chrgSeen && now - st.chrgLastSeenMs < CHRG_OFF_HOLD_MS;
        st.ol = !st.ob && !st.off;

        st.timestampMs = millis();
        st.valid = true;
        return OK;
    }

    String Status::nutStatus() const
    {
        String s;
        auto add = [&s](const char *f) {
            if (s.length())
                s += ' ';
            s += f;
        };
        if (off) add("OFF");
        if (ol) add("OL");
        if (ob) add("OB");
        if (lb) add("LB");
        if (bypass) add("BYPASS");
        if (over) add("OVER");
        if (trim) add("TRIM");
        if (boost) add("BOOST");
        if (rb) add("RB");
        if (chrg) add("CHRG");
        return s;
    }

    void printInfo(const Info &i)
    {
        Serial.println("---- UPS info (GI) ----");
        Serial.printf("  Identification : '%s'\n", i.ident);
        Serial.printf("  Model          : '%s'\n", i.model);
        Serial.printf("  Version        : '%s'\n", i.version);
        Serial.printf("  Ident bytes    : '%s'\n", i.idBytes);
        Serial.printf("  CRC mode       : %u\n", i.crcMode);
        Serial.printf("  Input/Output   : %s / %s\n",
                      i.inputMono ? "1-phase" : "3-phase",
                      i.outputMono ? "1-phase" : "3-phase");
        Serial.printf("  Battery count  : %d\n", i.numBat);
        if (i.nominalValid)
        {
            Serial.println("---- Nominal (GN) ----");
            Serial.printf("  Power          : %d VA / %d W\n", i.nomVA, i.nomW);
            Serial.printf("  Battery        : %d V  %d Ah\n", i.nomBatV, i.nomBatAh);
            Serial.printf("  Output         : %d V  %.1f Hz\n", i.nomOutV, i.nomOutFreq);
        }
        Serial.printf("  Charge estimate: %.1f V = 0 %% .. %.1f V = 100 %%\n",
                      i.battVoltLow, i.battVoltHigh);
    }

    void printStatus(const Status &s)
    {
        Serial.println("---- UPS status (RS) ----");
        Serial.printf("  ups.status     : %s  (raw %02X %02X %02X %02X %02X)\n",
                      s.nutStatus().c_str(),
                      s.statusCode[0], s.statusCode[1], s.statusCode[2],
                      s.statusCode[3], s.statusCode[4]);
        Serial.printf("  input          : %.0f V  %.1f Hz\n", s.inputVoltage, s.inputFreq);
        Serial.printf("  output         : %.0f V  %.1f Hz\n", s.outputVoltage, s.outputFreq);
        if (s.bypassVoltage >= 0)
            Serial.printf("  bypass         : %.0f V  %.1f Hz\n", s.bypassVoltage, s.bypassFreq);
        else
            Serial.println("  bypass         : n/a");
        Serial.printf("  load           : %d %%\n", s.load);
        Serial.printf("  battery        : %.1f V  charge %d %%%s  runtime ",
                      s.batteryVoltage, s.batteryCharge, s.chargeEstimated ? " (est.)" : "");
        if (s.runtimeSec >= 0)
            Serial.printf("%d min%s\n", s.runtimeSec / 60, s.runtimeEstimated ? " (est.)" : "");
        else
            Serial.println("n/a");
        if (s.temperature >= 0)
            Serial.printf("  temperature    : %d C\n", s.temperature);
        else
            Serial.println("  temperature    : n/a");
    }
}
