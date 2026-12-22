#include "m10m20_decoder.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

// Ported from OpenWXTTGO src/M10M20.cpp (rdzTTGOsonde, GPL-2.0+).

namespace {

constexpr size_t M10_FRAME_LENGTH = 101;
constexpr size_t M10_CRC_POS = 99;
constexpr size_t M20_FRAME_LENGTH = 88;
constexpr size_t M20_CRC_POS_B = 22;

constexpr double DEG_PER_UNIT = 1.0 / 0xB60B60;  // M10 lat/lon: 2^32 / 360
constexpr double M10_VEL = 0.005;
constexpr double M20_VEL = 0.01;
constexpr double RAD = M_PI / 180.0;

constexpr uint32_t GPS_EPOCH_UNIX = 315964800UL;

// Bytes that change from frame to frame and so can never be repaired from
// earlier frames (OE5DXL's VARSET).
const uint32_t M10_VARIABLE[8] = {
    0x03BBBBF0UL, 0x80600000UL, 0x06A001A0UL, 0x0000001CUL,
    0x00000000UL, 0x00000000UL, 0x00000000UL, 0x00000000UL
};
const uint32_t M20_VARIABLE[8] = {
    0xF3E27F54UL, 0x0000000FUL, 0x00000030UL, 0x00000000UL,
    0x00444C39UL, 0x53445A00UL, 0x00000000UL, 0x00000000UL
};

bool isVariable(const uint32_t set[8], size_t index) {
    return (set[index / 32] & (1UL << (index % 32))) != 0;
}

uint16_t crcStep(int c, uint8_t b) {
    const int c1 = c & 0xFF;

    b = static_cast<uint8_t>((b >> 1) | ((b & 1) << 7));
    b ^= (b >> 2) & 0xFF;

    const int t6 = (c & 1) ^ ((c >> 2) & 1) ^ ((c >> 4) & 1);
    const int t7 = ((c >> 1) & 1) ^ ((c >> 3) & 1) ^ ((c >> 5) & 1);
    const int t = (c & 0x3F) | (t6 << 6) | (t7 << 7);

    int s = (c >> 7) & 0xFF;
    s ^= (s >> 2) & 0xFF;

    const int c0 = b ^ t ^ s;
    return static_cast<uint16_t>(((c1 << 8) | c0) & 0xFFFF);
}

uint16_t crc(size_t length, const uint8_t* data) {
    uint16_t cs = 0;

    for (size_t i = 0; i < length; ++i) {
        cs = crcStep(cs, data[i]);
    }

    return cs;
}

bool crcOk(size_t crcPos, const uint8_t* data) {
    return crc(crcPos, data) ==
           static_cast<uint16_t>((data[crcPos] << 8) | data[crcPos + 1]);
}

int32_t be32(const uint8_t* d) {
    return static_cast<int32_t>(
        (static_cast<uint32_t>(d[0]) << 24) | (static_cast<uint32_t>(d[1]) << 16) |
        (static_cast<uint32_t>(d[2]) << 8) | d[3]);
}

int32_t be24(const uint8_t* d) {
    return static_cast<int32_t>(
        (static_cast<uint32_t>(d[0]) << 16) | (static_cast<uint32_t>(d[1]) << 8) | d[2]);
}

int16_t be16(const uint8_t* d) {
    return static_cast<int16_t>((static_cast<uint16_t>(d[0]) << 8) | d[1]);
}

uint16_t le16(const uint8_t* d) {
    return static_cast<uint16_t>((static_cast<uint16_t>(d[1]) << 8) | d[0]);
}

char decimal(uint32_t value) { return static_cast<char>('0' + value % 10); }

double headingFrom(double east, double north) {
    double heading = atan2(east, north) / RAD;
    return heading < 0 ? heading + 360.0 : heading;
}

// Every data bit travels as two line bits; the data bit is their XOR, which
// makes the result the same for either polarity.
void lineToData(const uint8_t* line, uint8_t* data, size_t dataLength) {
    for (size_t i = 0; i < dataLength; ++i) {
        uint8_t value = 0;

        for (uint8_t bit = 0; bit < 8; ++bit) {
            const size_t first = i * 16 + bit * 2;
            const uint8_t a = (line[first / 8] >> (7 - first % 8)) & 1;
            const uint8_t b = (line[(first + 1) / 8] >> (7 - (first + 1) % 8)) & 1;
            value = static_cast<uint8_t>((value << 1) | (a ^ b));
        }

        data[i] = value;
    }
}

bool positionPlausible(double lat, double lon) {
    return isfinite(lat) && isfinite(lon) &&
           fabs(lat) <= 90.0 && fabs(lon) <= 180.0 &&
           !(lat == 0.0 && lon == 0.0);
}

// GPS week/time of week that a sonde with GPS time can send (weeks 1800-4000
// = 2014-2056). Frames without them (no GPS time yet) skip the time check.
bool gpsTimeKnown(uint32_t week, uint32_t towSeconds) {
    return week >= 1800 && week <= 4000 && towSeconds < 604800UL;
}

bool m10AltitudePlausible(double metres) {
    return isfinite(metres) && metres > -1000.0 && metres < 60000.0;
}

// A serial byte (M10 93..97, M20 18..20) taken from earlier frames by the
// repair: the frame then is no evidence for the serial it carries.
bool inRange(size_t i, size_t first, size_t last) { return i >= first && i <= last; }

}  // namespace

