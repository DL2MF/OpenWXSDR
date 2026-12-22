// RS92 decoder tests (2.0.16.016): serial validation and confirmation, and
// PTU (temperature, humidity, pressure) from the 32 calibration subframes.
// Base frame: a real RS92-SGP frame (K4953934) from rs1729/RS ecc/ecc.txt.
// Frames are changed here, their CRCs and Reed-Solomon parity rebuilt, and
// fed to Rs92Decoder::decode as the on-air bit stream (Manchester, 8N1).

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../core/openwxdeck/decoders/rs92_decoder.h"

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) { ++failures; }
}

static const char* REAL =
    "2a2a2a2a2a106510e81820204b34393533393334006100083d3d07b342bb3e9809d3bc3f754c963bebfb690cca2b0fd9670f00670f"
    "8c0f11a458111e8810da410d30430ddc84673db01c852167ab07298b3cb05a536e0fffcf4faf7f4f3fff8fcfffffffff7fe5918aef"
    "20e8110175879900d0e0e900061f8c048aa393009edea1fe2557dc0019549f04b5160d00ae998b00e12a4200370b8608cacc1900b3"
    "e08905bd60040126da9303e1d4b4006d04a00573469700d6a98b00699f120195828f046ed7680503030000000000000000b27dff02"
    "02000200f0be2a40a7cd69b9ed0668ec12182e8560ea6dd0733612a1";

using Frame = std::vector<uint8_t>;

static Frame realFrame() {
    Frame f;
    for (size_t i = 0; REAL[i] && REAL[i + 1]; i += 2) { f.push_back(static_cast<uint8_t>(std::stoi(std::string(REAL + i, 2), nullptr, 16))); }
    return f;
}

static uint16_t crc16(const uint8_t* d, size_t n) {
    uint16_t r = 0xFFFF;
    for (size_t i = 0; i < n; ++i) {
        r ^= static_cast<uint16_t>(d[i] << 8);
        for (int b = 0; b < 8; ++b) { r = (r & 0x8000) ? static_cast<uint16_t>((r << 1) ^ 0x1021) : static_cast<uint16_t>(r << 1); }
    }
    return r;
}
static void setCrc(Frame& f, size_t pos, size_t len) {
    const uint16_t c = crc16(f.data() + pos, len);
    f[pos + len] = static_cast<uint8_t>(c & 0xFF);
    f[pos + len + 1] = static_cast<uint8_t>(c >> 8);
}

// RS(255,231) over GF(2^8)/0x11d, fcr 0, prim 1 (Karn's encode_rs), with the
// RS92 codeword layout the decoder uses (data and parity written backwards).
static void rsEncode(Frame& f) {
    static int alpha[256], index[256], gen[25];
    static bool init = false;
    if (!init) {
        int sr = 1;
        for (int i = 0; i < 255; ++i) { index[sr] = i; alpha[i] = sr; sr <<= 1; if (sr & 0x100) { sr ^= 0x11d; } }
        index[0] = 255; alpha[255] = 0;
        gen[0] = 1;
        for (int i = 0, root = 0; i < 24; ++i, ++root) {
            gen[i + 1] = 1;
            for (int j = i; j > 0; --j) {
                gen[j] = gen[j] ? gen[j - 1] ^ alpha[(index[gen[j]] + root) % 255] : gen[j - 1];
            }
            gen[0] = alpha[(index[gen[0]] + root) % 255];
        }
        for (int i = 0; i <= 24; ++i) { gen[i] = index[gen[i]]; }
        init = true;
    }
    uint8_t cw[255] = {};
    for (int i = 0; i <= 209; ++i) { cw[230 - i] = f[i + 6]; }
    uint8_t bb[24] = {};
    for (int i = 0; i < 231; ++i) {
        const int fb = index[cw[i] ^ bb[0]];
        if (fb != 255) { for (int j = 1; j < 24; ++j) { bb[j] ^= alpha[(fb + gen[24 - j]) % 255]; } }
        std::memmove(bb, bb + 1, 23);
        bb[23] = fb != 255 ? alpha[(fb + gen[0]) % 255] : 0;
    }
    for (int i = 0; i <= 23; ++i) { f[i + 216] = bb[23 - i]; }
}

static std::vector<uint8_t> onAir(const Frame& f) {
    std::vector<int> bits;
    for (size_t i = 6; i < f.size(); ++i) {
        int b[10] = {0};
        for (int k = 0; k < 8; ++k) { b[1 + k] = (f[i] >> k) & 1; }
        b[9] = 1;
        for (int k = 0; k < 10; ++k) { bits.push_back(!b[k]); bits.push_back(b[k]); }
    }
    std::vector<uint8_t> out((bits.size() + 7) / 8, 0);
    for (size_t i = 0; i < bits.size(); ++i) { if (bits[i]) { out[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8)); } }
    return out;
}

static DecodeResult feed(Rs92Decoder& d, const Frame& f) {
    const auto p = onAir(f);
    return d.decode(p.data(), p.size(), -50);
}

static Frame withSerial(Frame f, const char* serial, uint16_t number) {
    std::memcpy(f.data() + 0x0C, serial, 8);
    f[0x08] = static_cast<uint8_t>(number & 0xFF);
    f[0x09] = static_cast<uint8_t>(number >> 8);
    setCrc(f, 0x08, 32);
    rsEncode(f);
    return f;
}

