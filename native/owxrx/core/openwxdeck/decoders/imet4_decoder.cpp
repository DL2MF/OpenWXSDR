#include "imet4_decoder.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

namespace {

uint16_t crc16(const uint8_t* bytes, size_t length) {
    uint32_t rem = 0x1D0F;
    for (size_t i = 0; i < length; ++i) {
        rem ^= static_cast<uint32_t>(bytes[i]) << 8;
        for (int j = 0; j < 8; ++j) {
            rem = (rem & 0x8000) ? ((rem << 1) ^ 0x1021) : (rem << 1);
            rem &= 0xFFFF;
        }
    }
    return static_cast<uint16_t>(rem);
}

float f32le(const uint8_t* p) {
    uint32_t u = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                 (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

uint16_t u16le(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

size_t packetLength(const uint8_t* p, size_t available) {
    if (available < 2 || p[0] != 0x01) { return 0; }
    switch (p[1]) {
        case 0x01: return 14;
        case 0x02: return 18;
        case 0x04: return 20;
        case 0x05: return 30;
        case 0x03: return (available < 3 || p[2] == 0 || p[2] > 64) ? 0 : static_cast<size_t>(p[2]) + 5;
        default: return 0;
    }
}

}  // namespace

int64_t Imet4Decoder::utcFor(int hour, int minute, int second, int64_t now) {
    const int64_t day = now - (now % 86400);
    const int nowHour = static_cast<int>((now % 86400) / 3600);
    int64_t t = day + hour * 3600 + minute * 60 + second;
    if (hour == 23 && nowHour == 0) { t -= 86400; }        // our clock a little ahead
    else if (hour == 0 && nowHour == 23) { t += 86400; }   // our clock a little behind
    return t;
}

void Imet4Decoder::reset() {
    imet1_ = false;
    previousUtc_ = 0;
    previousFrame_ = 0;
    latchedPowerOn_ = 0;
}

DecodeResult Imet4Decoder::decode(const uint8_t* bytes, size_t length, int8_t rssiDbm) {
    DecodeResult result;
    SondeTelemetry& t = result.telemetry;
    t.type = SondeType::IMET4;
    t.rssiDbm = rssiDbm;

    bool havePtu = false, haveGps = false;
    uint32_t frame = 0;
    int hour = 0, minute = 0, second = 0;

    size_t offset = 0;
    while (offset + 2 <= length) {
        const uint8_t* p = bytes + offset;
        const size_t n = packetLength(p, length - offset);
        if (n == 0 || offset + n > length) { break; }
        const uint16_t want = static_cast<uint16_t>((p[n - 2] << 8) | p[n - 1]);
        if (crc16(p, n - 2) != want) { break; }

        switch (p[1]) {
            case 0x01:
            case 0x04: {
                frame = u16le(p + 2);
                const uint32_t pr = static_cast<uint32_t>(p[4]) | (static_cast<uint32_t>(p[5]) << 8) |
                                    (static_cast<uint32_t>(p[6]) << 16);
                t.pressureHpa = pr / 100.0f;
                t.temperatureC = static_cast<int16_t>(u16le(p + 7)) / 100.0f;
                t.humidityPercent = u16le(p + 9) / 100.0f;
                t.batteryVoltage = p[11] / 10.0f;
                havePtu = true;
                break;
            }
            case 0x02:
            case 0x05: {
                const bool extended = p[1] == 0x05;
                const float lat = f32le(p + 2);
                const float lon = f32le(p + 6);
                t.latitude = lat;
                t.longitude = lon;
                t.altitudeMetres = static_cast<double>(u16le(p + 10)) - 5000.0;
                t.satellites = p[12];
                const uint8_t* tm = p + (extended ? 25 : 13);
                hour = tm[0];
                minute = tm[1];
                second = tm[2];
                if (extended) {
                    const float ve = f32le(p + 13), vn = f32le(p + 17), vu = f32le(p + 21);
                    if (isfinite(ve) && isfinite(vn) && isfinite(vu)) {
                        t.horizontalSpeedMps = sqrt(static_cast<double>(ve) * ve + static_cast<double>(vn) * vn);
                        double heading = atan2(ve, vn) * 180.0 / PI;
                        if (heading < 0.0) { heading += 360.0; }
                        t.headingDegrees = heading;
                        t.verticalSpeedMps = vu;
                    }
                }
                haveGps = true;
                break;
            }
            default:
                break;   // XDATA
        }
        offset += n;
    }

    if (!havePtu && !haveGps) {
        result.status = offset == 0 ? DecodeStatus::BadFrameType : DecodeStatus::WrongLength;
        return result;
    }
    t.valid = true;
    t.frameNumber = frame;
    snprintf(t.typeLabel, sizeof(t.typeLabel), "%s", imet1_ ? "iMet-1" : "iMet-4");

    // The id needs the frame counter and a real GPS time together, as
    // auto_rx (frames from one burst, at least 4 satellites).
    if (!havePtu || !haveGps || t.satellites < 4 || hour > 23 || minute > 59 || second > 60) {
        result.status = DecodeStatus::SerialNotResolved;
        return result;
    }

    const int64_t now = now_ > 0 ? now_ : static_cast<int64_t>(time(nullptr));
    const int64_t utc = utcFor(hour, minute, second, now);
    t.utcSeconds = static_cast<uint32_t>(utc);

    // iMet-1 counts two frames a second, the iMet-4 one.
    if (previousUtc_ > 0 && utc > previousUtc_ && utc - previousUtc_ < 120 && frame > previousFrame_) {
        const int64_t dt = utc - previousUtc_;
        const int64_t df = static_cast<int64_t>(frame) - previousFrame_;
        if (df == 2 * dt) { imet1_ = true; }
        else if (df == dt) { imet1_ = false; }
    }
    previousUtc_ = utc;
    previousFrame_ = frame;
    snprintf(t.typeLabel, sizeof(t.typeLabel), "%s", imet1_ ? "iMet-1" : "iMet-4");

    int64_t powerOn = utc - (imet1_ ? frame / 2 : frame);
    // A second of jitter between GPS time and frame counter keeps the id.
    if (latchedPowerOn_ > 0 && llabs(powerOn - latchedPowerOn_) <= 1) {
        powerOn = latchedPowerOn_;
    } else {
        latchedPowerOn_ = powerOn;
    }
    t.powerOnUtc = static_cast<uint32_t>(powerOn);
    snprintf(t.serial, sizeof(t.serial), "IM%08X", static_cast<uint32_t>(powerOn));
    t.headerValid = t.statusValid = t.statusCrcValid = true;

    const bool position = isfinite(t.latitude) && isfinite(t.longitude) && fabs(t.latitude) <= 90.0 &&
                          fabs(t.longitude) <= 180.0 && !(t.latitude == 0.0 && t.longitude == 0.0) &&
                          t.altitudeMetres > -1000.0;
    t.positionValid = t.gpsInfoValid = t.gpsPositionCrcValid = position;
    result.status = position ? DecodeStatus::Valid : DecodeStatus::ValidNoGpsFix;
    return result;
}