bool m10SerialValid(const char* serial) {
    // AAB-C-DDDDD: year digit, month 01-12, one digit, five digits.
    if (serial == nullptr || strlen(serial) != 11) { return false; }
    for (size_t i = 0; i < 11; ++i) {
        const char c = serial[i];
        if (i == 3 || i == 5) {
            if (c != '-') { return false; }
        } else if (c < '0' || c > '9') {
            return false;
        }
    }
    const int month = (serial[1] - '0') * 10 + (serial[2] - '0');
    return month >= 1 && month <= 12;
}

void M10M20Decoder::reset() {
    memset(fixBytes_, 0, sizeof(fixBytes_));
    memset(fixCount_, 0, sizeof(fixCount_));
    memset(confirmedId_, 0, sizeof(confirmedId_));
    memset(candidateId_, 0, sizeof(candidateId_));
    candidateCount_ = 0;
    candidateSeconds_ = 0;
    candidateTimeKnown_ = false;
}

bool M10M20Decoder::acceptSerial(const char* serial, bool serialRepaired, bool timeKnown, uint32_t gpsSeconds) {
    if (!m10SerialValid(serial)) { return false; }
    if (strcmp(serial, confirmedId_) == 0) {
        candidateCount_ = 0;
        return true;
    }
    if (serialRepaired) { return false; }
    // Consecutive frames of one sonde are 1 s apart (a few lost frames allowed).
    const bool sameSonde = strcmp(serial, candidateId_) == 0 &&
                           (!timeKnown || !candidateTimeKnown_ ||
                            (gpsSeconds > candidateSeconds_ && gpsSeconds - candidateSeconds_ <= 30));
    if (sameSonde) {
        ++candidateCount_;
    } else {
        snprintf(candidateId_, sizeof(candidateId_), "%s", serial);
        candidateCount_ = 1;
    }
    candidateSeconds_ = gpsSeconds;
    candidateTimeKnown_ = timeKnown;
    if (candidateCount_ >= ID_CONFIRM_FRAMES) {
        // The first sonde on this channel, or a new one on its frequency.
        memcpy(confirmedId_, candidateId_, sizeof(confirmedId_));
        candidateCount_ = 0;
        return true;
    }
    return false;
}

