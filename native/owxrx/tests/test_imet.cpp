// iMet-4 tests (2.0.16.012): packets built to rs1729's imet1rs layout, sent
// as Bell-202 AFSK 8N1 on an FM carrier, through AfskSync, the decoder and
// the whole Receiver (band scan on a 404.000 MHz carrier, as in Mike's
// overnight run where no gateway decoded it).

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "../core/engine/afsk_sync.h"
#include "../core/openwxdeck/decoders/imet4_decoder.h"
#include "../core/receiver/receiver.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

using namespace owx;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) { ++failures; }
}

void put16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(x & 0xFF); v.push_back(x >> 8); }
void putF(std::vector<uint8_t>& v, float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    for (int i = 0; i < 4; ++i) { v.push_back(static_cast<uint8_t>(u >> (8 * i))); }
}
void finish(std::vector<uint8_t>& v) {
    const uint16_t crc = AfskSync::crc16(v.data(), v.size());
    v.push_back(crc >> 8);
    v.push_back(crc & 0xFF);
}

std::vector<uint8_t> gpsPacket(float lat, float lon, int alt, int sats, int h, int m, int s) {
    std::vector<uint8_t> v{0x01, 0x02};
    putF(v, lat);
    putF(v, lon);
    put16(v, static_cast<uint16_t>(alt + 5000));
    v.push_back(static_cast<uint8_t>(sats));
    v.push_back(h); v.push_back(m); v.push_back(s);
    finish(v);
    return v;
}

std::vector<uint8_t> eptuPacket(uint16_t frame, double p, double t, double u, double bat) {
    std::vector<uint8_t> v{0x01, 0x04};
    put16(v, frame);
    const uint32_t pr = static_cast<uint32_t>(std::lround(p * 100));
    v.push_back(pr & 0xFF); v.push_back((pr >> 8) & 0xFF); v.push_back((pr >> 16) & 0xFF);
    put16(v, static_cast<uint16_t>(static_cast<int16_t>(std::lround(t * 100))));
    put16(v, static_cast<uint16_t>(std::lround(u * 100)));
    v.push_back(static_cast<uint8_t>(std::lround(bat * 10)));
    put16(v, 2500); put16(v, 2400); put16(v, 2300);
    finish(v);
    return v;
}

std::vector<uint8_t> burst(uint16_t frame, int h, int m, int s, int sats = 9) {
    std::vector<uint8_t> b = gpsPacket(50.62255f, 6.42673f, 13495, sats, h, m, s);
    const std::vector<uint8_t> p = eptuPacket(frame, 153.52, -58.36, 4.2, 2.3);
    b.insert(b.end(), p.begin(), p.end());
    return b;
}

// Bell-202 8N1 audio phase increments for a byte stream, `idleBits` of mark
// before it.
void afskBits(std::vector<int>& bits, const std::vector<uint8_t>& bytes, int idleBits) {
    for (int i = 0; i < idleBits; ++i) { bits.push_back(1); }
    for (uint8_t b : bytes) {
        bits.push_back(0);
        for (int i = 0; i < 8; ++i) { bits.push_back((b >> i) & 1); }
        bits.push_back(1);
    }
}

// Instantaneous frequency of the FM carrier in Hz, at `rate`, for the bit
// stream, with the sonde's audio deviation; bits at `baud` (sonde clock).
std::vector<double> afskFm(const std::vector<int>& bits, double rate, double deviation, double baud = 1200.0) {
    const double spb = rate / baud;
    const size_t n = static_cast<size_t>(bits.size() * spb);
    std::vector<double> f(n);
    double ph = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const int bit = bits[std::min(bits.size() - 1, static_cast<size_t>(i / spb))];
        ph += 2.0 * M_PI * (bit ? 1200.0 : 2200.0) / rate;
        f[i] = deviation * std::sin(ph);
    }
    return f;
}

}  // namespace

