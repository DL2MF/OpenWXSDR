/*
 * RS92: the decoder of OpenWXTTGO (rdzTTGOsonde, Copyright (C) 2019 Hansi
 * Reiser, dl9rdz), whose frame parser and GPS solver come from rs1729/RS and
 * dxlAPRS (Christian Rabler, oe5dxl), GPL-2.0+/GPL-3.0. The logic is theirs;
 * only the input (a captured frame) and the output (SondeTelemetry) are this
 * firmware's.
 */

#include "rs92_decoder.h"

#include <Arduino.h>
#include <math.h>
#include <string.h>

#include "../config/device_config.h"
#include "rs41go_rs.h"
#include "rs92_frame.h"

namespace {

// The six header bytes the sync word consumed, which the parser expects to
// find at the front of the frame.
constexpr uint8_t HEADER[6] = { 0x2A, 0x2A, 0x2A, 0x2A, 0x2A, 0x10 };

// The first byte after the header. A frame that does not start with it was
// not an RS92 frame, or the bit stream slipped.
constexpr uint8_t FIRST_BYTE = 0x65;

void* rsHandle = nullptr;

// RS(255,231) over GF(2^8), as dxlAPRS applies it to an RS92 frame: 210 data
// bytes and 24 parity bytes, both written into the codeword backwards.
int correct(uint8_t* buffer) {
    if (rsHandle == nullptr) {
        rsHandle = rs41go_init_rs_char(8, 0x11d, 0, 1, 24, 0);

        if (rsHandle == nullptr) {
            return -1;
        }
    }

    uint8_t codeword[256] = {};
    int erasures[24] = {};

    for (uint32_t i = 0; i <= 209UL; ++i) {
        codeword[230UL - i] = buffer[i + 6UL];
    }

    for (uint32_t i = 0; i <= 23UL; ++i) {
        codeword[254UL - i] = buffer[i + 216UL];
    }

    const int corrected = rs41go_decode_rs_char(rsHandle, codeword, erasures, 0);

    if (corrected > 0 && corrected <= 12) {
        for (uint32_t i = 0; i <= 209UL; ++i) {
            buffer[i + 6UL] = codeword[230UL - i];
        }

        for (uint32_t i = 0; i <= 23UL; ++i) {
            buffer[i + 216UL] = codeword[254UL - i];
        }
    }

    return corrected;
}

// CRC-16/CCITT (0xFFFF) over frame bytes, as rs92_frame.cpp checks blocks.
uint16_t crc16(const uint8_t* data, size_t length) {
    uint16_t rem = 0xFFFF;
    for (size_t i = 0; i < length; ++i) {
        rem ^= static_cast<uint16_t>(data[i] << 8);
        for (int j = 0; j < 8; ++j) {
            rem = (rem & 0x8000) ? static_cast<uint16_t>((rem << 1) ^ 0x1021) : static_cast<uint16_t>(rem << 1);
        }
    }
    return rem;
}

// Frame layout (rs1729 rs92mod.c), offsets include the 6 header bytes.
constexpr size_t POS_CAL_DATA = 0x17;   // calibration counter 0..31, then 16 bytes
constexpr size_t POS_PTU = 0x2C;        // 8 x 24-bit measurement channels
constexpr size_t LEN_PTU = 24;

// Haeberli (2001) / rs1729: sensor frequency relative to two references.
float nu(float t, float t0, float y0) {
    return 1.0f / (y0 - t / t0);
}
float poly5(float x, const float* a) {
    return ((((a[5] * x + a[4]) * x + a[3]) * x + a[2]) * x + a[1]) * x + a[0];
}

}

bool rs92SerialValid(const char* id) {
    if (id == nullptr || strlen(id) != 8) { return false; }
    if (id[0] < 'A' || id[0] > 'Z') { return false; }
    for (int i = 1; i < 8; ++i) {
        if (id[i] < '0' || id[i] > '9') { return false; }
    }
    return true;
}

bool Rs92Decoder::acceptSerial(const char* id) {
    if (!rs92SerialValid(id)) { return false; }
    if (strncmp(id, confirmedId_, 8) == 0) {
        candidateCount_ = 0;
        return true;
    }
    if (strncmp(id, candidateId_, 8) == 0) {
        ++candidateCount_;
    } else {
        memcpy(candidateId_, id, 8);
        candidateId_[8] = '\0';
        candidateCount_ = 1;
    }
    if (candidateCount_ >= ID_CONFIRM_FRAMES) {
        // A new sonde on this channel (or the first one): its own calibration.
        memcpy(confirmedId_, candidateId_, 9);
        candidateCount_ = 0;
        resetCalibration();
        return true;
    }
    return false;
}

