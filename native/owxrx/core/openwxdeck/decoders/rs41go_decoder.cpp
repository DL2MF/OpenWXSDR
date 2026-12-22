/*
 * RS41-GO: the RS41 decoder of OpenWXTTGO.
 *
 * Ported from OpenWXTTGO's RS41.cpp (rdzTTGOsonde, Copyright (C) 2019 Hansi
 * Reiser, dl9rdz; Reed-Solomon and geodesy from dxlAPRS, Christian Rabler
 * oe5dxl; PTU calibration from ra-firmware), GPL-2.0+. The logic is theirs;
 * only the input (a captured frame) and the output (SondeTelemetry) are
 * this firmware's.
 */

#include "rs41go_decoder.h"

#include <math.h>
#include <string.h>

#include "rs41go_rs.h"

namespace {

constexpr uint8_t WHITENING_MASK[64] = {
    150, 131, 62, 81, 177, 73, 8, 152, 50, 5, 89, 14, 249, 68, 198, 38,
    33, 96, 194, 234, 121, 93, 109, 161, 84, 105, 71, 12, 220, 232, 92, 241,
    247, 118, 130, 127, 7, 153, 162, 44, 147, 124, 48, 99, 245, 16, 46, 97,
    208, 188, 180, 182, 6, 170, 244, 35, 120, 110, 59, 174, 191, 123, 76, 193
};

// The sync word as it is on air, before the radio took it away.
constexpr uint8_t DEWHITENED_HEADER[8] = {
    0x86, 0x35, 0xF4, 0x40, 0x93, 0xDF, 0x1A, 0x60
};

constexpr size_t CAPTURED_LENGTH = 312;

// Calibration rows needed for each measurement (OpenWXTTGO's masks).
constexpr uint64_t CALIB_TEMPERATURE = 0xF8ULL;
constexpr uint64_t CALIB_HUMIDITY = 0x7FE2001FFFF8ULL;
constexpr uint64_t CALIB_PRESSURE = (0x3FULL << 0x25) | (1ULL << 0x21);
constexpr uint64_t CALIB_VARIANT = 3ULL << 0x21;

// Offsets in the 51 x 16 byte calibration block (ra-firmware's layout).
constexpr size_t CAL_REF_RES_LOW = 0x03D;
constexpr size_t CAL_REF_RES_HIGH = 0x041;
constexpr size_t CAL_REF_CAP_LOW = 0x045;
constexpr size_t CAL_REF_CAP_HIGH = 0x049;
constexpr size_t CAL_TAYLOR_T = 0x04D;
constexpr size_t CAL_CAL_T = 0x059;
constexpr size_t CAL_POLY_T = 0x05D;
constexpr size_t CAL_CALIB_U = 0x075;
constexpr size_t CAL_MATRIX_U = 0x07D;
constexpr size_t CAL_TAYLOR_TU = 0x125;
constexpr size_t CAL_CAL_TU = 0x131;
constexpr size_t CAL_POLY_TRH = 0x135;
constexpr size_t CAL_VARIANT = 0x218;
constexpr size_t CAL_MATRIX_P = 0x25E;
constexpr size_t CAL_VECTOR_BP = 0x2A6;
constexpr size_t CAL_MATRIX_BT = 0x2BA;

void* rsCodec = nullptr;
uint16_t crcTable[256];
bool initialised = false;

uint32_t lsh16(uint32_t a, int32_t n) {
    const uint32_t m = 0xFFFF;

    if (n > 0) {
        return n >= 16 ? 0 : (a << n) & m;
    }

    return n <= -16 ? 0 : (a >> -n) & m;
}

void initialise() {
    if (initialised) {
        return;
    }

    for (uint16_t i = 0; i <= 255; ++i) {
        uint16_t crc = static_cast<uint16_t>(i * 256U);

        for (uint8_t j = 0; j <= 7; ++j) {
            crc = (crc & 0x8000U) ? static_cast<uint16_t>(lsh16(crc, 1) ^ 0x1021U)
                                  : static_cast<uint16_t>(lsh16(crc, 1));
        }

        crcTable[i] = static_cast<uint16_t>(lsh16(crc, -8) | lsh16(crc, 8));
    }

    rsCodec = rs41go_init_rs_char(8, 0x11d, 0, 1, 24, 0);
    initialised = true;
}

uint8_t reverseBits(uint8_t n) {
    static const uint8_t lookup[16] = {
        0x0, 0x8, 0x4, 0xc, 0x2, 0xa, 0x6, 0xe,
        0x1, 0x9, 0x5, 0xd, 0x3, 0xb, 0x7, 0xf
    };

    return static_cast<uint8_t>((lookup[n & 0x0f] << 4) | lookup[n >> 4]);
}

// OpenWXTTGO's reedsolomon41(): both codewords, each written back when it
// could be corrected. Returns the corrected symbols, or -1 when either
// codeword could not be. corrected1/2 are -1 for a failed codeword.
int32_t reedSolomon41(uint8_t buf[], uint32_t len2, int& corrected1, int& corrected2) {
    unsigned char b[256];
    unsigned char b1[256];
    int erasures[24];

    memset(b, 0, sizeof(b));
    memset(b1, 0, sizeof(b1));

    for (uint32_t i = 0; i <= len2; ++i) {
        b[230 - i] = buf[i * 2 + 56];
        b1[230 - i] = buf[i * 2 + 57];
    }

    for (uint32_t i = 0; i <= 23; ++i) {
        b[254 - i] = buf[i + 8];
        b1[254 - i] = buf[i + 32];
    }

    const int res = rsCodec != nullptr ? rs41go_decode_rs_char(rsCodec, b, erasures, 0) : -1;
    const int res1 = rsCodec != nullptr ? rs41go_decode_rs_char(rsCodec, b1, erasures, 0) : -1;

    if (res > 0 && res <= 12) {
        for (uint32_t i = 0; i <= len2; ++i) { buf[i * 2 + 56] = b[230 - i]; }
        for (uint32_t i = 0; i <= 23; ++i) { buf[i + 8] = b[254 - i]; }
    }

    if (res1 > 0 && res1 <= 12) {
        for (uint32_t i = 0; i <= len2; ++i) { buf[i * 2 + 57] = b1[230 - i]; }
        for (uint32_t i = 0; i <= 23; ++i) { buf[i + 32] = b1[254 - i]; }
    }

    corrected1 = res;
    corrected2 = res1;

    if (res < 0 || res1 < 0) {
        return -1;
    }

    return res + res1;
}

// OpenWXTTGO's crcrs(): the CRC of frame[from .. to-3] against the two bytes
// before 'to'.
bool crcOk(const uint8_t frame[], int32_t from, int32_t to) {
    uint16_t crc = 0xFFFF;

    for (int32_t i = from; i <= to - 3; ++i) {
        crc = static_cast<uint16_t>(lsh16(crc, -8) ^ crcTable[(crc ^ frame[i]) & 0xFF]);
    }

    return frame[to - 1] == static_cast<uint8_t>(crc) &&
           frame[to - 2] == static_cast<uint8_t>(lsh16(crc, -8));
}

int32_t getInt32(const uint8_t* f) {
    return static_cast<int32_t>(static_cast<uint32_t>(f[0]) |
                                (static_cast<uint32_t>(f[1]) << 8) |
                                (static_cast<uint32_t>(f[2]) << 16) |
                                (static_cast<uint32_t>(f[3]) << 24));
}

int32_t getInt16(const uint8_t* f) {
    const uint32_t n = static_cast<uint32_t>(f[0]) + 256U * f[1];
    return n >= 32768U ? static_cast<int32_t>(n) - 65536 : static_cast<int32_t>(n);
}

uint32_t getUint24(const uint8_t* f) {
    return static_cast<uint32_t>(f[0]) | (static_cast<uint32_t>(f[1]) << 8) |
           (static_cast<uint32_t>(f[2]) << 16);
}

double atang2(double x, double y) {
    double w;

    if (fabs(x) > fabs(y)) {
        w = atan(y / x);

        if (x < 0.0) {
            w = y > 0.0 ? 3.1415926535898 + w : w - 3.1415926535898;
        }
    } else if (y != 0.0) {
        w = 1.5707963267949 - atan(x / y);

        if (y < 0.0) {
            w = w - 3.1415926535898;
        }
    } else {
        w = 0.0;
    }

    return w;
}

// dxlAPRS wgs84r(): ECEF to latitude, longitude (radians) and height.
void wgs84r(double x, double y, double z, double& lat, double& lon, double& height) {
    const double h = x * x + y * y;

    if (h <= 0.0) {
        lat = 0.0;
        lon = 0.0;
        height = 0.0;
        return;
    }

    const double rh = sqrt(h);
    const double xh = x + rh;

    lon = atang2(xh, y) * 2.0;

    if (lon > 3.1415926535898) {
        lon -= 6.2831853071796;
    }

    const double t = atan(z * 1.003364089821 / rh);
    const double st = sin(t);
    const double ct = cos(t);

    lat = atan((z + 4.2841311513312E+4 * st * st * st) /
               (rh - 4.269767270718E+4 * ct * ct * ct));

    const double sl = sin(lat);
    height = rh / cos(lat) - 6.378137E+6 / sqrt(1.0 - 6.6943799901413E-3 * sl * sl);
}

// OpenWXTTGO's posrs41(): position and velocity from an ECEF block. False
// for the all-zero block an RS41 sends without a fix.
bool readPosition(const uint8_t* b, SondeTelemetry& t) {
    const double x = getInt32(b) * 0.01;
    const double y = getInt32(b + 4) * 0.01;
    const double z = getInt32(b + 8) * 0.01;

    t.rawEcefXcm = getInt32(b);
    t.rawEcefYcm = getInt32(b + 4);
    t.rawEcefZcm = getInt32(b + 8);

    if (x == 0 && y == 0 && z == 0) {
        return false;
    }

    double lat = 0.0;
    double lon = 0.0;
    double height = 0.0;
    wgs84r(x, y, z, lat, lon, height);

    const double vx = getInt16(b + 12) * 0.01;
    const double vy = getInt16(b + 14) * 0.01;
    const double vz = getInt16(b + 16) * 0.01;

    t.rawEcefVxCms = static_cast<int16_t>(getInt16(b + 12));
    t.rawEcefVyCms = static_cast<int16_t>(getInt16(b + 14));
    t.rawEcefVzCms = static_cast<int16_t>(getInt16(b + 16));

    const double vn = -(vx * sin(lat) * cos(lon)) - vy * sin(lat) * sin(lon) + vz * cos(lat);
    const double ve = -(vx * sin(lon)) + vy * cos(lon);
    const double vu = vx * cos(lat) * cos(lon) + vy * cos(lat) * sin(lon) + vz * sin(lat);

    double dir = atang2(vn, ve) / 1.7453292519943E-2;

    if (dir < 0.0) {
        dir += 360.0;
    }

    t.latitude = lat / 1.7453292519943E-2;
    t.longitude = lon / 1.7453292519943E-2;
    t.altitudeMetres = height;
    t.headingDegrees = dir;
    t.horizontalSpeedMps = sqrt(vn * vn + ve * ve);
    t.verticalSpeedMps = vu;

    if (static_cast<int>(lat * 10000) == 0 && static_cast<int>(lon * 10000) == 0) {
        return false;
    }

    return height > -1000.0 && height < 80000.0;
}

// Days from 1970-01-01 for a civil date (no time zone involved).
int32_t daysFromCivil(int32_t y, uint32_t m, uint32_t d) {
    y -= m <= 2;
    const int32_t era = (y >= 0 ? y : y - 399) / 400;
    const uint32_t yoe = static_cast<uint32_t>(y - era * 400);
    const uint32_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int32_t>(doe) - 719468;
}

// The date in the X-series position block, as UTC seconds.
uint32_t xSeriesDate(const uint8_t* f) {
    const int32_t year = f[0] + (f[1] << 8);

    if (year < 2000 || year > 2100 || f[2] < 1 || f[2] > 12 || f[3] < 1 || f[3] > 31) {
        return 0;
    }

    return static_cast<uint32_t>(daysFromCivil(year, f[2], f[3])) * 86400UL +
           f[4] * 3600UL + f[5] * 60UL + f[6];
}

// Hyland and Wexler, from ra-firmware.
float waterVaporSaturationPressure(float celsius) {
    float T = celsius + 273.15f;

    T = -0.4931358f + (1.0f + 4.61e-3f) * T - 1.3746454e-5f * T * T +
        1.2743214e-8f * T * T * T;

    const float p = expf(-5800.2206f / T + 1.3914993f + 6.5459673f * logf(T) -
                         4.8640239e-2f * T + 4.1764768e-5f * T * T -
                         1.4452093e-8f * T * T * T);

    return p / 100.0f;
}

}  // namespace