int main() {
    // 2026-11-10 00:07:18 UTC, the screenshot's sonde.
    const int64_t NOW = 1794269238;   // 2026-11-10T00:07:18Z

    std::printf("iMet decoder\n");
    {
        check(Imet4Decoder::utcFor(0, 7, 18, NOW) == NOW, "hh:mm:ss on today's date");
        check(Imet4Decoder::utcFor(23, 59, 59, NOW) == NOW - 7 * 60 - 18 - 1, "23:59:59 just after midnight is yesterday");
        check(Imet4Decoder::utcFor(0, 0, 1, NOW - 7 * 60 - 18 - 2) == NOW - 7 * 60 - 18 + 1, "00:00:01 just before midnight is tomorrow");

        Imet4Decoder d;
        d.setNow(NOW);
        const auto b = burst(4000, 0, 7, 18);
        DecodeResult r = d.decode(b.data(), b.size(), -60);
        const SondeTelemetry& t = r.telemetry;
        check(r.status == DecodeStatus::Valid, "GPS + ePTU burst is a valid frame");
        check(t.type == SondeType::IMET4 && std::strcmp(t.typeLabel, "iMet-4") == 0, "type IMET, label iMet-4");
        check(std::fabs(t.latitude - 50.62255) < 1e-5 && std::fabs(t.longitude - 6.42673) < 1e-5, "position");
        check(std::fabs(t.altitudeMetres - 13495) < 0.5, "altitude 13495 m");
        check(std::fabs(t.pressureHpa - 153.52f) < 0.01f && std::fabs(t.temperatureC + 58.36f) < 0.01f &&
                  std::fabs(t.humidityPercent - 4.2f) < 0.01f && std::fabs(t.batteryVoltage - 2.3f) < 0.01f,
              "PTU and battery");
        check(t.frameNumber == 4000 && t.utcSeconds == NOW, "frame number and UTC");
        check(t.powerOnUtc == NOW - 4000, "power-on time = GPS time - frames");
        char want[12];
        std::snprintf(want, sizeof(want), "IM%08X", static_cast<uint32_t>(NOW - 4000));
        check(std::strcmp(t.serial, want) == 0, std::string("serial ") + t.serial);

        // One second later, one frame on: still iMet-4, same id.
        const auto b2 = burst(4001, 0, 7, 19);
        r = d.decode(b2.data(), b2.size(), -60);
        check(r.status == DecodeStatus::Valid && std::strcmp(r.telemetry.serial, want) == 0, "next second, same id");

        // No GPS lock: heard, no id.
        Imet4Decoder d2;
        d2.setNow(NOW);
        const auto b3 = burst(4000, 0, 7, 18, 2);
        r = d2.decode(b3.data(), b3.size(), -60);
        check(r.status == DecodeStatus::SerialNotResolved && r.telemetry.serial[0] == 0, "2 satellites: heard, no id");

        // iMet-1: two frames a second.
        Imet4Decoder d3;
        d3.setNow(NOW);
        const auto c1 = burst(8000, 0, 7, 18), c2 = burst(8004, 0, 7, 20);
        d3.decode(c1.data(), c1.size(), -60);
        r = d3.decode(c2.data(), c2.size(), -60);
        check(std::strcmp(r.telemetry.typeLabel, "iMet-1") == 0 && r.telemetry.powerOnUtc == NOW + 2 - 4002,
              "iMet-1 told apart by its frame rate");

        // Corrupt CRC: nothing.
        auto bad = b;
        bad[5] ^= 0x10;
        Imet4Decoder d4;
        r = d4.decode(bad.data(), bad.size(), -60);
        check(!decodeStatusIsValid(r.status), "bad CRC rejected");
    }

    std::printf("AfskSync on discriminator audio\n");
    for (double baud : {1200.0, 1206.0, 1194.0}) {
        const double rate = 96000.0;
        std::vector<int> bits;
        for (int s = 0; s < 3; ++s) { afskBits(bits, burst(static_cast<uint16_t>(100 + s), 0, 7, 18 + s), 600); }
        afskBits(bits, {}, 600);
        std::vector<double> f = afskFm(bits, rate, 4000.0, baud);
        std::mt19937 rng(7);
        std::normal_distribution<double> gauss(0.0, 1500.0);
        std::vector<float> disc(f.size());
        for (size_t i = 0; i < f.size(); ++i) { disc[i] = static_cast<float>(f[i] + gauss(rng)); }
        std::vector<CapturedFrame> frames;
        Profile imet{};
        for (const Profile& p : defaultProfiles()) { if (p.family == Family::IMET) { imet = p; } }
        AfskSync sync(imet, rate, [&](CapturedFrame&& fr) { frames.push_back(std::move(fr)); });
        for (size_t off = 0; off < disc.size(); off += 4800) {
            sync.process(disc.data() + off, std::min<size_t>(4800, disc.size() - off), -40.0f);
        }
        bool exact = frames.size() == 3;
        for (size_t i = 0; exact && i < 3; ++i) {
            exact = frames[i].bytes == burst(static_cast<uint16_t>(100 + i), 0, 7, 18 + static_cast<int>(i));
        }
        check(exact, "3 bursts byte-exact at " + std::to_string(static_cast<int>(baud)) + " baud, got " +
                         std::to_string(frames.size()));
    }

    std::printf("Receiver: iMet-4 on 404.000 MHz, band scan\n");
    struct Case { double offsetHz; float amplitude; bool pinned; };
    const char* only = getenv("IMET_AMP");
    std::vector<Case> cases = {{0.0, 0.3f, false}, {2500.0, 0.3f, false}, {-3500.0, 0.3f, false},
                               {1500.0, 0.03f, true}};
    if (only) { cases = {{0.0, static_cast<float>(atof(only)), true}}; }
    for (const Case& cs : cases) {
        const double offsetHz = cs.offsetHz;
        const double rate = 2400000.0;
        const uint32_t center = 403250000;
        std::vector<int> bits;
        for (int s = 0; s < 5; ++s) {
            afskBits(bits, burst(static_cast<uint16_t>(4000 + s), 0, 7, 18 + s), 1200 - 380);
        }
        afskBits(bits, {}, 1200);
        const std::vector<double> f = afskFm(bits, rate, 4000.0);
        std::mt19937 rng(3);
        std::normal_distribution<float> gauss(0.0f, 0.05f);
        std::vector<std::complex<float>> iq(f.size());
        const double carrier = 404000000.0 - center + offsetHz;
        double ph = 0.0;
        for (size_t i = 0; i < f.size(); ++i) {
            ph = std::fmod(ph + 2.0 * M_PI * (carrier + f[i]) / rate, 2.0 * M_PI);
            iq[i] = std::polar(cs.amplitude, static_cast<float>(ph)) + std::complex<float>(gauss(rng), gauss(rng));
        }

        Receiver::Settings settings;
        settings.centerHz = center;
        settings.sampleRate = rate;
        settings.blocked = {401900000, 403200000, 405500000};   // Mike's blacklist
        if (cs.pinned) {
            settings.pinned = {404000000};
            settings.autoScan = false;
        }
        std::vector<std::pair<CapturedFrame, DecodeResult>> results;
        Receiver rx(settings,
                    [&](const CapturedFrame& fr, const DecodeResult& r) { results.emplace_back(fr, r); },
                    [](const std::vector<float>&, const std::vector<ChannelStatus>&) {});
        for (size_t off = 0; off < iq.size(); off += 131072) {
            rx.pushIq(iq.data() + off, std::min<size_t>(131072, iq.size() - off));
        }
        int valid = 0;
        uint32_t sondeHz = 0;
        std::string serial;
        for (const auto& [fr, r] : results) {
            if (getenv("IMET_DEBUG")) {
                std::printf("    ch %.4f off %.0f sonde %.3f st %d %s\n", fr.frequencyHz / 1e6, fr.carrierOffsetHz,
                            fr.sondeHz / 1e6, static_cast<int>(r.status), r.telemetry.serial);
            }
            if (r.status == DecodeStatus::Valid && fr.family == Family::IMET) {
                ++valid;
                sondeHz = fr.sondeHz;
                serial = r.telemetry.serial;
            }
        }
        char label[96];
        std::snprintf(label, sizeof(label), "%s carrier %+.1f kHz, amplitude %.2f: %d valid frames (>= 3), reported %.3f MHz %s",
                      cs.pinned ? "pinned" : "scan", offsetHz / 1000.0, cs.amplitude, valid, sondeHz / 1e6, serial.c_str());
        check(valid >= 3 && sondeHz == 404000000, label);
    }

    std::printf("%s\n", failures == 0 ? "all iMet tests passed" : "iMet tests FAILED");
    return failures == 0 ? 0 : 1;
}