DecodeResult M10M20Decoder::decode(
    const uint8_t* capturedPayload,
    size_t capturedLength,
    int8_t rssiDbm
) {
    DecodeResult result;
    result.telemetry.type = SondeType::M10;
    result.telemetry.rssiDbm = rssiDbm;

    if (capturedPayload == nullptr || capturedLength < M10_FRAME_LENGTH * 2) {
        result.status = DecodeStatus::WrongLength;
        return result;
    }

    uint8_t data[FRAME_LENGTH] = {};
    lineToData(capturedPayload, data, FRAME_LENGTH);

    if (data[0] == 0x45 && data[1] == 0x20) {
        result.telemetry.type = SondeType::M20;
        decodeM20(data, result);
    } else {
        decodeM10(data, result);
    }

    return result;
}

bool M10M20Decoder::decodeM10(uint8_t* data, DecodeResult& result) {
    uint8_t repairStep = 16;
    uint8_t repaired = 0;  // bytes actually changed by the repair
    bool serialRepaired = false;
    bool ok = false;

    while (true) {
        ok = crcOk(M10_CRC_POS, data);

        if (ok || repairStep == 0) {
            break;
        }

        for (size_t i = 0; i < M10_CRC_POS; ++i) {
            if (!isVariable(M10_VARIABLE, i) && fixCount_[i] >= repairStep) {
                if (data[i] != fixBytes_[i]) {
                    ++repaired;
                    serialRepaired = serialRepaired || inRange(i, 93, 97);
                }
                data[i] = fixBytes_[i];
            }
        }

        repairStep >>= 1;
    }

    if (!ok) {
        result.status = DecodeStatus::FecFailed;
        return false;
    }

    const bool standard = data[1] == 0x9F && data[2] == 0x20;

    // 2.0.17.001: a standard frame whose serial fields cannot exist (year
    // digit A-F, month 0 or 13-15, digit > 9) passed the 16-bit CRC by
    // chance (noise, or a repair that went wrong): dropped, and not learnt
    // by the repair either.
    if (standard && (((data[95] >> 4) & 0x0F) > 9 || (data[95] & 0x0F) < 1 ||
                     (data[95] & 0x0F) > 12 || data[93] > 9)) {
        result.status = DecodeStatus::FecFailed;
        return false;
    }

    for (size_t i = 0; i < M10_CRC_POS; ++i) {
        if (fixBytes_[i] == data[i] && fixCount_[i] < 255) {
            ++fixCount_[i];
        } else {
            fixCount_[i] = 0;
            fixBytes_[i] = data[i];
        }
    }

    // 64 9F 20 is the standard M10 frame; anything else (the alternating
    // M10 frames) carries no position.
    if (!standard) {
        result.status = DecodeStatus::BadFrameType;
        return false;
    }

    SondeTelemetry& t = result.telemetry;
    t.type = SondeType::M10;
    t.correctedErrors = repaired;
    t.headerValid = true;
    t.fecValid = true;

    // Serial as printed on the sonde: AAB-C-DDDDD.
    uint32_t id = data[96] | (static_cast<uint32_t>(data[97]) << 8);
    char serial[12];
    const char hexDigits[] = "0123456789ABCDEF";
    serial[0] = hexDigits[(data[95] >> 4) & 0x0F];
    serial[1] = decimal((data[95] & 0x0F) / 10);
    serial[2] = decimal(data[95] & 0x0F);
    serial[3] = '-';
    serial[4] = decimal(data[93]);
    serial[5] = '-';
    serial[6] = decimal(id >> 13);
    id &= 0x1FFF;
    serial[7] = decimal(id / 1000);
    serial[8] = decimal((id / 100) % 10);
    serial[9] = decimal((id / 10) % 10);
    serial[10] = decimal(id % 10);
    serial[11] = '\0';
    memcpy(t.serial, serial, sizeof(serial));

    t.latitude = be32(data + 14) * DEG_PER_UNIT;
    t.longitude = be32(data + 18) * DEG_PER_UNIT;
    t.altitudeMetres = be32(data + 22) * 0.001;

    const double east = be16(data + 4) * M10_VEL;
    const double north = be16(data + 6) * M10_VEL;
    t.verticalSpeedMps = be16(data + 8) * M10_VEL;
    t.horizontalSpeedMps = sqrt(east * east + north * north);
    t.headingDegrees = headingFrom(east, north);
    t.satellites = data[30];

    // Temperature: NTC on one of three ranges.
    {
        const float p0 = 1.07303516e-03f, p1 = 2.41296733e-04f;
        const float p2 = 2.26744154e-06f, p3 = 6.52855181e-08f;
        const float rs[3] = {12.1e3f, 36.5e3f, 475.0e3f};
        const float rp[3] = {1e20f, 330.0e3f, 2000.0e3f};
        const uint8_t range = data[62];
        float rt = le16(data + 63) & 0xFFF;

        if (rt != 0 && range < 3) {
            rt = (4095 - rt) / rt - (rs[range] / rp[range]);

            if (rt > 0) {
                rt = rs[range] / rt;

                if (rt > 0) {
                    rt = logf(rt);
                    rt = 1 / (p0 + p1 * rt + p2 * rt * rt + p3 * rt * rt * rt) - 273.15f;

                    if (rt > -99 && rt < 50) {
                        t.temperatureC = rt;
                    }
                }
            }
        }
    }

    t.batteryVoltage = 2.709f * le16(data + 0x45) * 2.5f / 1023.0f;

    // GPS time of week in ms, then the week. The M10 also sends the GPS-UTC
    // leap seconds (byte 0x1F, Trimble 8F-20), so as rs1729 m10mod (and V1)
    // its time is UTC = GPS - that offset (2.0.18.007: SondeHub allows the
    // conversion only with the sonde's own leap seconds); the frame number is in GPS seconds, as auto_rx and OpenWXTTGO count it.
    const uint32_t towMs = static_cast<uint32_t>(be32(data + 10));
    const uint16_t week = static_cast<uint16_t>(be16(data + 32));
    const uint32_t gpsSeconds = towMs / 1000 + static_cast<uint32_t>(week) * 604800UL;
    t.gpsWeek = week;
    t.gpsTowMs = towMs;
    const uint8_t leap = data[0x1F];
    t.utcMillis = static_cast<uint16_t>(towMs % 1000);
    if (leap < 64) {
        t.utcSeconds = gpsSeconds + GPS_EPOCH_UNIX - leap;
        t.timeRef = SondeTelemetry::TIME_REF_UTC;
    } else {
        t.utcSeconds = gpsSeconds + GPS_EPOCH_UNIX;
        t.timeRef = SondeTelemetry::TIME_REF_GPS;
    }
    t.frameNumber = gpsSeconds;

    t.valid = true;
    t.statusValid = true;
    t.statusCrcValid = true;
    t.gpsInfoValid = true;
    t.positionValid = positionPlausible(t.latitude, t.longitude) && m10AltitudePlausible(t.altitudeMetres);

    if (!acceptSerial(t.serial, serialRepaired, gpsTimeKnown(week, towMs / 1000), gpsSeconds)) {
        t.serial[0] = '\0';
        result.status = DecodeStatus::SerialNotResolved;
        return false;
    }

    result.status = t.positionValid ? DecodeStatus::Valid : DecodeStatus::ValidNoGpsFix;
    return true;
}