float Rs41GoDecoder::calFloat(size_t offset) const {
    float value = 0.0f;
    memcpy(&value, calibration_.raw + offset, sizeof(value));
    return value;
}

void Rs41GoDecoder::processSubframe(const uint8_t* bytes, int row) {
    // A raw byte from the frame: anything 0..255, whatever a sonde sends.
    if (row < 0 || row > 50) {
        return;
    }

    memcpy(calibration_.raw + 16 * row, bytes, 16);
    calibration_.valid |= (1ULL << row);
}

// The 7A measurement block: temperature, humidity, pressure, as OpenWXTTGO
// works them out from the calibration rows once enough of them are in.
void Rs41GoDecoder::readMeasurements(const uint8_t* p, SondeTelemetry& t) {
    const uint32_t tempMain = getUint24(p + 0);
    const uint32_t tempRef1 = getUint24(p + 3);
    const uint32_t tempRef2 = getUint24(p + 6);
    const uint32_t humMain = getUint24(p + 9);
    const uint32_t humRef1 = getUint24(p + 12);
    const uint32_t humRef2 = getUint24(p + 15);
    const uint32_t tempHumMain = getUint24(p + 18);
    const uint32_t tempHumRef1 = getUint24(p + 21);
    const uint32_t tempHumRef2 = getUint24(p + 24);
    const uint32_t presMain = getUint24(p + 27);
    const uint32_t presRef1 = getUint24(p + 30);
    const uint32_t presRef2 = getUint24(p + 33);
    const int32_t ptRaw = getInt16(p + 38);

    const uint64_t valid = calibration_.valid;

    const auto temperatureFrom = [&](uint32_t measured, uint32_t refMin, uint32_t refMax,
                                     size_t calT, size_t taylor, size_t poly) {
        if (refMax == refMin) {
            return NAN;
        }

        const float current = (float(measured) - float(refMin)) / float(refMax - refMin);
        const float low = calFloat(CAL_REF_RES_LOW);
        const float high = calFloat(CAL_REF_RES_HIGH);
        const float res = low + (high - low) * current;
        const float x = res * calFloat(calT);

        const float uncal = calFloat(taylor) + calFloat(taylor + 4) * x +
                            calFloat(taylor + 8) * x * x;

        float value = uncal + calFloat(poly);
        float power = uncal;

        for (int i = 1; i < 6; ++i) {
            value += calFloat(poly + 4 * i) * power;
            power *= uncal;
        }

        return value;
    };

    float pressure = NAN;
    const bool variantKnown = (valid & CALIB_VARIANT) == CALIB_VARIANT;

    if ((valid & CALIB_PRESSURE) == CALIB_PRESSURE && variantKnown &&
        calibration_.raw[CAL_VARIANT + 7] == 'P') {
        const float pt = ptRaw * 0.01f;
        const auto pm = [&](int i) { return calFloat(CAL_MATRIX_P + 4 * i); };

        float pw[6];
        pw[0] = pm(0) + pt * pm(7) + pt * pt * pm(11) + pt * pt * pt * pm(15);
        pw[1] = pm(1) + pt * pm(8) + pt * pt * pm(12) + pt * pt * pt * pm(16);
        pw[2] = pm(2) + pt * pm(9) + pt * pt * pm(13) + pt * pt * pt * pm(17);
        pw[3] = pm(3) + pt * pm(10) + pt * pt * pm(14);
        pw[4] = pm(4);
        pw[5] = pm(5);

        float r = float(presMain) - float(presRef1);

        if (r != 0.0f) {
            r = (float(presRef2) - float(presRef1)) * pm(6) / r;
            float xx = 1.0f;
            float value = 0.0f;

            for (int i = 0; i <= 5; ++i) {
                value += pw[i] * xx;
                xx *= r;
            }

            pressure = value;
        }
    }

    if (isfinite(pressure) && pressure > 0.0f && pressure < 1100.0f) {
        t.pressureHpa = pressure;
    }

    if ((valid & CALIB_TEMPERATURE) != CALIB_TEMPERATURE) {
        return;
    }

    const float temperature =
        temperatureFrom(tempMain, tempRef1, tempRef2, CAL_CAL_T, CAL_TAYLOR_T, CAL_POLY_T);

    if (isfinite(temperature) && temperature > -120.0f && temperature < 80.0f) {
        t.temperatureC = temperature;
    }

    if ((valid & CALIB_HUMIDITY) != CALIB_HUMIDITY || !isfinite(t.temperatureC) ||
        humRef2 == humRef1) {
        return;
    }

    const float sensorTemp =
        temperatureFrom(tempHumMain, tempHumRef1, tempHumRef2, CAL_CAL_TU, CAL_TAYLOR_TU, CAL_POLY_TRH);

    if (!isfinite(sensorTemp)) {
        return;
    }

    const float current = float(humMain - humRef1) / float(humRef2 - humRef1);
    const float capLow = calFloat(CAL_REF_CAP_LOW);
    const float capHigh = calFloat(CAL_REF_CAP_HIGH);
    const float C = capLow + (capHigh - capLow) * current;

    float Cp = (C / calFloat(CAL_CALIB_U) - 1.0f) * calFloat(CAL_CALIB_U + 4);

    // Without a pressure sensor, the pressure the altitude implies.
    float pressureNow = pressure;

    if (!isfinite(pressureNow)) {
        pressureNow = 1013.25f * expf(-1.18575919e-4f * static_cast<float>(
            isfinite(t.altitudeMetres) ? t.altitudeMetres : 0.0));
    }

    const float Tp = (sensorTemp - 20.0f) / 180.0f;
    float sum = 0.0f;
    float powc = 1.0f;
    const float pk = pressureNow / 1000.0f;

    for (int i = 0; i < 3; ++i) {
        float l = 0.0f;
        float powt = 1.0f;

        for (int j = 0; j < 4; ++j) {
            l += calFloat(CAL_MATRIX_BT + 4 * (4 * i + j)) * powt;
            powt *= Tp;
        }

        const float x = calFloat(CAL_VECTOR_BP + 4 * i);
        sum += l * (x * pk / (1.0f + x * pk) - x * powc / (1.0f + x));
        powc *= Cp;
    }

    Cp -= sum;
    sum = 0.0f;

    float xj = 1.0f;

    for (int j = 0; j < 7; ++j) {
        float yk = 1.0f;

        for (int k = 0; k < 6; ++k) {
            sum += xj * yk * calFloat(CAL_MATRIX_U + 4 * (6 * j + k));
            yk *= Tp;
        }

        xj *= Cp;
    }

    const float rh = sum * waterVaporSaturationPressure(sensorTemp) /
                     waterVaporSaturationPressure(t.temperatureC);

    // A faulty sonde can give infinity: a humidity is a number from 0 to 100.
    if (rh >= 0.0f && rh <= 100.0f) {
        t.humidityPercent = rh;
    }
}

