// RS41 decoder tests: frames are built here (blocks with CRC, whitening,
// bit order) as the decoder undoes them, then fed to Rs41GoDecoder::decode.
// Covers the RS41-SGM marking: a CRC-valid encrypted block (0x80) labels the
// sonde "RS41-SGM" with encrypted=true, status-only (no position); an
// ordinary RS41 frame is not marked.

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../core/openwxdeck/decoders/rs41go_decoder.h"

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) { ++failures; }
}

static const uint8_t MASK[64] = {
    150, 131, 62, 81, 177, 73, 8, 152, 50, 5, 89, 14, 249, 68, 198, 38,
    33, 96, 194, 234, 121, 93, 109, 161, 84, 105, 71, 12, 220, 232, 92, 241,
    247, 118, 130, 127, 7, 153, 162, 44, 147, 124, 48, 99, 245, 16, 46, 97,
    208, 188, 180, 182, 6, 170, 244, 35, 120, 110, 59, 174, 191, 123, 76, 193
};

static uint8_t rev(uint8_t n) {
    uint8_t r = 0;
    for (int i = 0; i < 8; ++i) { if (n & (1 << i)) { r |= static_cast<uint8_t>(0x80 >> i); } }
    return r;
}

static uint16_t crc16(const uint8_t* d, size_t n) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; ++i) {
        crc ^= static_cast<uint16_t>(d[i] << 8);
        for (int b = 0; b < 8; ++b) { crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021) : static_cast<uint16_t>(crc << 1); }
    }
    return crc;
}

// One block at p: type, length, data, CRC (little-endian). Returns the next p.
static size_t block(uint8_t* f, size_t p, uint8_t type, const std::vector<uint8_t>& data) {
    f[p] = type;
    f[p + 1] = static_cast<uint8_t>(data.size());
    std::memcpy(f + p + 2, data.data(), data.size());
    const uint16_t crc = crc16(f + p + 2, data.size());
    f[p + 2 + data.size()] = static_cast<uint8_t>(crc & 0xFF);
    f[p + 3 + data.size()] = static_cast<uint8_t>(crc >> 8);
    return p + 4 + data.size();
}

static std::vector<uint8_t> frame(const char* serial, uint16_t number, bool encrypted,
                                  uint8_t row = 0, uint16_t countdown = 0,
                                  uint16_t gpsWeek = 0, uint32_t gpsTowMs = 0,
                                  const uint8_t* xDate = nullptr) {
    uint8_t f[320] = {};
    f[56] = 0x0F;
    std::vector<uint8_t> status(40, 0);
    status[0] = static_cast<uint8_t>(number & 0xFF);
    status[1] = static_cast<uint8_t>(number >> 8);
    std::memcpy(status.data() + 2, serial, 8);
    status[10] = 28;   // 2.8 V
    status[23] = row;  // calibration row (0x32: burst/kill countdown)
    status[24] = static_cast<uint8_t>(countdown & 0xFF);
    status[25] = static_cast<uint8_t>(countdown >> 8);
    size_t p = block(f, 57, 0x79, status);
    if (gpsWeek != 0) {   // '|' GPS time block: week, time of week in ms
        std::vector<uint8_t> gps(30, 0);
        gps[0] = static_cast<uint8_t>(gpsWeek & 0xFF);
        gps[1] = static_cast<uint8_t>(gpsWeek >> 8);
        for (int i = 0; i < 4; ++i) { gps[2 + i] = static_cast<uint8_t>(gpsTowMs >> (8 * i)); }
        p = block(f, p, 0x7C, gps);
    }
    if (xDate != nullptr) {   // 0x82 X-series position: date/time UTC at +18
        std::vector<uint8_t> pos(40, 0);
        std::memcpy(pos.data() + 18, xDate, 8);
        p = block(f, p, 0x82, pos);
    }
    if (encrypted) {
        std::vector<uint8_t> secret(96);
        for (size_t i = 0; i < secret.size(); ++i) { secret[i] = static_cast<uint8_t>(i * 37 + 11); }
        p = block(f, p, 0x80, secret);
    }
    std::vector<uint8_t> pad(320 - p - 4, 0x11);
    block(f, p, 0x76, pad);
    std::vector<uint8_t> captured(312);
    for (size_t i = 0; i < captured.size(); ++i) {
        const size_t at = i + 8;
        captured[i] = rev(static_cast<uint8_t>(f[at] ^ MASK[at & 0x3F]));
    }
    return captured;
}