// Many byte errors: beyond what Reed-Solomon repairs (12).
static Frame damaged(Frame f, uint8_t pattern) {
    for (int e = 0; e < 16; ++e) { f[0x0C + (e * 7) % 60] ^= pattern; }
    return f;
}

static bool hasSerial(const DecodeResult& r) { return r.telemetry.serial[0] != '\0'; }

int main() {
    std::printf("RS92 tests\n");
    const Frame real = realFrame();
    check(real.size() == 240, "real frame is 240 bytes");
    {
        Frame f = real;
        rsEncode(f);
        check(std::memcmp(f.data() + 216, real.data() + 216, 24) == 0, "RS encoder reproduces the real frame's parity");
        check(crc16(real.data() + 0x08, 32) == (real[0x28] | (real[0x29] << 8)), "real frame CFG CRC good");
    }

    check(rs92SerialValid("K4433216"), "K4433216 valid");
    for (const char* bad : {"K44332q6", "44#3216", "k4422216", "Ku43324", "K443321v", "OTt33294", "K4s316"}) {
        char what[64];
        std::snprintf(what, sizeof(what), "%s rejected", bad);
        check(!rs92SerialValid(bad), what);
    }

    {
        Rs92Decoder d;
        const auto r1 = feed(d, real);
        check(!hasSerial(r1) && r1.status == DecodeStatus::SerialNotResolved, "first frame: serial not yet confirmed");
        const auto r2 = feed(d, real);
        check(std::strcmp(r2.telemetry.serial, "K4953934") == 0, "second consistent frame confirms K4953934");
        check(r2.telemetry.frameNumber == 6376, "frame number 6376");
        const auto r3 = feed(d, damaged(real, 0x11));
        check(!r3.telemetry.fecValid, "16 byte errors: Reed-Solomon fails");
        check(!hasSerial(r3) || std::strcmp(r3.telemetry.serial, "K4953934") == 0,
              "damaged frame never reports a garbled serial");
        check(hasSerial(r3) && r3.telemetry.frameNumber == 6377, "damaged frame kept under confirmed serial, frame +1");
    }

    {
        Rs92Decoder d;
        int reported = 0;
        for (uint8_t p : {0x11, 0x22, 0x05, 0x40, 0x13}) { reported += hasSerial(feed(d, damaged(real, p))); }
        check(reported == 0, "only damaged frames: no serial at all");
    }

    {
        Rs92Decoder d;
        feed(d, real);
        feed(d, real);
        const auto a = feed(d, withSerial(real, "K4953935", 6377));
        check(std::strcmp(a.telemetry.serial, "K4953935") != 0, "one frame of another serial is not taken");
        const auto b = feed(d, withSerial(real, "K4953935", 6378));
        check(std::strcmp(b.telemetry.serial, "K4953935") == 0, "two in a row: channel switches to the new sonde");
        const auto c = feed(d, withSerial(real, "K49539x5", 6379));
        check(!hasSerial(c), "CRC-good but malformed serial is not reported");
    }

    {
        // PTU: 32 calibration subframes, then a measurement.
        uint8_t cal[512] = {};
        const struct { uint8_t idx; float v; } coeff[] = {
            {10, 300.0f}, {11, 50.0f}, {17, 1.8f},     // pressure
            {30, -50.0f}, {31, 10.0f}, {37, 1.6f},     // temperature
            {40, 20.0f}, {41, 5.0f}, {47, 4.0f / 3.0f},// humidity 1
            {57, 2.0f},                                // humidity 2 (0)
        };
        int j = 0;
        for (const auto& c : coeff) { cal[0x40 + 5 * j] = c.idx; std::memcpy(cal + 0x40 + 5 * j + 1, &c.v, 4); ++j; }
        for (; j < 66; ++j) { cal[0x40 + 5 * j] = 200; }   // unused index
        auto put24 = [](Frame& f, int ch, uint32_t v) {
            f[0x2C + 3 * ch] = v & 0xFF; f[0x2C + 3 * ch + 1] = (v >> 8) & 0xFF; f[0x2C + 3 * ch + 2] = (v >> 16) & 0xFF;
        };
        Rs92Decoder d;
        DecodeResult r;
        for (int k = 0; k < 33; ++k) {
            Frame f = real;
            f[0x17] = static_cast<uint8_t>(k % 32);
            std::memcpy(f.data() + 0x18, cal + (k % 32) * 16, 16);
            put24(f, 0, 700000); put24(f, 1, 800000); put24(f, 2, 800000); put24(f, 3, 1000000);
            put24(f, 4, 0);      put24(f, 5, 600000); put24(f, 6, 400000); put24(f, 7, 500000);
            setCrc(f, 0x2C, 24);
            r = feed(d, withSerial(f, "K4953934", static_cast<uint16_t>(7000 + k)));
            if (k == 10) { check(std::isnan(r.telemetry.temperatureC), "no temperature before calibration complete"); }
        }
        std::printf("  T %.2f C, RH %.1f %%, P %.1f hPa\n", r.telemetry.temperatureC, r.telemetry.humidityPercent, r.telemetry.pressureHpa);
        check(std::fabs(r.telemetry.temperatureC + 40.0f) < 0.05f, "temperature -40.0 C");
        check(std::fabs(r.telemetry.humidityPercent - 25.0f) < 0.1f, "humidity 25 %");
        check(std::fabs(r.telemetry.pressureHpa - 350.0f) < 0.1f, "pressure 350 hPa");
    }

    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