bool M10M20Decoder::decodeM20(uint8_t* data, DecodeResult& result) {
    // The first block (bytes 2..21) has its own CRC; a good first block is
    // what lets repaired bytes be learnt from a frame that fails overall.
    uint8_t first[M20_CRC_POS_B];
    first[0] = 0x16;
    for (size_t i = 1; i < M20_CRC_POS_B; ++i) {
        first[i] = data[i + 1];
    }

    const bool firstOk =
        crc(M20_CRC_POS_B - 1, first) ==
        static_cast<uint16_t>((data[M20_CRC_POS_B] << 8) | data[M20_CRC_POS_B + 1]);

    size_t frameLength = static_cast<size_t>(data[0]) + 1;  // 0x45 + 1 = 70
    if (frameLength > M20_FRAME_LENGTH) {
        frameLength = M20_FRAME_LENGTH;
    }

    uint8_t repairStep = 16;
    uint8_t repaired = 0;  // bytes actually changed by the repair
    bool serialRepaired = false;
    bool ok = false;

    while (true) {
        ok = crcOk(frameLength - 2, data);

        if (ok || repairStep == 0) {
            break;
        }

        for (size_t i = firstOk ? M20_CRC_POS_B + 2 : 0; i < frameLength - 2; ++i) {
            if (!isVariable(M20_VARIABLE, i) && fixCount_[i] >= repairStep) {
                if (data[i] != fixBytes_[i]) {
                    ++repaired;
                    serialRepaired = serialRepaired || inRange(i, 18, 20);
                }
                data[i] = fixBytes_[i];
            }
        }

        repairStep >>= 1;
    }

    if (firstOk) {
        const size_t learnt = ok ? frameLength - 2 : 21;

        for (size_t i = 0; i < learnt; ++i) {
            if (fixBytes_[i] == data[i]) {
                if (fixCount_[i] < 255) { ++fixCount_[i]; }
            } else {
                fixCount_[i] = 0;
                fixBytes_[i] = data[i];
            }
        }
    }

    if (!ok) {
        result.status = DecodeStatus::FecFailed;
        return false;
    }

    SondeTelemetry& t = result.telemetry;
    t.type = SondeType::M20;
    t.correctedErrors = repaired;
    t.headerValid = true;
    t.fecValid = true;

    // Serial as printed on the sonde: AAB-C-DDDDD.
    const uint32_t number = le16(data + 19) / 4;
    const uint8_t month = data[18] & 0x7F;
    char serial[12];
    serial[0] = static_cast<char>('0' + month / 12);
    serial[1] = static_cast<char>('0' + (month % 12 + 1) / 10);
    serial[2] = static_cast<char>('0' + (month % 12 + 1) % 10);
    serial[3] = '-';
    serial[4] = static_cast<char>('0' + ((data[19] & 0x03) << 1) + (data[18] >> 7) + 1);
    serial[5] = '-';
    serial[6] = decimal(number / 10000);
    serial[7] = decimal(number / 1000);
    serial[8] = decimal(number / 100);
    serial[9] = decimal(number / 10);
    serial[10] = decimal(number);
    serial[11] = '\0';
    memcpy(t.serial, serial, sizeof(serial));

    t.latitude = be32(data + 28) * 1e-6;
    t.longitude = be32(data + 32) * 1e-6;
    t.altitudeMetres = be24(data + 8) * M20_VEL;

    const double east = be16(data + 11) * M20_VEL;
    const double north = be16(data + 13) * M20_VEL;
    t.verticalSpeedMps = be16(data + 24) * M20_VEL;
    t.horizontalSpeedMps = sqrt(east * east + north * north);
    t.headingDegrees = headingFrom(east, north);

    // The M20 does not report a satellite count.
    t.satellites = 0;

    const uint32_t tow = static_cast<uint32_t>(be24(data + 15));
    const uint16_t week = static_cast<uint16_t>(be16(data + 26));
    const uint32_t gpsSeconds = tow + static_cast<uint32_t>(week) * 604800UL;
    t.gpsWeek = week;
    t.gpsTowMs = tow * 1000UL;
    t.utcSeconds = gpsSeconds + GPS_EPOCH_UNIX;     // GPS time as sent (2.0.18.007)
    t.timeRef = SondeTelemetry::TIME_REF_GPS;
    t.frameNumber = gpsSeconds;

    t.batteryVoltage = data[0x26] * (3.3f / 255.0f);

    t.valid = true;
    t.statusValid = true;
    t.statusCrcValid = true;
    t.gpsInfoValid = true;
    t.positionValid = positionPlausible(t.latitude, t.longitude) && m10AltitudePlausible(t.altitudeMetres);

    if (!acceptSerial(t.serial, serialRepaired, gpsTimeKnown(week, tow), gpsSeconds)) {
        t.serial[0] = '\0';
        result.status = DecodeStatus::SerialNotResolved;
        return false;
    }

    result.status = t.positionValid ? DecodeStatus::Valid : DecodeStatus::ValidNoGpsFix;
    return true;
}