void Rs92Decoder::resetCalibration() {
    memset(calBytes_, 0, sizeof(calBytes_));
    memset(calSeen_, 0, sizeof(calSeen_));
    memset(cal_, 0, sizeof(cal_));
    calCount_ = 0;
    calReady_ = false;
}

// Only called for a frame whose CFG block (which holds the subframe) passed
// its CRC and carried the confirmed serial.
void Rs92Decoder::collectCalibration() {
    if (calReady_) { return; }
    const uint8_t index = frame_[POS_CAL_DATA];
    if (index >= 32 || calSeen_[index]) { return; }
    memcpy(calBytes_ + index * 16, frame_ + POS_CAL_DATA + 1, 16);
    calSeen_[index] = true;
    if (++calCount_ < 32) { return; }
    // RS92-SGP: 66 entries of 5 bytes from 0x40, index + little-endian float.
    for (int j = 0; j < 66; ++j) {
        const uint8_t* e = calBytes_ + 0x40 + 5 * j;
        float value;
        memcpy(&value, e + 1, sizeof(value));
        cal_[e[0]] = value;
    }
    calReady_ = true;
}

void Rs92Decoder::measurePtu(SondeTelemetry& telemetry) const {
    if (!calReady_) { return; }
    const uint8_t* m = frame_ + POS_PTU;
    const uint16_t crcFrame = static_cast<uint16_t>(m[LEN_PTU] | (m[LEN_PTU + 1] << 8));
    if (crc16(m, LEN_PTU) != crcFrame) { return; }
    auto ch = [&](int i) {
        return static_cast<float>(m[3 * i] | (m[3 * i + 1] << 8) | (m[3 * i + 2] << 16));
    };
    const float temp = ch(0), hum1 = ch(1), hum2 = ch(2), ref1 = ch(3);
    const float pres = ch(5), ref3 = ch(6), ref4 = ch(7);
    if (ref1 == ref4 || ref1 == ref3) { return; }

    const float t = poly5(nu(ref1 - temp, ref1 - ref4, cal_[37]), cal_ + 30);
    if (isfinite(t) && t > -120.0f && t < 80.0f) { telemetry.temperatureC = t; }

    const float u1 = poly5(nu(ref1 - hum1, ref1 - ref3, cal_[47]), cal_ + 40);
    const float u2 = poly5(nu(ref1 - hum2, ref1 - ref3, cal_[57]), cal_ + 50);
    float rh = u1 > u2 ? u1 : u2;
    if (isfinite(rh)) {
        if (rh < 0.0f) { rh = 0.0f; }
        if (rh > 100.0f) { rh = 100.0f; }
        telemetry.humidityPercent = rh;
    }

    const float p = poly5(nu(ref1 - pres, ref1 - ref4, cal_[17]), cal_ + 10);
    if (isfinite(p) && p > 0.0f && p < 1100.0f) { telemetry.pressureHpa = p; }
}

// Twenty bits on air per frame byte: Manchester, so only every second bit
// carries data, and those ten bits are a start bit, the byte least
// significant bit first, and a stop bit.
size_t Rs92Decoder::unpack(const uint8_t* payload, size_t length) {
    memcpy(frame_, HEADER, sizeof(HEADER));
    memset(frame_ + sizeof(HEADER), 0, sizeof(frame_) - sizeof(HEADER));

    uint16_t assembled = 0;
    uint8_t phase = 0;
    size_t out = sizeof(HEADER);

    for (size_t index = 0; index < length && out < FRAME_LENGTH; ++index) {
        uint8_t byte = payload[index];

        for (uint8_t bit = 0; bit < 8; ++bit) {
            const uint8_t value = (byte & 0x80) != 0 ? 1 : 0;
            byte = static_cast<uint8_t>(byte << 1);

            if ((phase & 1) == 1) {
                assembled = static_cast<uint16_t>((assembled >> 1) + (value << 9));
            }

            phase = static_cast<uint8_t>((phase + 1) % 20);

            if (phase == 0) {
                frame_[out++] = static_cast<uint8_t>((assembled >> 1) & 0xFF);

                if (out >= FRAME_LENGTH) {
                    break;
                }
            }
        }
    }

    return out;
}