DecodeResult Rs41GoDecoder::decode(
    const uint8_t* capturedPayload,
    size_t capturedLength,
    int8_t rssiDbm
) {
    initialise();

    DecodeResult result;
    SondeTelemetry& t = result.telemetry;
    t.type = SondeType::RS41;
    t.rssiDbm = rssiDbm;

    if (capturedPayload == nullptr || capturedLength != CAPTURED_LENGTH) {
        result.status = DecodeStatus::WrongLength;
        return result;
    }

    // As OpenWXTTGO's receive(): bit order reversed, then the scrambler off.
    uint8_t data[FRAME_LENGTH];
    memcpy(data, DEWHITENED_HEADER, sizeof(DEWHITENED_HEADER));

    for (size_t i = 0; i < CAPTURED_LENGTH; ++i) {
        const size_t at = i + 8;
        data[at] = static_cast<uint8_t>(reverseBits(capturedPayload[i]) ^ WHITENING_MASK[at & 0x3F]);
    }

    // The short frame only: a 320-byte capture cannot hold a long one.
    int corrected1 = -1;
    int corrected2 = -1;
    const int32_t corrected = reedSolomon41(data, 131, corrected1, corrected2);

    t.fecValid = corrected >= 0;
    t.correctedErrors = static_cast<uint8_t>((corrected1 > 0 ? corrected1 : 0) +
                                             (corrected2 > 0 ? corrected2 : 0));
    t.headerValid = data[56] == 0x0F;

    const uint32_t now = millis();

    bool statusOk = false;
    bool positionOk = false;
    bool timeOk = false;
    bool satsOk = false;
    int badBlocks = 0;
    bool encryptedSeen = false;

    // Block by block from the first after the frame type: type, length,
    // data, CRC. Each good block is used; a bad one is skipped.
    size_t p = 57;

    while (p < FRAME_LENGTH) {
        const uint8_t type = data[p++];
        const uint32_t len = data[p++] + 2UL;

        if (p + len > FRAME_LENGTH) {
            break;
        }

        if (!crcOk(data, static_cast<int32_t>(p), static_cast<int32_t>(p + len))) {
            ++badBlocks;
            p += len;
            continue;
        }

        const uint8_t* b = data + p;

        switch (type) {
            case 0x79: {   // 'y' status
                char serial[9];
                memcpy(serial, b + 2, 8);
                serial[8] = '\0';

                bool printable = true;
                for (int i = 0; i < 8; ++i) {
                    if (serial[i] < 0x20 || serial[i] > 0x7E) { printable = false; }
                }

                if (!printable) {
                    break;
                }

                // Another sonde on the channel: the last one's calibration
                // is not this one's.
                if (strncmp(serial, lastSerial_, 8) != 0) {
                    calibration_.valid = 0;
                    lastUtc_ = 0;
                    lastSats_ = 0;
                    lastEncrypted_ = false;
                    countdownS_ = -1;
                    memcpy(lastSerial_, serial, sizeof(lastSerial_));
                }

                t.frameNumber = static_cast<uint32_t>(b[0] + (b[1] << 8));
                memcpy(t.serial, serial, 9);
                t.batteryVoltage = b[10] / 10.0f;
                t.statusValid = true;
                t.statusCrcValid = true;
                statusOk = true;

                lastFrame_ = t.frameNumber;
                lastStatusMs_ = now;
                lastBattery_ = t.batteryVoltage;

                processSubframe(b + 24, b[23]);

                // Row 0x32 starts with the burst/kill timer countdown in
                // seconds (rs1729 rs41mod 'bt'); 0xFFFF = timer not active.
                if (b[23] == 0x32) {
                    const uint16_t cd = static_cast<uint16_t>(b[24] | (b[25] << 8));
                    countdownS_ = (cd == 0xFFFF) ? -1 : static_cast<int32_t>(cd);
                    countdownFrame_ = t.frameNumber;
                }
                break;
            }

            case 0x7C: {   // '|' GPS time
                const uint16_t week = static_cast<uint16_t>(getInt16(b));
                const uint32_t tow = static_cast<uint32_t>(getInt32(b + 2));

                if (week > 1000 && tow < 604800000UL) {
                    t.gpsWeek = week;
                    t.gpsTowMs = tow;
                    // GPS time as the sonde sends it (2.0.18.007): no leap
                    // seconds taken off, milliseconds kept (SondeHub rule).
                    t.utcSeconds = tow / 1000 + week * 604800UL + 315964800UL;
                    t.utcMillis = static_cast<uint16_t>(tow % 1000);
                    t.timeRef = SondeTelemetry::TIME_REF_GPS;
                    t.gpsInfoValid = true;
                    t.gps1CrcValid = true;
                    t.gpsInfoCrcValid = true;
                    timeOk = true;
                }
                break;
            }

            case 0x7B:     // '{' position
                positionOk = readPosition(b, t);
                t.satellites = b[18];
                satsOk = true;
                t.gps3CrcValid = true;
                t.gpsPositionCrcValid = true;
                break;

            case 0x82: {   // position, X series
                positionOk = readPosition(b, t);
                const uint32_t utc = xSeriesDate(b + 18);
                if (utc != 0) {
                    t.utcSeconds = utc;     // X series: the sonde sends UTC
                    // 2.0.18.009: byte 7 after the date = hundredths of a
                    // second (ublox NAV-PVT, rs1729 rs41mod: used when < 100).
                    t.utcMillis = (b[18 + 7] < 100) ? static_cast<uint16_t>(b[18 + 7] * 10) : 0;
                    t.timeRef = SondeTelemetry::TIME_REF_UTC;
                    timeOk = true;
                }
                t.gps3CrcValid = true;
                t.gpsPositionCrcValid = true;
                break;
            }

            case 0x83: {   // satellites, X series
                uint8_t sats = 0;
                for (int i = 0; i < 32; ++i) {
                    if (b[18 + i / 8] & (1 << (i & 7))) { ++sats; }
                }
                t.satellites = sats;
                satsOk = true;
                break;
            }

            case 0x7A:     // 'z' measurements
                readMeasurements(b, t);
                break;

            case 0x80:     // encrypted position/PTU (RS41-SGM, military)
                encryptedSeen = true;
                break;

            default:
                break;
        }

        p += len;
    }

    // The model, once its calibration rows have come in.
    if ((calibration_.valid & CALIB_VARIANT) == CALIB_VARIANT) {
        char variant[10];
        memcpy(variant, calibration_.raw + CAL_VARIANT, 9);
        variant[9] = '\0';

        if (variant[0] == 'R') {
            memcpy(t.typeLabel, variant, sizeof(t.typeLabel) - 1);
            t.typeLabel[sizeof(t.typeLabel) - 1] = '\0';
        }
    }

    // RS41-SGM: the encrypted block (CRC-checked) marks the sonde, before
    // its calibration rows give the model, and for frames without one.
    if (encryptedSeen && (statusOk || lastSerial_[0] != '\0')) {
        lastEncrypted_ = true;
    }
    if (lastEncrypted_) {
        t.encrypted = true;
        if (t.typeLabel[0] == '\0') {
            memcpy(t.typeLabel, "RS41-SGM", 9);
        }
    }

    // No status block of its own: as OpenWXTTGO keeps the sonde it last
    // heard, a good position still counts for it - for half a minute, with
    // the frame number it must have had.
    if (!statusOk) {
        if (!positionOk || lastSerial_[0] == '\0' || now - lastStatusMs_ > 30000) {
            result.status = t.fecValid ? DecodeStatus::StatusCrcFailed : DecodeStatus::FecFailed;
            return result;
        }

        memcpy(t.serial, lastSerial_, 9);
        t.frameNumber = lastFrame_ + (now - lastStatusMs_ + 500) / 1000;
        t.batteryVoltage = lastBattery_;
        t.statusValid = true;
    }

    // A frame without its time row: the RS41 sends one frame per GPS
    // second, so its time follows from the frame number, not from the
    // receiver clock (2.0.18.007).
    if (timeOk) {
        lastUtc_ = t.utcSeconds;
        lastUtcMillis_ = t.utcMillis;
        lastUtcRef_ = t.timeRef;
        lastUtcFrame_ = t.frameNumber;
        lastUtcMs_ = now;
    } else if (lastUtc_ != 0 && now - lastUtcMs_ < 60000 && t.frameNumber >= lastUtcFrame_ &&
               t.frameNumber - lastUtcFrame_ < 60) {
        t.utcSeconds = lastUtc_ + (t.frameNumber - lastUtcFrame_);
        t.utcMillis = lastUtcMillis_;
        t.timeRef = lastUtcRef_;
    }

    if (satsOk) {
        lastSats_ = t.satellites;
    } else {
        t.satellites = lastSats_;
    }

    // The countdown, aged by the frames (one per second) since row 0x32;
    // dropped after two calibration cycles without a fresh one.
    if (countdownS_ >= 0 && t.frameNumber >= countdownFrame_ &&
        t.frameNumber - countdownFrame_ <= 102) {
        const int32_t left = countdownS_ - static_cast<int32_t>(t.frameNumber - countdownFrame_);
        t.burstTimerS = left > 0 ? left : 0;
    }

    (void)badBlocks;

    t.positionValid = positionOk;
    t.valid = true;
    result.status = positionOk ? DecodeStatus::Valid : DecodeStatus::ValidNoGpsFix;
    return result;
}
