// PC harness for the full receiver: synthesised sonde transmissions in,
// telemetry out of OpenWXDeck's decoders. Where test_engine checks the bytes
// the sync stage hands over, this checks what the app finally gets - the
// band scan finding the carrier, the decoder for the right family, the
// polarity variant reaching DFM, a position coming out of an M10 frame.
//
// The frames are built here to the decoders' own rules (M10 CRC, DFM
// Hamming codewords); a real recording is still the test to add.

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <map>
#include <vector>

#include "../core/receiver/gain_policy.h"
#include "../core/receiver/receiver.h"
#include "../core/receiver/snr_meter.h"
#include "../core/engine/channel.h"
#include "../core/openwxdeck/decoders/m10m20_decoder.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

using namespace owx;

namespace {

constexpr double SAMPLE_RATE = 2400000.0;
constexpr uint32_t CENTER_HZ = 403250000;

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) { ++failures; }
}

const Profile& profileFor(Family family) {
    for (const Profile& p : defaultProfiles()) {
        if (p.family == family) { return p; }
    }
    return defaultProfiles().front();
}

// One FSK transmission: preamble, sync word, payload, as test_engine sends it.
void addBurst(std::vector<std::complex<float>>& iq, size_t start, const Profile& profile,
              uint32_t frequencyHz, bool invert, const std::vector<uint8_t>& payload, double amplitude) {
    std::vector<int> bits;
    for (int i = 0; i < 80; ++i) { bits.push_back(i & 1); }
    for (uint8_t b : profile.syncWord) { for (int i = 7; i >= 0; --i) { bits.push_back((b >> i) & 1); } }
    for (uint8_t b : payload) { for (int i = 7; i >= 0; --i) { bits.push_back((b >> i) & 1); } }
    for (int i = 0; i < 16; ++i) { bits.push_back(i & 1); }

    const double spb = SAMPLE_RATE / profile.bitRate;
    const double carrier = static_cast<double>(frequencyHz) - CENTER_HZ + 900.0;
    const size_t length = static_cast<size_t>(bits.size() * spb);
    const size_t smooth = static_cast<size_t>(spb / 2);

    std::vector<double> nrz(length);
    for (size_t n = 0; n < length; ++n) {
        const int bit = bits[std::min(bits.size() - 1, static_cast<size_t>(n / spb))];
        nrz[n] = (bit ^ (invert ? 1 : 0)) ? 1.0 : -1.0;
    }

    double acc = 0.0, phase = 0.0;
    for (size_t n = 0; n < length && start + n < iq.size(); ++n) {
        acc += nrz[n] - (n >= smooth ? nrz[n - smooth] : 0.0);
        phase += 2.0 * M_PI * (carrier + profile.deviationHz * acc / smooth) / SAMPLE_RATE;
        iq[start + n] += std::polar(static_cast<float>(amplitude), static_cast<float>(phase));
    }
}

std::vector<uint8_t> toU8(const std::vector<std::complex<float>>& iq) {
    std::vector<uint8_t> out(iq.size() * 2);
    for (size_t i = 0; i < iq.size(); ++i) {
        auto q = [](float v) { return static_cast<uint8_t>(std::clamp(std::lround(v * 127.5f + 127.5f), 0L, 255L)); };
        out[2 * i] = q(iq[i].real());
        out[2 * i + 1] = q(iq[i].imag());
    }
    return out;
}

// --- M10, built the way M10M20Decoder reads it -----------------------------

uint16_t m10CrcStep(int c, uint8_t b) {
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

void putBe32(uint8_t* d, int32_t v) {
    d[0] = static_cast<uint8_t>(v >> 24); d[1] = static_cast<uint8_t>(v >> 16);
    d[2] = static_cast<uint8_t>(v >> 8); d[3] = static_cast<uint8_t>(v);
}

// A standard M10 frame at the given position, as line bits: each data bit
// is two line bits whose XOR is the bit.
std::vector<uint8_t> m10Frame(double lat, double lon, double altMetres, unsigned second, uint8_t serialLow = 0x34,
                              uint8_t yearMonth = 0x91) {
    uint8_t data[101] = {};
    data[0] = 0x64; data[1] = 0x9F; data[2] = 0x20;
    putBe32(data + 10, static_cast<int32_t>((300000 + second) * 1000));   // GPS time of week, ms
    putBe32(data + 14, static_cast<int32_t>(std::lround(lat * 0xB60B60)));
    putBe32(data + 18, static_cast<int32_t>(std::lround(lon * 0xB60B60)));
    putBe32(data + 22, static_cast<int32_t>(std::lround(altMetres * 1000)));
    data[30] = 9;                                                          // satellites
    data[32] = 0x09; data[33] = 0x2C;                                      // GPS week 2348
    data[93] = 2; data[95] = yearMonth; data[96] = serialLow; data[97] = 0x12;  // serial

    uint16_t crc = 0;
    for (size_t i = 0; i < 99; ++i) { crc = m10CrcStep(crc, data[i]); }
    data[99] = static_cast<uint8_t>(crc >> 8);
    data[100] = static_cast<uint8_t>(crc);

    std::vector<uint8_t> line(202, 0);
    size_t bit = 0;
    for (uint8_t byte : data) {
        for (int i = 7; i >= 0; --i) {
            const int d = (byte >> i) & 1;
            const int a = static_cast<int>(bit / 2) & 1;      // a clock that toggles every data bit
            const int pair[2] = {a, a ^ d};
            for (int p : pair) {
                if (p) { line[bit / 8] |= static_cast<uint8_t>(0x80 >> (bit % 8)); }
                ++bit;
            }
        }
    }
    return line;
}

struct Run {
    std::vector<std::pair<CapturedFrame, DecodeResult>> results;
    std::vector<ChannelStatus> lastChannels;
    std::vector<float> lastSpectrum;
    unsigned spectra = 0;
};

Run receive(Receiver::Settings settings, const std::vector<std::complex<float>>& iq) {
    Run run;
    Receiver receiver(
        std::move(settings),
        [&](const CapturedFrame& f, const DecodeResult& r) { run.results.emplace_back(f, r); },
        [&](const std::vector<float>& db, const std::vector<ChannelStatus>& channels) {
            run.lastSpectrum = db;
            run.lastChannels = channels;
            ++run.spectra;
        });

    const std::vector<uint8_t> u8 = toU8(iq);
    for (size_t off = 0; off < u8.size(); off += 262144) {
        receiver.pushU8(u8.data() + off, std::min<size_t>(262144, u8.size() - off));
    }
    run.lastChannels = receiver.channels();
    return run;
}

std::vector<std::complex<float>> noise(double seconds, float sigma, unsigned seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<float> gauss(0.0f, sigma);
    std::vector<std::complex<float>> iq(static_cast<size_t>(SAMPLE_RATE * seconds));
    for (auto& s : iq) { s = {gauss(rng), gauss(rng)}; }
    return iq;
}

// Sondes on the air at fixed absolute frequencies, rendered for whatever
// centre the receiver is tuned to: what a band sweep sees. Each sends one
// M10 frame per second and an unmodulated carrier in between.
struct Air {
    struct Sonde {
        uint32_t frequencyHz;
        uint8_t serialLow;
        float amplitude;
        double phase = 0.0;
    };
    // 2.0.17.007: an unmodulated spur that hops by stepHz every periodS
    // seconds through `steps` positions (a PC/USB clock near the dongle).
    struct Spur {
        uint32_t frequencyHz;
        float amplitude;
        uint32_t stepHz = 0;
        double periodS = 1.0;
        unsigned steps = 1;
        double phase = 0.0;
    };
    double rate;
    std::vector<Sonde> sondes;
    std::vector<Spur> spurs = {};
    std::mt19937 rng{11};
    std::normal_distribution<float> gauss{0.0f, 0.05f};
    uint64_t sample = 0;
    std::map<std::pair<size_t, unsigned>, std::vector<int>> frameBits;

    const std::vector<int>& bits(size_t sonde, unsigned second) {
        auto key = std::make_pair(sonde, second);
        auto it = frameBits.find(key);
        if (it != frameBits.end()) { return it->second; }
        std::vector<int> b;
        for (int i = 0; i < 80; ++i) { b.push_back(i & 1); }
        for (uint8_t x : profileFor(Family::M10M20).syncWord) { for (int i = 7; i >= 0; --i) { b.push_back((x >> i) & 1); } }
        for (uint8_t x : m10Frame(50.0 + sonde, 10.0, 1000.0 + second, second, sondes[sonde].serialLow)) {
            for (int i = 7; i >= 0; --i) { b.push_back((x >> i) & 1); }
        }
        if (frameBits.size() > 64) { frameBits.clear(); }
        return frameBits[key] = b;
    }

    void render(std::vector<std::complex<float>>& block, uint32_t centerHz) {
        const Profile& m10 = profileFor(Family::M10M20);
        for (auto& s : block) { s = {gauss(rng), gauss(rng)}; }
        for (size_t k = 0; k < sondes.size(); ++k) {
            Sonde& sd = sondes[k];
            const double offset = static_cast<double>(sd.frequencyHz) - centerHz + 700.0;
            if (std::fabs(offset) > rate * 0.5) { continue; }   // the SDR's anti-alias filter
            for (size_t n = 0; n < block.size(); ++n) {
                const double t = static_cast<double>(sample + n) / rate;
                const unsigned second = static_cast<unsigned>(t);
                const double within = t - second - 0.1;
                double dev = 0.0;
                if (within >= 0.0) {
                    const auto& b = bits(k, second);
                    const size_t bit = static_cast<size_t>(within * m10.bitRate);
                    if (bit < b.size()) { dev = b[bit] ? m10.deviationHz : -static_cast<double>(m10.deviationHz); }
                }
                sd.phase = std::fmod(sd.phase + 2.0 * M_PI * (offset + dev) / rate, 2.0 * M_PI);
                block[n] += std::polar(sd.amplitude, static_cast<float>(sd.phase));
            }
        }
        for (Spur& sp : spurs) {
            const double t0 = static_cast<double>(sample) / rate;
            const unsigned pos = static_cast<unsigned>(t0 / sp.periodS) % sp.steps;
            const double offset = static_cast<double>(sp.frequencyHz) + double(pos) * sp.stepHz - centerHz;
            if (std::fabs(offset) > rate * 0.5) { continue; }
            const double inc = 2.0 * M_PI * offset / rate;
            for (auto& v : block) {
                sp.phase = std::fmod(sp.phase + inc, 2.0 * M_PI);
                v += std::polar(sp.amplitude, static_cast<float>(sp.phase));
            }
        }
        sample += block.size();
    }
};

}  // namespace