DecodeResult Rs92Decoder::decode(
    const uint8_t* capturedPayload,
    size_t capturedLength,
    int8_t rssiDbm
) {
    DecodeResult result;
    result.telemetry.type = SondeType::RS92;
    result.telemetry.rssiDbm = rssiDbm;

    if (capturedPayload == nullptr || capturedLength < 200) {
        result.status = DecodeStatus::WrongLength;
        return result;
    }

    const size_t recovered = unpack(capturedPayload, capturedLength);

    if (recovered < FRAME_LENGTH) {
        result.status = DecodeStatus::WrongLength;
        return result;
    }

    if (frame_[6] != FIRST_BYTE) {
        result.status = DecodeStatus::BadFrameType;
        return result;
    }

    const int corrected = correct(frame_);
    result.telemetry.fecValid = corrected >= 0;
    result.telemetry.correctedErrors =
        static_cast<uint8_t>(corrected > 0 ? corrected : 0);

    // The parser works on its own copy and leaves its result in gpx.
    const int error = rs92ParseFrame(frame_, static_cast<int>(FRAME_LENGTH));

    // The serial: from a CRC-good CFG block, confirmed over consecutive
    // frames. A frame with a damaged CFG block (Reed-Solomon failed) keeps
    // the confirmed serial; before one is confirmed nothing is reported.
    const bool cfgGood = gpx.cfg_crc_ok && gpx.id[0] != '\0' && acceptSerial(gpx.id);
    if (confirmedId_[0] == '\0' || (gpx.cfg_crc_ok && !cfgGood)) {
        result.status = DecodeStatus::SerialNotResolved;
        return result;
    }

    snprintf(result.telemetry.serial, sizeof(result.telemetry.serial), "%s", confirmedId_);
    if (cfgGood) {
        lastFrameNumber_ = gpx.frnr;
        collectCalibration();
    } else if (lastFrameNumber_ >= 0) {
        lastFrameNumber_ = (lastFrameNumber_ + 1) & 0xFFFF;   // frame number is in the bad block
    }
    result.telemetry.frameNumber = static_cast<uint32_t>(lastFrameNumber_ < 0 ? 0 : lastFrameNumber_);
    measurePtu(result.telemetry);
    result.telemetry.headerValid = true;
    result.telemetry.statusValid = true;
    result.telemetry.statusCrcValid = true;

    if (error == 0 && gpx.week > 0) {
        // GPS time as the sonde sends it, GPS epoch to Unix (2.0.18.007: no
        // 18 leap seconds taken off, milliseconds kept - SondeHub rule).
        // gpx.gpssec is already whole seconds of the week (rs92_frame.cpp
        // divides the on-air milliseconds); dividing by 1000 again (<= 2.0.17.002)
        // pinned every RS92 frame to Sunday 00:00-00:10 (12:0x AM).
        result.telemetry.utcSeconds =
            static_cast<uint32_t>(gpx.gpssec) +
            static_cast<uint32_t>(gpx.week) * 604800UL + 315964800UL;
        result.telemetry.utcMillis = static_cast<uint16_t>(gpx.gpsms >= 0 && gpx.gpsms < 1000 ? gpx.gpsms : 0);
        result.telemetry.timeRef = SondeTelemetry::TIME_REF_GPS;
        result.telemetry.gpsWeek = static_cast<uint16_t>(gpx.week);
        result.telemetry.gpsTowMs = static_cast<uint32_t>(gpx.gpssec) * 1000UL + result.telemetry.utcMillis;
    }

    result.telemetry.satellites = static_cast<uint8_t>(gpx.k < 0 ? 0 : gpx.k);
    result.telemetry.positionDop = static_cast<float>(gpx.dop);

    const bool fix =
        error == 0 &&
        gpx.k >= 3 &&
        isfinite(gpx.lat) && isfinite(gpx.lon) &&
        (gpx.lat != 0.0 || gpx.lon != 0.0) &&
        gpx.lat >= -90.0 && gpx.lat <= 90.0 &&
        gpx.lon >= -180.0 && gpx.lon <= 180.0;

    if (!fix) {
        // Without ephemeris there is never a position, and saying so once is
        // more use than a decode error every second.
        result.status = rs92HaveEphemeris()
            ? DecodeStatus::PositionMissingOrInvalid
            : DecodeStatus::ValidNoGpsFix;
        return result;
    }

    result.telemetry.gpsInfoValid = true;
    result.telemetry.gpsPositionCrcValid = true;
    result.telemetry.positionValid = true;
    result.telemetry.valid = true;

    result.telemetry.latitude = gpx.lat;
    result.telemetry.longitude = gpx.lon;
    result.telemetry.altitudeMetres = gpx.alt;
    result.telemetry.horizontalSpeedMps = gpx.vH;
    result.telemetry.verticalSpeedMps = gpx.vU;
    result.telemetry.headingDegrees = gpx.vD;

    result.status = DecodeStatus::Valid;
    return result;
}
