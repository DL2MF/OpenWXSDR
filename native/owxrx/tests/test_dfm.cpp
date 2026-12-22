// DFM decoder identity tests: frames are encoded here (Hamming(8,4),
// interleave, Manchester) exactly as the decoder undoes them, then fed to
// DfmDecoder::decode. Covers the Graw PS-15 dropsonde (two-frame serial on
// CFG channel 0x7) against the DFM-06P (DFM-06 style serial on 0x7) and a
// DFM-09 (two-frame serial on 0xA).

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../core/openwxdeck/decoders/dfm_decoder.h"

static int failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) { ++failures; }
}

static const uint8_t PARITY[4][4] = {{0,1,1,1},{1,0,1,1},{1,1,0,1},{1,1,1,0}};

// nibbles -> interleaved coded bits written into frame at bit offset
static void encodeBlocks(const std::vector<uint8_t>& nib, uint8_t* frame, int bitOffset) {
    const int blocks = static_cast<int>(nib.size());
    for (int i = 0; i < blocks; ++i) {
        uint8_t code[8];
        for (int j = 0; j < 4; ++j) { code[j] = (nib[i] >> (3 - j)) & 1; }
        for (int r = 0; r < 4; ++r) {
            uint8_t p = 0;
            for (int j = 0; j < 4; ++j) { p ^= PARITY[r][j] & code[j]; }
            code[4 + r] = p;
        }
        for (int j = 0; j < 8; ++j) {
            const int index = bitOffset + blocks * j + i;
            const uint8_t bit = code[j] ? 0 : 1;          // decoder inverts
            frame[index / 8] |= static_cast<uint8_t>(bit << (7 - (index & 7)));
        }
    }
}

// cfg: 7 nibbles; dat: 13 nibbles each.
static std::vector<uint8_t> buildCapture(const std::vector<uint8_t>& cfg,
                                         const std::vector<uint8_t>& d1,
                                         const std::vector<uint8_t>& d2) {
    uint8_t frame[33] = {};
    encodeBlocks(cfg, frame, 0);
    encodeBlocks(d1, frame, 7 * 8);
    encodeBlocks(d2, frame, 20 * 8);
    std::vector<uint8_t> cap(66, 0);
    for (int bit = 0; bit < 33 * 8; ++bit) {
        const uint8_t v = (frame[bit >> 3] >> (7 - (bit & 7))) & 1;
        const int a = bit * 2, b = bit * 2 + 1;
        cap[a >> 3] |= static_cast<uint8_t>(v << (7 - (a & 7)));
        cap[b >> 3] |= static_cast<uint8_t>((v ^ 1) << (7 - (b & 7)));
    }
    return cap;
}

static std::vector<uint8_t> nibbles(uint32_t value, int count) {
    std::vector<uint8_t> n(count);
    for (int i = count - 1; i >= 0; --i) { n[i] = value & 0xF; value >>= 4; }
    return n;
}

// CFG: channel byte, 16-bit data, low nibble.
static std::vector<uint8_t> cfgBlock(uint8_t chan, uint16_t data, uint8_t low) {
    return nibbles((static_cast<uint32_t>(chan) << 20) | (static_cast<uint32_t>(data) << 4) | low, 7);
}

// Classic-layout DAT block 'block' with 6 data bytes.
static std::vector<uint8_t> datBlock(uint8_t block, const uint8_t b[6]) {
    std::vector<uint8_t> n;
    for (int i = 0; i < 6; ++i) { n.push_back(b[i] >> 4); n.push_back(b[i] & 0xF); }
    n.push_back(block);
    return n;
}

struct Result { std::string serial, label; int validFrames = 0; float temp = NAN; };