int main() {
    std::printf("RS41 decoder tests\n");
    {
        Rs41GoDecoder d;
        auto c = frame("V1234567", 100, true);
        DecodeResult r = d.decode(c.data(), c.size(), -60);
        check(decodeStatusIsValid(r.status), "SGM frame accepted (status only)");
        check(r.status == DecodeStatus::ValidNoGpsFix, "SGM frame has no position");
        check(std::strcmp(r.telemetry.serial, "V1234567") == 0, "SGM serial read");
        check(r.telemetry.encrypted, "SGM frame marked encrypted");
        check(std::strcmp(sondeTelemetryTypeName(r.telemetry), "RS41-SGM") == 0, "SGM labelled RS41-SGM");
        check(r.telemetry.frameNumber == 100, "SGM frame number read");
        check(std::fabs(r.telemetry.batteryVoltage - 2.8f) < 0.01f, "SGM battery read");
    }
    {
        Rs41GoDecoder d;
        auto c = frame("S7654321", 5, false);
        DecodeResult r = d.decode(c.data(), c.size(), -60);
        check(decodeStatusIsValid(r.status), "plain RS41 frame accepted");
        check(!r.telemetry.encrypted, "plain RS41 not marked encrypted");
        check(std::strcmp(sondeTelemetryTypeName(r.telemetry), "RS41-SGM") != 0, "plain RS41 not labelled SGM");
    }
    {
        Rs41GoDecoder d;
        auto a = frame("V1111111", 1, true);
        auto b = frame("S2222222", 2, false);
        d.decode(a.data(), a.size(), -60);
        DecodeResult r = d.decode(b.data(), b.size(), -60);
        check(!r.telemetry.encrypted, "next sonde on the channel not inherited as SGM");
    }
    {
        // 2.0.16.028: burst/kill timer countdown from calibration row 0x32.
        Rs41GoDecoder d;
        auto a = frame("S3333333", 10, false);
        DecodeResult r = d.decode(a.data(), a.size(), -60);
        check(r.telemetry.burstTimerS == -1, "no burst timer before row 0x32");
        auto b = frame("S3333333", 11, false, 0x32, 3600);
        r = d.decode(b.data(), b.size(), -60);
        check(r.telemetry.burstTimerS == 3600, "burst timer read from row 0x32");
        auto c = frame("S3333333", 21, false, 0x05, 0);
        r = d.decode(c.data(), c.size(), -60);
        check(r.telemetry.burstTimerS == 3590, "burst timer aged by frame number");
        auto e = frame("S3333333", 200, false, 0x06, 0);
        r = d.decode(e.data(), e.size(), -60);
        check(r.telemetry.burstTimerS == -1, "stale burst timer dropped");
        auto f = frame("S3333333", 201, false, 0x32, 0xFFFF);
        r = d.decode(f.data(), f.size(), -60);
        check(r.telemetry.burstTimerS == -1, "0xFFFF = timer not active");
        auto g = frame("S3333333", 202, false, 0x32, 120);
        d.decode(g.data(), g.size(), -60);
        auto h = frame("S4444444", 203, false, 0x07, 0);
        r = d.decode(h.data(), h.size(), -60);
        check(r.telemetry.burstTimerS == -1, "burst timer not inherited by next sonde");
    }
    {
        // 2.0.18.007: SondeHub wants the sonde's GPS time as sent - no 18 leap
        // seconds off, milliseconds kept. Frame 6524 of Y3333455 (field report
        // 2026-12-04): auto_rx 2026-12-04T01:03:10.997Z, owxrx <= 2.0.18.006
        // sent 01:02:52.000Z. GPS week 2447, tow 435790997 ms.
        Rs41GoDecoder d;
        auto a = frame("Y3333455", 6524, false, 0, 0, 2447, 435790997UL);
        DecodeResult r = d.decode(a.data(), a.size(), -60);
        std::printf("  frame 6524: utc %lu.%03u ref %u\n", static_cast<unsigned long>(r.telemetry.utcSeconds),
                    static_cast<unsigned>(r.telemetry.utcMillis), static_cast<unsigned>(r.telemetry.timeRef));
        check(r.telemetry.utcSeconds == 1796346190UL, "GPS time as sent (no leap seconds off)");
        check(r.telemetry.utcMillis == 997, "milliseconds kept");
        check(r.telemetry.timeRef == SondeTelemetry::TIME_REF_GPS, "time reference GPS");
        // A frame without the time block: time follows the frame number.
        auto b = frame("Y3333455", 6526, false);
        r = d.decode(b.data(), b.size(), -60);
        check(r.telemetry.utcSeconds == 1796346192UL && r.telemetry.utcMillis == 997,
              "missing time block: time from the frame number");
    }
    {
        // 2.0.18.009: X-series (0x82) UTC time keeps its hundredths of a
        // second (rs1729 rs41mod: byte 7 after the date, used when < 100).
        Rs41GoDecoder d;
        const uint8_t xd[8] = {0xEA, 0x07, 12, 4, 1, 2, 52, 99};   // 2026-12-04 01:02:52.99
        auto a = frame("Y3333456", 100, false, 0, 0, 0, 0, xd);
        DecodeResult r = d.decode(a.data(), a.size(), -60);
        check(r.telemetry.utcSeconds == 1796346172UL, "X series UTC date/time");
        check(r.telemetry.utcMillis == 990, "X series hundredths kept");
        check(r.telemetry.timeRef == SondeTelemetry::TIME_REF_UTC, "X series time reference UTC");
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