std::string cu8Path;   // --write-cu8 <path>: also save the band-scan scenario

int main(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i) {
        if (std::strcmp(argv[i], "--write-cu8") == 0) { cu8Path = argv[i + 1]; }
    }

    // M10 on a pinned channel: position, serial and type come out.
    {
        std::printf("M10 on a pinned channel\n");
        auto iq = noise(4.2, 0.05f, 1);
        for (unsigned s = 0; s < 4; ++s) {
            addBurst(iq, static_cast<size_t>(SAMPLE_RATE * (0.2 + s)), profileFor(Family::M10M20), 403500000,
                     false, m10Frame(51.0504, 13.7373, 1234.5, s), 0.5);
        }
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        settings.pinned = {403500000};
        settings.autoScan = false;
        Run run = receive(settings, iq);

        int valid = 0;
        const SondeTelemetry* t = nullptr;
        for (const auto& [frame, result] : run.results) {
            if (result.status == DecodeStatus::Valid) { ++valid; t = &result.telemetry; }
        }
        // 2.0.17.001: the first frame only starts the serial confirmation.
        check(valid == 3, "three of four M10 frames decoded (first confirms the serial), got " + std::to_string(valid));
        if (t != nullptr) {
            std::printf("    %s %s %.5f %.5f %.1f m, %u sats, frame %u of this sonde\n", sondeTypeName(t->type),
                        t->serial, t->latitude, t->longitude, t->altitudeMetres, t->satellites, t->receivedFrames);
            check(t->type == SondeType::M10, "type M10");
            check(std::strcmp(t->serial, "901-2-04660") == 0, std::string("serial 901-2-04660, got ") + t->serial);
            check(std::fabs(t->latitude - 51.0504) < 1e-5 && std::fabs(t->longitude - 13.7373) < 1e-5, "position");
            check(std::fabs(t->altitudeMetres - 1234.5) < 0.01, "altitude");
            check(t->receivedFrames == 3, "frames counted per serial");
        }
        check(run.spectra >= 5, "spectrum delivered twice a second");
    }

    // 2.0.17.001: M10 serial validation and confirmation (invalid serials
    // reached OpenWX and SondeHub from an M10 gateway).
    {
        std::printf("M10 serial validation and confirmation\n");
        auto run = [](M10M20Decoder& d, const std::vector<uint8_t>& line) { return d.decode(line.data(), line.size(), -80); };
        check(m10SerialValid("506-2-14816") && m10SerialValid("901-2-04660"), "printed serials valid");
        check(!m10SerialValid("513-2-14816") && !m10SerialValid("500-2-14816") && !m10SerialValid("A06-2-14816") &&
                  !m10SerialValid("506-:-14816") && !m10SerialValid("506-2-1481"), "impossible serials invalid");

        M10M20Decoder d;
        DecodeResult r = run(d, m10Frame(48.8, 2.3, 5000.0, 0));
        check(r.status == DecodeStatus::SerialNotResolved && r.telemetry.serial[0] == '\0',
              "first frame: serial not yet reported");
        r = run(d, m10Frame(48.8, 2.3, 5005.0, 1));
        check(r.status == DecodeStatus::Valid && std::strcmp(r.telemetry.serial, "901-2-04660") == 0,
              std::string("second frame confirms 901-2-04660, got ") + r.telemetry.serial);
        r = run(d, m10Frame(48.8, 2.3, 5010.0, 2, 0x77));
        check(r.status == DecodeStatus::SerialNotResolved, "one frame with another serial is not reported");
        r = run(d, m10Frame(48.8, 2.3, 5015.0, 3));
        check(r.status == DecodeStatus::Valid && std::strcmp(r.telemetry.serial, "901-2-04660") == 0,
              "confirmed serial goes on");
        r = run(d, m10Frame(48.8, 2.3, 100.0, 4, 0x77));
        DecodeResult r2 = run(d, m10Frame(48.8, 2.3, 100.0, 5, 0x77));
        check(r.status == DecodeStatus::SerialNotResolved && r2.status == DecodeStatus::Valid &&
                  std::strcmp(r2.telemetry.serial, "901-2-04727") == 0,
              std::string("a new sonde on the frequency is confirmed after two frames, got ") + r2.telemetry.serial);

        M10M20Decoder bad;
        int reported = 0;
        for (unsigned s = 0; s < 5; ++s) {
            reported += decodeStatusIsValid(run(bad, m10Frame(48.8, 2.3, 5000.0, s, 0x34, 0x9D)).status);  // month 13
            reported += decodeStatusIsValid(run(bad, m10Frame(48.8, 2.3, 5000.0, s, 0x34, 0xB1)).status);  // year B
        }
        check(reported == 0, "CRC-good frames with an impossible serial never come out");

        M10M20Decoder jump;
        run(jump, m10Frame(48.8, 2.3, 5000.0, 0));
        r = run(jump, m10Frame(48.8, 2.3, 5000.0, 4000));
        check(r.status == DecodeStatus::SerialNotResolved, "same serial but GPS time 4000 s later does not confirm");
    }

    // Reported frequencies: band and 10 kHz raster, odd/even digit by family.
    {
        std::printf("Sonde frequency raster\n");
        check(sondeRasterHz(403110400.0, Family::DFM) == 403110000, "403.1104 DFM -> 403.110");
        check(sondeRasterHz(403114500.0, Family::DFM) == 403110000, "403.1145 DFM -> 403.110 (odd digit)");
        check(sondeRasterHz(403115500.0, Family::RS41) == 403110000, "403.1155 RS41 -> 403.110 (odd digit)");
        check(sondeRasterHz(401005000.0, Family::M10M20) == 401000000, "401.005 M10 -> 401.000 (even digit)");
        check(sondeRasterHz(401015000.0, Family::M10M20) == 401020000, "401.015 M10 -> 401.020 (even digit)");
        check(sondeRasterHz(403902000.0, Family::RS41) == 403900000, "403.902 RS41 -> 403.900 (De Bilt, nearest)");
        check(sondeBandValid(400010000) && sondeBandValid(405990000), "400.010 and 405.990 valid");
        check(!sondeBandValid(400000000) && !sondeBandValid(406000000), "400.000 and 406.000 invalid");
    }

    // A strong M10 heard on two channels (F5MVO saw 15 kHz on 2.0.5): the
    // same frame must come out once only.
    {
        std::printf("Strong M10 heard on two channels\n");
        auto iq = noise(5.2, 0.05f, 7);
        for (unsigned s = 0; s < 5; ++s) {
            addBurst(iq, static_cast<size_t>(SAMPLE_RATE * (0.2 + s)), profileFor(Family::M10M20), 403500000,
                     false, m10Frame(48.7765, 2.2760, 8824.0, s), 0.5);
        }
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        settings.pinned = {403500000, 403508000};
        settings.autoScan = false;
        Run run = receive(settings, iq);

        std::map<uint32_t, int> perChannel;
        for (const auto& [frame, result] : run.results) {
            if (result.status == DecodeStatus::Valid) { ++perChannel[frame.frequencyHz]; }
        }
        for (const auto& [f, n] : perChannel) { std::printf("    %.3f MHz: %d frame(s)\n", f / 1e6, n); }
        bool raster = !run.results.empty();
        for (const auto& [frame, result] : run.results) {
            if (result.status == DecodeStatus::Valid) { raster &= frame.sondeHz == 403500000; }
        }
        check(raster, "reported on the raster as 403.500 MHz");
        check(perChannel.size() == 1, "frames from one channel only");
        check(perChannel.count(403500000) && perChannel[403500000] >= 4, "the first channel keeps the sonde");
    }

    // Same, but the sonde sits on the second channel: the centred channel
    // wins, whichever decoded first, and reports 403.510 on the raster.
    {
        std::printf("Strong M10 between two channels, centred on the second\n");
        auto iq = noise(5.2, 0.05f, 9);
        for (unsigned s = 0; s < 5; ++s) {
            addBurst(iq, static_cast<size_t>(SAMPLE_RATE * (0.2 + s)), profileFor(Family::M10M20), 403508000,
                     false, m10Frame(48.7765, 2.2760, 8824.0, s), 0.5);
        }
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        settings.pinned = {403500000, 403508000};
        settings.autoScan = false;
        Run run = receive(settings, iq);

        std::map<uint32_t, int> perChannel;
        bool raster = !run.results.empty();
        for (const auto& [frame, result] : run.results) {
            if (result.status != DecodeStatus::Valid) { continue; }
            ++perChannel[frame.frequencyHz];
            raster &= frame.sondeHz == 403510000;
        }
        for (const auto& [f, n] : perChannel) { std::printf("    %.3f MHz: %d frame(s)\n", f / 1e6, n); }
        check(perChannel.size() == 1 && perChannel.count(403508000), "only the centred channel reports");
        check(raster, "reported as 403.510 MHz");
    }

    // The band scan finds an M10 nobody configured, and decodes it.
    {
        std::printf("Band scan opens a channel on an unconfigured M10\n");
        auto iq = noise(5.2, 0.05f, 2);
        for (unsigned s = 0; s < 5; ++s) {
            // A real M10 sends a frame every second; between frames its
            // carrier stays on, which is what the scan sees.
            addBurst(iq, static_cast<size_t>(SAMPLE_RATE * (0.1 + s)), profileFor(Family::M10M20), 402800000,
                     false, m10Frame(50.9, 13.3, 8000.0 + s * 5, s), 0.5);
            Profile carrier = profileFor(Family::M10M20);
            carrier.syncWord.clear();
            addBurst(iq, static_cast<size_t>(SAMPLE_RATE * (0.1 + s) + 460000), carrier,
                     402800000, false, std::vector<uint8_t>(800, 0x55), 0.5);
        }
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        Run run = receive(settings, iq);

        if (!cu8Path.empty()) {
            // For replaying through the app's own path (NativeReceiver).
            const std::vector<uint8_t> u8 = toU8(iq);
            FILE* f = std::fopen(cu8Path.c_str(), "wb");
            if (f != nullptr) {
                std::fwrite(u8.data(), 1, u8.size(), f);
                std::fclose(f);
                std::printf("    wrote %s (%zu bytes, %.0f Hz centre)\n", cu8Path.c_str(), u8.size(), double(CENTER_HZ));
            }
        }

        int valid = 0;
        for (const auto& [frame, result] : run.results) {
            valid += result.status == DecodeStatus::Valid && frame.frequencyHz == 402800000;
        }
        bool open = false;
        for (const ChannelStatus& c : run.lastChannels) {
            std::printf("    channel %.3f MHz %s, %u frames, %u decoded, %.1f dBFS, %s\n", c.frequencyHz / 1e6,
                        c.pinned ? "pinned" : "scan", c.frames, c.decoded, c.powerDb, c.serial.c_str());
            open |= c.frequencyHz == 402800000;
        }
        check(open, "channel opened at 402.800 MHz");
        check(valid >= 3, "M10 frames decoded after the scan found it, got " + std::to_string(valid));
        check(run.lastChannels.size() <= 2, "no channels opened on noise");
    }

    // DFM in both polarities reaches the decoder with the right variant.
    {
        std::printf("DFM, both polarities\n");
        auto iq = noise(1.6, 0.05f, 3);
        // All-zero Hamming codewords: 0xFF frame bytes before the decoder's
        // inversion, each data bit sent as the pair (bit, !bit).
        const std::vector<uint8_t> manchester(66, 0xAA);
        addBurst(iq, static_cast<size_t>(SAMPLE_RATE * 0.2), profileFor(Family::DFM), 402300000, false, manchester, 0.5);
        addBurst(iq, static_cast<size_t>(SAMPLE_RATE * 0.25), profileFor(Family::DFM), 404100000, true, manchester, 0.5);
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        settings.pinned = {402300000, 404100000};
        settings.autoScan = false;
        Run run = receive(settings, iq);

        int normal = -1, inverted = -1;
        for (const auto& [frame, result] : run.results) {
            if (frame.family != Family::DFM) { continue; }
            const int status = static_cast<int>(result.status);
            (frame.frequencyHz == 402300000 ? normal : inverted) = frame.variant * 100 + status;
            std::printf("    %.3f MHz variant %u: %s\n", frame.frequencyHz / 1e6, frame.variant,
                        decodeStatusText(result.status));
        }
        const int expected = static_cast<int>(DecodeStatus::SerialNotResolved);
        check(normal == expected, "DFM-06/17 polarity: frame good, serial not yet resolved");
        check(inverted == 100 + expected, "DFM-09 polarity: variant 1, frame good");
    }

    // Noise alone: frames the sync stage lets through must not decode.
    {
        std::printf("Noise only, four pinned channels, all families\n");
        auto iq = noise(4.0, 0.2f, 4);
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        settings.pinned = {402500000, 403000000, 403700000, 404000000};
        Run run = receive(settings, iq);
        int good = 0;
        for (const auto& [frame, result] : run.results) { good += decodeStatusIsValid(result.status); }
        std::printf("    %zu sync false alarm(s), %d decoded\n", run.results.size(), good);
        check(good == 0, "nothing decodes from noise");
        check(run.lastChannels.size() == 4, "the scan opens nothing on noise");
    }

    // A steady carrier that never decodes (a spur): its cooldown has to grow.
    {
        std::printf("Dead carrier: back-off grows, a stronger signal gets through\n");
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        settings.idleSeconds = 1.0;
        settings.cooldownSeconds = 1.0;
        settings.maxCooldownSeconds = 8.0;
        unsigned opens = 0;
        bool wasOpen = false;
        Receiver receiver(settings, nullptr,
            [&](const std::vector<float>&, const std::vector<ChannelStatus>& channels) {
                const bool open = !channels.empty();
                opens += open && !wasOpen;
                wasOpen = open;
            });
        std::mt19937 rng(7);
        std::normal_distribution<float> gauss(0.0f, 0.05f);
        const double offset = 2.0 * M_PI * (403300000.0 - CENTER_HZ) / SAMPLE_RATE;
        std::vector<std::complex<float>> block(240000);
        size_t n = 0;
        auto run = [&](double seconds, float amplitude) {
            for (double t = 0; t < seconds; t += 0.1) {
                for (auto& s : block) {
                    s = std::complex<float>(gauss(rng), gauss(rng)) +
                        std::polar(amplitude, static_cast<float>(std::fmod(offset * n++, 2.0 * M_PI)));
                }
                receiver.pushIq(block.data(), block.size());
            }
        };
        run(30.0, 0.05f);
        std::printf("    opened %u time(s) in 30 s\n", opens);
        // Without back-off: every 2 s (15). With it the gaps grow 1, 2, 4, 8 s -> 5.
        check(opens >= 4 && opens <= 8, "dead carrier reopened with growing gaps, got " + std::to_string(opens));
        while (wasOpen) { run(0.1, 0.05f); }   // closed again, back-off running
        const unsigned before = opens;
        run(0.5, 0.05f);
        check(opens == before, "the same carrier stays closed during its back-off");
        run(1.0, 0.5f);   // +20 dB: a sonde arriving on that frequency
        check(opens > before, "a clearly stronger carrier opens at once");
    }

    // 2.0.18.006: a carrier with no frame gets probeTries full looks at the
    // base cooldown before its back-off doubles.
    {
        std::printf("Dead carrier: 3 probes before the back-off doubles\n");
        unsigned opensFor[2] = {0, 0};
        const unsigned tries[2] = {1, 3};
        for (int k = 0; k < 2; ++k) {
            Receiver::Settings settings;
            settings.centerHz = CENTER_HZ;
            settings.idleSeconds = 1.0;
            settings.cooldownSeconds = 2.0;
            settings.maxCooldownSeconds = 64.0;
            settings.probeTries = tries[k];
            unsigned opens = 0;
            bool wasOpen = false;
            Receiver receiver(settings, nullptr,
                [&](const std::vector<float>&, const std::vector<ChannelStatus>& channels) {
                    const bool open = !channels.empty();
                    opens += open && !wasOpen;
                    wasOpen = open;
                });
            std::mt19937 rng(7);
            std::normal_distribution<float> gauss(0.0f, 0.05f);
            const double offset = 2.0 * M_PI * (403300000.0 - CENTER_HZ) / SAMPLE_RATE;
            std::vector<std::complex<float>> block(240000);
            size_t n = 0;
            for (double t = 0; t < 20.0; t += 0.1) {
                for (auto& s : block) {
                    s = std::complex<float>(gauss(rng), gauss(rng)) +
                        std::polar(0.05f, static_cast<float>(std::fmod(offset * n++, 2.0 * M_PI)));
                }
                receiver.pushIq(block.data(), block.size());
            }
            opensFor[k] = opens;
        }
        // 1 s open + 2 s cooldown: tries 1 -> gaps 2, 4, 8 (4 opens in 20 s);
        // tries 3 -> 2, 2, 2, 4, 8 (5-6 opens).
        std::printf("    opened %u x with 1 probe, %u x with 3 probes in 20 s\n", opensFor[0], opensFor[1]);
        check(opensFor[1] > opensFor[0], "3 probes: more looks before the back-off grows");
        check(opensFor[1] <= opensFor[0] + 3, "3 probes: the back-off still grows after them");
    }

    // 2.0.18.006: a decoded sonde in another sweep segment is kept for
    // sondeKeepSeconds (not only holdSeconds) and then forgotten; its
    // frequency stays a learned channel.
    {
        std::printf("Band sweep keeps a silent sonde for sondeKeepSeconds\n");
        Air air{SAMPLE_RATE, {{405300000, 0x52, 0.3f}}};
        Air silent{SAMPLE_RATE, {}};
        Receiver::Settings settings;
        settings.centerHz = 405300000;
        settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE);
        settings.sweepHoldSeconds = 4.0;
        settings.holdSeconds = 10.0;
        settings.sondeKeepSeconds = 30.0;
        settings.threads = 4;
        int frames = 0;
        Receiver receiver(
            settings,
            [&](const CapturedFrame&, const DecodeResult& r) { frames += r.status == DecodeStatus::Valid; },
            nullptr);
        uint32_t center = receiver.centerHz();
        receiver.setRetuneSink([&](uint32_t c) { center = c; });
        std::vector<std::complex<float>> block(240000);
        auto run = [&](Air& a, double seconds) {
            for (double t = 0; t < seconds; t += 0.1) { a.render(block, center); receiver.pushIq(block.data(), block.size()); }
        };
        auto kept = [&] {
            double since = -1.0;
            for (const ChannelStatus& c : receiver.channels()) {
                if (!c.serial.empty() && std::llabs(static_cast<int64_t>(c.sondeHz) - 405300000) < 10000) { since = c.secondsSinceDecode; }
            }
            return since;
        };
        run(air, 15.0);
        const int decoded = frames;
        run(silent, 20.0);
        const double at20 = kept();
        run(silent, 25.0);
        const double at45 = kept();
        std::printf("    %d frames, after 20 s silence kept (%.0f s since the last frame), after 45 s %s\n",
                    decoded, at20, at45 < 0 ? "forgotten" : "still kept");
        check(decoded >= 3, "the sonde decoded first, got " + std::to_string(decoded));
        check(at20 > settings.holdSeconds, "kept beyond holdSeconds while the sweep is elsewhere");
        check(at45 < 0, "forgotten after sondeKeepSeconds");
    }

    // Channel rates for the Airspy's sample rates (not multiples of 96 kHz).
    {
        std::printf("Channel rate per SDR sample rate\n");
        check(Channel::channelRateFor(2400000.0) == 96000.0, "2.4 Msps -> 96 kHz");
        const double rates[] = {2500000.0, 3000000.0, 6000000.0, 10000000.0};
        for (double r : rates) {
            const double c = Channel::channelRateFor(r);
            std::printf("    %.1f Msps -> %.1f Hz\n", r / 1e6, c);
            check(c >= 96000.0 && c <= 120000.0, "Airspy rate " + std::to_string(static_cast<int>(r)) + " supported");
        }
        const auto seg = sweepSegments(400000000, 406000000, 2400000.0);
        std::printf("    sweep 2.4 Msps:");
        for (uint32_t s : seg) { std::printf(" %.3f", s / 1e6); }
        std::printf(" MHz\n");
        check(seg.size() == 4, "400-406 MHz in four RTL-SDR segments");
        bool covered = true;
        double worst = 0.0;
        for (uint32_t f = 400010000; f <= 405990000; f += 10000) {
            // The nearest midpoint takes it; one of the two shifts must see
            // it away from DC, and both well inside the window.
            uint32_t m = seg.front();
            for (uint32_t s : seg) { if (std::fabs(double(s) - f) < std::fabs(double(m) - f)) { m = s; } }
            bool any = false;
            for (int64_t shift : {-20000LL, 20000LL}) {
                const double off = std::fabs(static_cast<double>(f) - (static_cast<double>(m) + shift));
                worst = std::max(worst, off);
                any |= off >= 8000.0;
            }
            covered &= any;
        }
        std::printf("    furthest from the centre: %.0f kHz\n", worst / 1e3);
        check(covered && worst <= 2400000.0 * 0.35, "every raster channel 400.01-405.99 inside +-0.84 MHz, away from DC");
        check(sweepSegments(400000000, 406000000, 10000000.0).size() == 1, "10 Msps covers the band without moving");
        check(sweepSegments(400000000, 406000000, 3000000.0).size() == 4, "3 Msps sweeps in four segments");
        check(sweepSegments(400000000, 406000000, 6000000.0).size() == 2, "6 Msps sweeps in two segments");
    }

    // Band sweep with one RTL-SDR: sondes in the lowest and the highest
    // segment, the receiver starting in the empty middle one.
    {
        std::printf("Band sweep 400-406 MHz with one SDR\n");
        Air air{SAMPLE_RATE, {{401500000, 0x31, 0.3f}, {405300000, 0x52, 0.3f}}};
        Receiver::Settings settings;
        settings.centerHz = 403000000;
        settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE);
        settings.sweepHoldSeconds = 8.0;
        settings.threads = 4;
        std::map<std::string, int> perSerial;
        std::map<std::string, uint32_t> freqOf;
        Receiver receiver(
            settings,
            [&](const CapturedFrame& f, const DecodeResult& r) {
                if (r.status == DecodeStatus::Valid) { ++perSerial[r.telemetry.serial]; freqOf[r.telemetry.serial] = f.sondeHz; }
            },
            nullptr);
        std::vector<uint32_t> tunes;
        uint32_t center = receiver.centerHz();
        receiver.setRetuneSink([&](uint32_t c) { center = c; tunes.push_back(c); });
        std::vector<std::complex<float>> block(240000);
        bool parkedSeen = false;
        for (double t = 0; t < 45.0; t += 0.1) {
            air.render(block, center);
            receiver.pushIq(block.data(), block.size());
            for (const ChannelStatus& c : receiver.channels()) { parkedSeen |= c.parked && c.secondsSinceDecode >= 0; }
        }
        std::printf("    %zu retunes, first centres:", tunes.size());
        for (size_t i = 0; i < std::min<size_t>(6, tunes.size()); ++i) { std::printf(" %.3f", tunes[i] / 1e6); }
        std::printf("\n");
        for (const auto& [s, n] : perSerial) { std::printf("    %s: %d frames at %.3f MHz\n", s.c_str(), n, freqOf[s] / 1e6); }
        check(receiver.sweeping() && receiver.sweepSegmentCount() == 4, "four segments");
        check(perSerial.size() == 2, "both sondes decoded, got " + std::to_string(perSerial.size()));
        bool rasterOk = true;
        for (const auto& [s, f] : freqOf) { rasterOk &= f == 401500000 || f == 405300000; }
        check(rasterOk, "reported on their raster frequencies");
        int least = 1 << 30;
        for (const auto& [s, n] : perSerial) { least = std::min(least, n); }
        check(perSerial.size() == 2 && least >= 10, "each sonde decoded repeatedly while sharing the SDR");
        check(parkedSeen, "a sonde in another segment stays listed (parked)");
        check(tunes.size() >= 4, "the receiver moves between segments");
    }

    // 2.0.17.001 landing lock: a sonde coming down near the station keeps
    // the sweeping SDR on its segment until the lock is lifted.
    {
        std::printf("Band sweep landing lock\n");
        Air air{SAMPLE_RATE, {{401500000, 0x31, 0.3f}, {405300000, 0x52, 0.3f}}};
        Receiver::Settings settings;
        settings.centerHz = 403000000;
        settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE);
        settings.sweepHoldSeconds = 8.0;
        settings.threads = 4;
        std::map<std::string, int> perSerial;
        Receiver receiver(
            settings,
            [&](const CapturedFrame&, const DecodeResult& r) {
                if (r.status == DecodeStatus::Valid) { ++perSerial[r.telemetry.serial]; }
            },
            nullptr);
        uint32_t center = receiver.centerHz();
        size_t tunes = 0;
        receiver.setRetuneSink([&](uint32_t c) { center = c; ++tunes; });
        std::vector<std::complex<float>> block(240000);
        double t = 0;
        auto runFor = [&](double seconds) {
            for (const double end = t + seconds; t < end; t += 0.1) {
                air.render(block, center);
                receiver.pushIq(block.data(), block.size());
            }
        };
        receiver.setSweepLock({405300000});      // in the last segment: the sweep goes there
        runFor(1.0);
        const uint32_t lockedCenter = center;
        const size_t tunesAtLock = tunes;
        perSerial.clear();
        runFor(40.0);
        std::printf("    locked at %.3f MHz, %zu retunes while locked, frames:", lockedCenter / 1e6, tunes - tunesAtLock);
        for (const auto& [s, n] : perSerial) { std::printf(" %s %d", s.c_str(), n); }
        std::printf("\n");
        check(std::llabs(static_cast<int64_t>(lockedCenter) - 405255000) < 50000, "tuned to the locked sonde's segment");
        check(tunes == tunesAtLock, "no retune while locked (hold 8 s, 40 s run)");
        int locked = 0, other = 0;
        for (const auto& [s, n] : perSerial) { (s.find("04657") != std::string::npos ? other : locked) += n; }
        check(locked >= 35, "locked sonde decoded almost every second, got " + std::to_string(locked));
        receiver.setSweepLock({});
        runFor(25.0);
        check(tunes > tunesAtLock, "the sweep resumes after the lock is lifted");
    }

    // 2.0.18.005 sweep focus (band_sweep mode dynamic / ai), time scaled:
    // 20 s on the focus centre, 10 s sweep. One sonde inside the focus
    // window, one outside that only the sweep phase finds; the focus phase
    // must then keep visiting it, and the inside sonde must get more frames
    // than with the fixed sweep.
    {
        std::printf("Band sweep focus (dynamic) vs fixed\n");
        auto runMode = [&](bool focus, std::map<std::string, int>& perSerial, std::vector<uint32_t>& tunes,
                           bool& focusSeen, bool& sweepSeen, uint32_t& firstCenter) {
            Air air{SAMPLE_RATE, {{403300000, 0x41, 0.3f}, {405300000, 0x52, 0.3f}}};
            Receiver::Settings settings;
            settings.centerHz = 403005000;
            settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE);
            settings.sweepHoldSeconds = 8.0;
            settings.threads = 4;
            if (focus) {
                settings.focusCenters = {403005000};
                settings.focusSeconds = 20.0;
                settings.focusSweepSeconds = 10.0;
            }
            settings.centerHz = sweepStartHz(settings);
            Receiver receiver(
                settings,
                [&](const CapturedFrame&, const DecodeResult& r) {
                    if (r.status == DecodeStatus::Valid) { ++perSerial[r.telemetry.serial]; }
                },
                nullptr);
            uint32_t center = receiver.centerHz();
            firstCenter = center;
            receiver.setRetuneSink([&](uint32_t c) { center = c; tunes.push_back(c); });
            std::vector<std::complex<float>> block(240000);
            for (double t = 0; t < 120.0; t += 0.1) {
                air.render(block, center);
                receiver.pushIq(block.data(), block.size());
                focusSeen |= receiver.focusPhase() && receiver.focusCore().second > 0;
                sweepSeen |= receiver.focusScheduled() && !receiver.focusPhase();
            }
        };
        std::map<std::string, int> fixedFrames, focusFrames;
        std::vector<uint32_t> fixedTunes, focusTunes;
        bool f1 = false, s1 = false, f2 = false, s2 = false;
        uint32_t start1 = 0, start2 = 0;
        runMode(false, fixedFrames, fixedTunes, f1, s1, start1);
        runMode(true, focusFrames, focusTunes, f2, s2, start2);
        std::printf("    fixed: %zu retunes,", fixedTunes.size());
        for (const auto& [s, n] : fixedFrames) { std::printf(" %s %d", s.c_str(), n); }
        std::printf("\n    focus: %zu retunes,", focusTunes.size());
        for (const auto& [s, n] : focusFrames) { std::printf(" %s %d", s.c_str(), n); }
        std::printf("\n");
        check(start2 == 403005000, "focus mode starts on the focus centre");
        check(f2 && s2, "focus and sweep phases both run");
        check(focusFrames.size() == 2, "both sondes decoded in focus mode, got " + std::to_string(focusFrames.size()));
        int inside = 0, insideFixed = 0, outside = 0;
        const std::string inSerial = [&] {
            // the serial of the sonde at 403.3 MHz: decoded with the SDR on 403.005 at once
            std::map<std::string, int> early;
            Air air{SAMPLE_RATE, {{403300000, 0x41, 0.3f}}};
            Receiver::Settings st;
            st.centerHz = 403005000;
            st.threads = 4;
            Receiver r(st, [&](const CapturedFrame&, const DecodeResult& d) {
                if (d.status == DecodeStatus::Valid) { ++early[d.telemetry.serial]; } }, nullptr);
            std::vector<std::complex<float>> block(240000);
            for (double t = 0; t < 6.0; t += 0.1) { air.render(block, 403005000); r.pushIq(block.data(), block.size()); }
            return early.empty() ? std::string() : early.begin()->first;
        }();
        for (const auto& [s, n] : focusFrames) { (s == inSerial ? inside : outside) += n; }
        for (const auto& [s, n] : fixedFrames) { if (s == inSerial) { insideFixed += n; } }
        std::printf("    sonde 403.300 (%s): fixed %d, focus %d frames; 405.300 focus %d\n",
                    inSerial.c_str(), insideFixed, inside, outside);
        check(!inSerial.empty() && inside > insideFixed, "focus sonde gets more frames than with the fixed sweep");
        check(inside >= 60, "focus sonde decoded at least half the time while sharing it (>= 60 of 120)");
        check(outside >= 15, "the sonde found by the sweep phase keeps being visited, got " + std::to_string(outside));
    }

    // 2.0.18.005 the usual case of mode dynamic: the launch site's sonde
    // in the focus window, nothing else on the air.
    {
        std::printf("Band sweep focus, one sonde in the focus window\n");
        for (int focus = 0; focus < 2; ++focus) {
            Air air{SAMPLE_RATE, {{403300000, 0x41, 0.3f}}};
            Receiver::Settings settings;
            settings.centerHz = 403005000;
            settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE);
            settings.threads = 4;
            if (focus) {
                settings.focusCenters = {403005000};
                settings.focusSeconds = 40.0;   // 4:1 as 240 s / 60 s
                settings.focusSweepSeconds = 10.0;
            }
            settings.centerHz = sweepStartHz(settings);
            int frames = 0;
            Receiver receiver(settings, [&](const CapturedFrame&, const DecodeResult& r) {
                if (r.status == DecodeStatus::Valid) { ++frames; } }, nullptr);
            uint32_t center = receiver.centerHz();
            receiver.setRetuneSink([&](uint32_t c) { center = c; });
            std::vector<std::complex<float>> block(240000);
            for (double t = 0; t < 120.0; t += 0.1) {
                air.render(block, center);
                receiver.pushIq(block.data(), block.size());
            }
            std::printf("    %s: %d frames in 120 s\n", focus ? "focus" : "fixed", frames);
            if (focus) { check(frames >= 85, "focus: decoded most seconds (>= 85 of 120), got " + std::to_string(frames)); }
        }
    }

    // 2.0.18.005 learned channels (mode ai): a carrier a little under the
    // scan threshold on a learned channel gets a channel (threshold -3 dB),
    // and a carrier there that never decodes is retried every minute
    // instead of backing off up to 30 min. (In this synthetic model an FSK
    // sonde decodes only well above 10 dB, so a plain carrier stands in.)
    {
        std::printf("Weak carrier on a learned channel\n");
        bool shown = false;
        for (float amp : {0.0055f, 0.006f, 0.0065f, 0.007f, 0.0075f}) {
            int opens[2] = {0, 0};
            for (int learned = 0; learned < 2; ++learned) {
                Air air{SAMPLE_RATE, {}, {{402700000, amp}}};
                Receiver::Settings st;
                st.centerHz = 403005000;
                st.threads = 4;
                st.idleSeconds = 5.0;
                st.cooldownSeconds = 10.0;
                if (learned) { st.focusChannels = {402700000}; }
                Receiver r(st, nullptr, nullptr);
                std::vector<std::complex<float>> block(240000);
                bool open = false;
                for (double t = 0; t < 120.0; t += 0.1) {
                    air.render(block, 403005000);
                    r.pushIq(block.data(), block.size());
                    bool now = false;
                    for (const ChannelStatus& c : r.channels()) {
                        now |= std::llabs(static_cast<int64_t>(c.frequencyHz) - 402700000) < 10000;
                    }
                    opens[learned] += now && !open ? 1 : 0;
                    open = now;
                }
            }
            std::printf("    carrier amplitude %.4f: opened %d x at threshold 10 dB, %d x as learned channel\n",
                        amp, opens[0], opens[1]);
            shown |= opens[0] == 0 && opens[1] > 0;
            if (opens[0] >= 2) {
                check(opens[1] > opens[0], "learned channel: no growing back-off (" + std::to_string(opens[1]) +
                                               " vs " + std::to_string(opens[0]) + " opens in 120 s)");
                break;
            }
        }
        check(shown, "a carrier below 10 dB opens a channel on a learned channel only");
    }

    // 2.0.18.005 stdin 'focus' while sweeping (mode ai after its learning
    // time): the plain sweep turns into the schedule, first a sweep phase.
    {
        std::printf("Band sweep focus set at run time\n");
        Air air{SAMPLE_RATE, {{402700000, 0x61, 0.3f}}};
        Receiver::Settings settings;
        settings.centerHz = 403000000;
        settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE);
        settings.threads = 4;
        Receiver receiver(settings, nullptr, nullptr);
        uint32_t center = receiver.centerHz();
        receiver.setRetuneSink([&](uint32_t c) { center = c; });
        std::vector<std::complex<float>> block(240000);
        double t = 0;
        auto runFor = [&](double seconds) {
            for (const double end = t + seconds; t < end; t += 0.1) {
                air.render(block, center);
                receiver.pushIq(block.data(), block.size());
            }
        };
        runFor(5.0);
        check(!receiver.focusScheduled(), "no schedule before 'focus'");
        receiver.setFocus({402505000}, 20.0, 10.0);
        runFor(1.0);
        check(receiver.focusScheduled() && !receiver.focusPhase(), "schedule starts with a sweep phase");
        runFor(12.0);
        check(receiver.focusPhase() && center == 402505000, "then the learned focus centre, at " + std::to_string(center));
        const auto core = receiver.focusCore();
        check(core.first < 402700000 && core.second > 402700000, "focus core covers the busy channel");
        receiver.setFocus({}, 20.0, 10.0);
        runFor(40.0);
        check(!receiver.focusScheduled(), "empty 'focus' returns to the fixed sweep at the next phase change");
    }

    // 2.0.16.016: band_min_hz/band_max_hz 400.8-405.9 MHz with the sweep.
    // The first segment's window reaches down to ~400.2 MHz; a sonde at
    // 400.525 must get no channel, the one at 401.500 must decode.
    {
        std::printf("Band sweep 400.8-405.9 MHz: nothing opened below band_min\n");
        Air air{SAMPLE_RATE, {{400525000, 0x21, 0.3f}, {401500000, 0x31, 0.3f}}};
        Receiver::Settings settings;
        settings.centerHz = 401000000;
        settings.sweepSegments = sweepSegments(400800000, 405900000, SAMPLE_RATE);
        settings.bandLowHz = 400800000;
        settings.bandHighHz = 405900000;
        settings.sweepHoldSeconds = 8.0;
        settings.threads = 4;
        std::map<std::string, int> perSerial;
        Receiver receiver(
            settings,
            [&](const CapturedFrame&, const DecodeResult& r) {
                if (r.status == DecodeStatus::Valid) { ++perSerial[r.telemetry.serial]; }
            },
            nullptr);
        uint32_t center = receiver.centerHz();
        receiver.setRetuneSink([&](uint32_t c) { center = c; });
        std::vector<std::complex<float>> block(240000);
        uint32_t lowest = 0xFFFFFFFFu;
        for (double t = 0; t < 30.0; t += 0.1) {
            air.render(block, center);
            receiver.pushIq(block.data(), block.size());
            for (const ChannelStatus& c : receiver.channels()) { lowest = std::min(lowest, c.frequencyHz); }
        }
        std::printf("    lowest channel %.3f MHz, %zu sonde(s) decoded\n", lowest / 1e6, perSerial.size());
        check(lowest >= 400795000, "no channel below 400.800 MHz");
        check(perSerial.size() == 1, "only the in-band sonde decoded");
        check(receiver.inBand(400800000) && !receiver.inBand(400790000) && !receiver.inBand(405910000),
              "inBand() honours 400.800-405.900");
    }

    // 2.0.17.007: local spurs in the other segments, one wandering
    // 401.005-401.055 MHz and a steady one at 403.200 (MG-T580, 2026-11-30).
    // They must not keep the sweep away from the decoding sonde.
    {
        std::printf("Band sweep with wandering local spurs\n");
        Air air{SAMPLE_RATE, {{405300000, 0x52, 0.12f}}};
        air.spurs = {{401005000, 0.2f, 12500, 7.0, 5}, {400655000, 0.2f, 0, 1.0, 1}, {403200000, 0.2f, 0, 1.0, 1}};
        Receiver::Settings settings;
        settings.centerHz = 403000000;
        settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE);
        settings.sweepHoldSeconds = 20.0;
        settings.cooldownSeconds = 60.0;
        settings.threads = 4;
        int frames = 0;
        Receiver receiver(
            settings,
            [&](const CapturedFrame&, const DecodeResult& r) { frames += r.status == DecodeStatus::Valid; },
            nullptr);
        uint32_t center = receiver.centerHz();
        receiver.setRetuneSink([&](uint32_t c) { center = c; });
        std::vector<std::complex<float>> block(240000);
        double onSonde = 0.0, total = 0.0;
        for (double t = 0; t < 240.0; t += 0.1) {
            air.render(block, center);
            receiver.pushIq(block.data(), block.size());
            if (t >= 20.0) {
                total += 0.1;
                onSonde += std::llabs(static_cast<long long>(center) - 405255000LL) < 100000 ? 0.1 : 0.0;
            }
        }
        std::printf("    %d frames of 240 s, %.0f %% of the time on the sonde's segment after 20 s\n",
                    frames, 100.0 * onSonde / total);
        check(frames >= 140, "the sonde keeps most of its frames, got " + std::to_string(frames));
        check(onSonde / total >= 0.65, "the sweep stays mostly on the decoding sonde");
    }

    // A frequency typed in for a manual decode is on the raster, the sonde
    // often is not: an M10 at 401.985 pinned as 402.000 (15 kHz off, more
    // than the AFC follows). The pinned channel has to move onto it.
    for (int sweep = 0; sweep < 2; ++sweep) {
        std::printf("Manual decode 402.000 of an M10 at 401.985%s\n", sweep ? ", band sweep" : "");
        Air air{SAMPLE_RATE, {{401984300, 0x77, 0.3f}}};   // +700 Hz in render()
        Receiver::Settings settings;
        settings.centerHz = 402500000;
        settings.threads = 4;
        settings.autoScan = false;           // only the manual channel
        if (sweep) { settings.sweepSegments = sweepSegments(400000000, 406000000, SAMPLE_RATE); }
        int frames = 0;
        Receiver receiver(
            settings,
            [&](const CapturedFrame&, const DecodeResult& r) { frames += r.status == DecodeStatus::Valid; },
            nullptr);
        uint32_t center = receiver.centerHz();
        receiver.setRetuneSink([&](uint32_t c2) { center = c2; });
        std::vector<std::complex<float>> block(240000);
        for (double t = 0; t < 2.0; t += 0.1) { air.render(block, center); receiver.pushIq(block.data(), block.size()); }
        receiver.setPinned({402000000});
        for (double t = 0; t < 20.0; t += 0.1) { air.render(block, center); receiver.pushIq(block.data(), block.size()); }
        uint32_t pin = 0, at = 0;
        for (const ChannelStatus& ch : receiver.channels()) { if (ch.pinHz) { pin = ch.pinHz; at = ch.frequencyHz; } }
        std::printf("    pin %.3f MHz now on %.3f MHz, %d frames\n", pin / 1e6, at / 1e6, frames);
        check(frames >= 10, "manual channel decodes the sonde 15 kHz off");
        check(pin == 402000000, "still known as the 402.000 pin");
        receiver.setPinned({});
        for (double t = 0; t < 1.0; t += 0.1) { air.render(block, center); receiver.pushIq(block.data(), block.size()); }
        bool gone = true;
        for (const ChannelStatus& ch : receiver.channels()) { gone &= ch.pinHz == 0; }
        check(gone, "removing the pin closes the moved channel");
    }

    // Airspy Mini at 6 Msps: one window, sondes near both edges and the
    // middle, decoded in parallel at the fractional channel rate.
    {
        std::printf("Airspy 6 Msps, 400.5 / 403.3 / 405.6 MHz\n");
        Air air{6000000.0, {{400500000, 0x11, 0.3f}, {403300000, 0x22, 0.3f}, {405600000, 0x33, 0.3f}}};
        Receiver::Settings settings;
        settings.sampleRate = 6000000.0;
        settings.centerHz = 403005000;
        settings.threads = 4;
        std::map<std::string, int> perSerial;
        Receiver receiver(
            settings,
            [&](const CapturedFrame&, const DecodeResult& r) {
                if (r.status == DecodeStatus::Valid) { ++perSerial[r.telemetry.serial]; }
            },
            nullptr);
        std::vector<std::complex<float>> block(600000);
        for (double t = 0; t < 8.0; t += 0.1) {
            air.render(block, settings.centerHz);
            receiver.pushIq(block.data(), block.size());
        }
        for (const auto& [s, n] : perSerial) { std::printf("    %s: %d frames\n", s.c_str(), n); }
        int least = perSerial.size() == 3 ? 1 << 30 : 0;
        for (const auto& [s, n] : perSerial) { least = std::min(least, n); }
        check(perSerial.size() == 3 && least >= 5, "three sondes across 5 MHz decoded");
    }



    // Several SDRs: a sonde another SDR decodes is yielded - its scan channel
    // here closes and is not reopened while the yield stands.
    {
        std::printf("Yield a sonde to another SDR\n");
        auto iq = noise(8.2, 0.05f, 2);
        for (unsigned s = 0; s < 8; ++s) {
            addBurst(iq, static_cast<size_t>(SAMPLE_RATE * (0.1 + s)), profileFor(Family::M10M20), 402800000,
                     false, m10Frame(50.9, 13.3, 8000.0 + s * 5, s), 0.5);
            Profile carrier = profileFor(Family::M10M20);
            carrier.syncWord.clear();
            addBurst(iq, static_cast<size_t>(SAMPLE_RATE * (0.1 + s) + 460000), carrier,
                     402800000, false, std::vector<uint8_t>(800, 0x55), 0.5);
        }
        Receiver::Settings settings;
        settings.centerHz = CENTER_HZ;
        int before = 0, after = 0;
        bool yielded = false;
        std::vector<ChannelStatus> last;
        Receiver receiver(
            std::move(settings),
            [&](const CapturedFrame&, const DecodeResult& r) {
                if (decodeStatusIsValid(r.status)) { ++(yielded ? after : before); }
            },
            [&](const std::vector<float>&, const std::vector<ChannelStatus>& channels) { last = channels; });
        const std::vector<uint8_t> u8 = toU8(iq);
        const size_t half = static_cast<size_t>(SAMPLE_RATE * 4.0) * 2;
        auto feed = [&](size_t from, size_t to) {
            for (size_t off = from; off < to; off += 262144) {
                receiver.pushU8(u8.data() + off, std::min<size_t>(262144, to - off));
            }
        };
        feed(0, half);
        bool openBefore = false;
        for (const ChannelStatus& c : receiver.channels()) { openBefore |= c.frequencyHz == 402800000; }
        receiver.setYielded({402800000});
        yielded = true;
        feed(half, u8.size());
        bool openAfter = false;
        for (const ChannelStatus& c : receiver.channels()) {
            openAfter |= std::llabs(static_cast<int64_t>(c.frequencyHz) - 402800000) < 15000;
        }
        std::printf("    decoded %d before the yield, %d after\n", before, after);
        check(openBefore && before >= 2, "decoded here before the yield");
        check(!openAfter && after == 0, "closed and not reopened after the yield");
    }

    // Overload protection: a desk sonde that overdrives the tuner at a manual
    // gain (strong, sync words, nothing decodes) brings the gain down until it
    // decodes, holds it while the sonde is strong, and returns once it is gone.
    {
        std::printf("Gain guard: strong sonde that does not decode\n");
        const std::vector<int> r820t = {0, 9, 14, 27, 37, 77, 87, 125, 144, 157, 166, 197, 207, 229, 254,
                                        280, 297, 328, 338, 364, 372, 386, 402, 421, 434, 439, 445, 480, 496};
        auto simulate = [&](int configured, bool decodesAtAnyGain, int& lowest, int& last, int& changes,
                            double goneAt) {
            GainPolicy policy(r820t, configured, 60.0);
            int gain = configured;
            uint32_t frames = 0, heard = 0;
            lowest = gain < 0 ? 1000 : gain;
            changes = 0;
            for (double t = 0.0; t < 600.0; t += 1.0) {
                std::vector<GainPolicy::Channel> ch;
                if (t < goneAt) {
                    ++frames;
                    const bool decodes = decodesAtAnyGain || (gain >= 0 && gain <= 330);
                    if (decodes) { ++heard; }
                    ch.push_back({402000000, frames, heard, 41.0f});
                    ch.push_back({402020000, frames / 4, 0, 12.0f});   // a spur, weak
                }
                if (t >= policy.nextCheck()) {
                    const auto d = policy.check(t, 0.0, 10, ch);
                    if (d.change) {
                        gain = d.tenths;
                        ++changes;
                        if (gain >= 0) { lowest = std::min(lowest, gain); }
                        std::printf("    t=%3.0f s %s\n", t, d.message.c_str());
                    }
                }
            }
            last = gain;
        };
        int lowest, last, changes;
        simulate(386, false, lowest, last, changes, 300.0);
        check(lowest <= 330 && lowest >= 186, "manual 38.6 dB stepped down to a decoding gain, got " +
                                                  std::to_string(lowest));
        check(last == 386, "back at the configured 38.6 dB once the sonde is gone, got " + std::to_string(last));
        check(changes <= 6, "no oscillation while the sonde is strong, " + std::to_string(changes) + " changes");

        std::printf("Gain guard: strong sonde that decodes\n");
        simulate(386, true, lowest, last, changes, 1e9);
        check(changes == 0, "a decoding sonde leaves the gain alone");

        std::printf("Gain guard: tuner AGC\n");
        simulate(-1, true, lowest, last, changes, 1e9);
        check(changes == 0, "tuner AGC left alone while the sonde decodes");

        std::printf("Gain guard: ADC clipping\n");
        GainPolicy clip(r820t, 496, 60.0);
        const auto d = clip.check(5.0, 0.01, 127, {});
        check(d.change && d.tenths < 496 - 50, "clipping steps the gain down");

        // Band sweep: a strong sonde that overdrives the tuner in segment 1
        // lowers only segment 1; the other segments keep the configured gain
        // and every hop sets the gain of the segment it lands on.
        std::printf("Gain guard: band sweep keeps one gain per segment\n");
        SegmentGains seg(r820t, 386, 60.0, 4);
        int tuned = 386, hopChanges = 0;
        bool othersKept = true;
        uint32_t frames = 0;
        for (double t = 0.0; t < 240.0; t += 1.0) {
            const size_t want = static_cast<size_t>(t / 20.0) % 4;   // 20 s per segment (a hold)
            if (want != seg.active() || t == 0.0) {
                if (seg.switchTo(want, t)) { tuned = seg.currentTenths(); ++hopChanges; }
            }
            std::vector<GainPolicy::Channel> ch;
            if (seg.active() == 1) {
                ++frames;
                ch.push_back({402000000, frames, 0, 41.0f});    // strong, never decodes
            }
            if (t >= seg.policy().nextCheck()) {
                const auto dd = seg.policy().check(t, 0.0, 10, ch);
                if (dd.change) { tuned = dd.tenths; }
            }
            othersKept &= seg.active() == 1 || tuned == 386;
        }
        check(othersKept, "segments 0, 2, 3 run at the configured gain");
        seg.switchTo(1, 300.0);
        check(seg.currentTenths() < 386, "segment 1 keeps its reduced gain, " + std::to_string(seg.currentTenths()));
        seg.switchTo(2, 310.0);
        check(seg.currentTenths() == 386, "segment 2 back at 38.6 dB");
        std::printf("    %d gain changes on hops\n", hopChanges);
    }


    // SNR across band sweep visits (2.0.16.026): the same sonde at the same
    // level must read the same SNR whatever else the window holds, right
    // after a hop and on every later visit.
    std::printf("SNR meter across sweep visits\n");
    {
        constexpr double RATE = 2400000.0;
        constexpr size_t N = 1024;
        const uint32_t seg1 = 402255000, seg2 = 403755000;
        std::mt19937 rng{5};
        std::normal_distribution<float> jitter{0.0f, 1.0f};
        // Window with noise at `floor`, the sonde peak at `sondeHz`, and
        // `edgeDb` extra in the outer 40 % of the window (roll-off region,
        // other carriers, images: what moved the old whole-window median).
        auto spectrum = [&](uint32_t centerHz, uint32_t sondeHz, float floor, float peak, float edgeDb) {
            std::vector<float> db(N);
            const double bin = RATE / N;
            for (size_t i = 0; i < N; ++i) {
                const double off = (static_cast<double>(i) - N / 2.0) * bin;
                db[i] = floor + 0.8f * jitter(rng) + (std::fabs(off) > RATE * 0.33 ? edgeDb : 0.0f);
            }
            const long c = static_cast<long>(N / 2) + std::lround((static_cast<double>(sondeHz) - centerHz) / bin);
            for (long k = -3; k <= 3; ++k) { db[c + k] = std::max(db[c + k], peak - 2.0f * std::abs(k)); }
            return db;
        };
        auto oldSnr = [&](const std::vector<float>& db, uint32_t centerHz, uint32_t f) {
            std::vector<float> v(db);
            std::nth_element(v.begin(), v.begin() + N / 2, v.end());
            const long c = static_cast<long>(N / 2) + std::lround((static_cast<double>(f) - centerHz) / (RATE / N));
            float best = -200.0f;
            for (long i = c - 3; i <= c + 3; ++i) { best = std::max(best, db[i]); }
            return best - v[N / 2];
        };

        SnrMeter m;
        const uint32_t sonde = 402800000;
        float minNew = 99.0f, maxNew = -99.0f, minOld = 99.0f, maxOld = -99.0f;
        for (int visit = 0; visit < 6; ++visit) {
            const uint32_t centre = seg1 + (visit % 2 ? 20000 : -20000);
            const float edge = visit % 2 ? 14.0f : 0.0f;   // every 2nd visit: noisier window edges
            // A frame right after the hop, before the first spectrum of the window.
            const float early = m.snr(sonde, 1200.0);
            if (visit > 0) { check(std::isfinite(early) && std::fabs(early - 19.0f) < 2.5f,
                                   "frame before the first spectrum keeps the last SNR, " + std::to_string(early)); }
            // First spectrum after the hop: still the old frequency (high floor, no sonde).
            m.update(spectrum(centre, sonde, -47.0f, -47.0f, 0.0f), centre, RATE, seg1, 328, true);
            for (int k = 0; k < 10; ++k) {
                auto db = spectrum(centre, sonde, -59.0f, -40.0f, edge);
                m.update(db, centre, RATE, seg1, 328, true);
                const float v = m.snr(sonde, 1200.0);
                const float o = oldSnr(db, centre, sonde);
                minNew = std::min(minNew, v); maxNew = std::max(maxNew, v);
                minOld = std::min(minOld, o); maxOld = std::max(maxOld, o);
            }
            // The other segment in between (the sonde is at its window edge there).
            for (int k = 0; k < 6; ++k) {
                m.update(spectrum(seg2, sonde, -52.0f, -55.0f, 0.0f), seg2, RATE, seg2, 328, true);
            }
        }
        std::printf("    old SNR %.1f..%.1f dB, new %.1f..%.1f dB\n", minOld, maxOld, minNew, maxNew);
        check(maxNew - minNew < 3.0f && std::fabs(0.5f * (maxNew + minNew) - 19.0f) < 1.5f,
              "new SNR steady around 19 dB on every visit");

        // Calibration offsets: device + nearest configured segment.
        SnrMeter::Settings cs;
        cs.offsetDb = 2.0f;
        cs.segmentOffsets = {{402255000, -1.5f}, {403755000, 3.0f}};
        SnrMeter cal(cs);
        auto db = spectrum(seg1, sonde, -59.0f, -40.0f, 0.0f);
        cal.update(db, seg1, RATE, seg1, 328);
        cal.update(db, seg1, RATE, seg1, 328);
        const float raw = cal.snr(sonde, 0.0, false), calibrated = cal.snr(sonde, 0.0, true);
        check(std::fabs(calibrated - raw - 0.5f) < 0.01f, "device +2 dB and segment -1.5 dB offsets applied");

        // A preset table (learned earlier) is not moved by a few odd spectra.
        SnrMeter pre;
        pre.preset({{seg1, 328, -59.0f, 0}});
        pre.update(spectrum(seg1, sonde, -59.0f, -40.0f, 0.0f), seg1, RATE, seg1, 328);   // settle
        pre.update(spectrum(seg1, sonde, -59.0f, -40.0f, 0.0f), seg1, RATE, seg1, 328);   // matches the preset
        for (int k = 0; k < 4; ++k) { pre.update(spectrum(seg1, sonde, -50.0f, -40.0f, 0.0f), seg1, RATE, seg1, 328); }
        check(std::fabs(pre.floorDb() + 59.0f) < 0.6f, "preset floor stays put, " + std::to_string(pre.floorDb()));
        check(pre.table().size() == 1 && pre.table()[0].spectra >= 240, "table row kept with its weight");

        // A stale preset (10 dB off, e.g. a new LNA) is learned anew.
        SnrMeter stale;
        stale.preset({{seg1, 328, -69.0f, 5000}});
        stale.update(spectrum(seg1, sonde, -59.0f, -40.0f, 0.0f), seg1, RATE, seg1, 328);   // settle
        stale.update(spectrum(seg1, sonde, -59.0f, -40.0f, 0.0f), seg1, RATE, seg1, 328);
        check(std::fabs(stale.floorDb() + 59.0f) < 1.0f, "stale preset replaced, " + std::to_string(stale.floorDb()));

        // A new gain is a new table row.
        pre.update(spectrum(seg1, sonde, -65.0f, -46.0f, 0.0f), seg1, RATE, seg1, 280);
        pre.update(spectrum(seg1, sonde, -65.0f, -46.0f, 0.0f), seg1, RATE, seg1, 280);
        check(pre.table().size() == 2 && std::fabs(pre.snr(sonde) - 19.0f) < 2.0f,
              "gain change: own row, SNR still ~19 dB");
    }

    std::printf("\n%s: %d failure(s)\n", failures == 0 ? "OK" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