// cfgs: the CFG cycle (one per frame); DAT cycles through blocks 0..8.
static Result run(const std::vector<std::vector<uint8_t>>& cfgs, int frames) {
    DfmDecoder dec;
    dec.reset();
    dec.setProfileVariant(0);
    Result r;
    int dat = 0;
    for (int f = 0; f < frames; ++f) {
        uint8_t z[6] = {0, 0, 0, 0, 0, 0};
        uint8_t b0[6] = {0, 0, 0, 0, 0, 0}; b0[3] = static_cast<uint8_t>(f);   // frame counter
        uint8_t b8[6] = {0x7E, 0xAB, 0x40, 0x00, 8, 0};                      // 2026-11-08 00:00
        auto blk = [&](int n) { return n == 0 ? datBlock(0, b0) : n == 8 ? datBlock(8, b8) : datBlock(n, z); };
        auto d1 = blk(dat % 9); auto d2 = blk((dat + 1) % 9); dat += 2;
        auto cap = buildCapture(cfgs[f % cfgs.size()], d1, d2);
        DecodeResult res = dec.decode(cap.data(), cap.size(), -60);
        if (decodeStatusIsValid(res.status)) {
            ++r.validFrames;
            r.serial = res.telemetry.serial;
            r.label = sondeTelemetryTypeName(res.telemetry);
            r.temp = res.telemetry.temperatureC;
        }
    }
    return r;
}

int main() {
    // PS-15: serial 12345678 on channel 0x7 ("0x70aaaab", halves alternate).
    {
        std::printf("PS-15 dropsonde (two-frame serial on 0x7)\n");
        const uint32_t sn = 12345678;
        std::vector<std::vector<uint8_t>> cyc;
        for (int c = 0; c < 2; ++c) {
            for (uint8_t ch = 0; ch <= 6; ++ch) { cyc.push_back(cfgBlock(static_cast<uint8_t>(ch << 4 | 0x0E), 0x4000 + ch * 0x111, 3)); }
            cyc.push_back(cfgBlock(0x70, c == 0 ? (sn >> 16) : (sn & 0xFFFF), static_cast<uint8_t>(c)));
        }
        Result r = run(cyc, 64);
        std::printf("    serial %s label %s frames %d\n", r.serial.c_str(), r.label.c_str(), r.validFrames);
        check(r.serial == "12345678", "serial 12345678");
        check(r.label == "PS-15", "type label PS-15");
        check(std::isnan(r.temp), "no temperature (PS-15 has no PTU output)");
    }
    // DFM-06P: DFM-06 style single-frame serial on 0x7 (hex digits = serial).
    {
        std::printf("DFM-06P (single-frame serial on 0x7)\n");
        std::vector<std::vector<uint8_t>> cyc;
        for (uint8_t ch = 0; ch <= 6; ++ch) { cyc.push_back(cfgBlock(static_cast<uint8_t>(ch << 4 | 0x0E), 0x4000 + ch * 0x111, 3)); }
        cyc.push_back(cfgBlock(0x76, 0x1234, 5));        // serial 0x612345 -> "612345"
        Result r = run(cyc, 200);
        std::printf("    serial %s label %s frames %d\n", r.serial.c_str(), r.label.c_str(), r.validFrames);
        check(r.serial == "612345", "serial 612345");
        check(r.label == "DFM-06", "type label DFM-06 (not PS-15)");
    }
    // DFM-09: two-frame serial on 0xA must stay DFM-09.
    {
        std::printf("DFM-09 (two-frame serial on 0xA)\n");
        const uint32_t sn = 21065615;
        std::vector<std::vector<uint8_t>> cyc;
        for (int c = 0; c < 2; ++c) {
            for (uint8_t ch = 0; ch <= 9; ++ch) { cyc.push_back(cfgBlock(static_cast<uint8_t>(ch << 4 | 0x0E), 0x4000 + ch * 0x111, 3)); }
            cyc.push_back(cfgBlock(0xAC, c == 0 ? (sn >> 16) : (sn & 0xFFFF), static_cast<uint8_t>(c)));
        }
        Result r = run(cyc, 120);
        std::printf("    serial %s label %s frames %d\n", r.serial.c_str(), r.label.c_str(), r.validFrames);
        check(r.serial == "21065615", "serial 21065615");
        check(r.label == "DFM-09", "type label DFM-09");
    }
    std::printf(failures ? "\n%d FAILED\n" : "\nall passed\n", failures);
    return failures ? 1 : 0;
}
