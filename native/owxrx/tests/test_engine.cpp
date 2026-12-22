// PC harness for the receiver core: synthesises sonde transmissions as an
// RTL-SDR would see them (8-bit IQ at 2.4 Msps, off-centre, mistuned, noisy)
// and checks that the engine hands back exactly the bytes that were sent.
//
// This proves the DSP chain against itself, not against a real sonde: the
// first IQ recording of a live RS41/DFM/M10 is the next test to add.

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>

#include "../core/engine/engine.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846   // not in <cmath> under MSVC
#endif

using namespace owx;

namespace {

constexpr double SAMPLE_RATE = 2400000.0;
constexpr uint32_t CENTER_HZ = 403000000;

double signalAmplitude = 0.5;

struct Burst {
    const Profile* profile;
    uint32_t frequencyHz;
    double tuningErrorHz;
    bool invert;
    std::vector<uint8_t> payload;
};

std::vector<int> bitsOf(const std::vector<uint8_t>& bytes) {
    std::vector<int> bits;
    for (uint8_t b : bytes) {
        for (int i = 7; i >= 0; --i) { bits.push_back((b >> i) & 1); }
    }
    return bits;
}

// Adds one FSK burst to `iq`, starting at sample `start`.
void addBurst(std::vector<std::complex<double>>& iq, size_t start, const Burst& burst) {
    std::vector<int> bits;
    for (int i = 0; i < 80; ++i) { bits.push_back(i & 1); }              // preamble
    for (int b : bitsOf(burst.profile->syncWord)) { bits.push_back(b); }
    for (int b : bitsOf(burst.payload)) { bits.push_back(b); }
    for (int i = 0; i < 16; ++i) { bits.push_back(i & 1); }              // tail

    const double spb = SAMPLE_RATE / burst.profile->bitRate;
    const double carrier = static_cast<double>(burst.frequencyHz) - CENTER_HZ + burst.tuningErrorHz;
    const size_t length = static_cast<size_t>(bits.size() * spb);

    // Rectangular NRZ smoothed over half a bit: close enough to GFSK BT 0.5.
    const size_t smooth = static_cast<size_t>(spb / 2);
    std::vector<double> nrz(length);
    for (size_t n = 0; n < length; ++n) {
        const int bit = bits[std::min(bits.size() - 1, static_cast<size_t>(n / spb))];
        nrz[n] = (bit ^ (burst.invert ? 1 : 0)) ? 1.0 : -1.0;
    }

    double acc = 0.0;
    double phase = 0.0;
    for (size_t n = 0; n < length && start + n < iq.size(); ++n) {
        acc += nrz[n] - (n >= smooth ? nrz[n - smooth] : 0.0);
        const double f = carrier + burst.profile->deviationHz * acc / smooth;
        phase += 2.0 * M_PI * f / SAMPLE_RATE;
        iq[start + n] += std::polar(signalAmplitude, phase);
    }
}

std::vector<uint8_t> toU8(const std::vector<std::complex<double>>& iq) {
    std::vector<uint8_t> out(iq.size() * 2);
    for (size_t i = 0; i < iq.size(); ++i) {
        auto q = [](double v) {
            return static_cast<uint8_t>(std::clamp(std::lround(v * 127.5 + 127.5), 0L, 255L));
        };
        out[2 * i] = q(iq[i].real());
        out[2 * i + 1] = q(iq[i].imag());
    }
    return out;
}

const Profile* profileFor(Family family) {
    for (const Profile& p : defaultProfiles()) {
        if (p.family == family) { return &p; }
    }
    return nullptr;
}

int failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) { ++failures; }
}

// Sends the bursts, runs the engine with a channel on each burst frequency,
// and checks every burst came back byte for byte.
int run(const char* title, std::vector<Burst> bursts, double noise, bool quiet = false) {
    if (!quiet) { std::printf("%s\n", title); }
    int recovered = 0;
    std::mt19937 rng(1234u + bursts.front().payload.front());
    std::normal_distribution<double> gauss(0.0, noise);

    const size_t total = static_cast<size_t>(SAMPLE_RATE * 1.6);
    std::vector<std::complex<double>> iq(total);
    for (auto& s : iq) { s = {gauss(rng), gauss(rng)}; }

    size_t start = static_cast<size_t>(SAMPLE_RATE * 0.25);
    for (const Burst& burst : bursts) {
        addBurst(iq, start, burst);
        start += 20000;    // staggered, and overlapping in time
    }

    std::vector<CapturedFrame> frames;
    Engine engine(SAMPLE_RATE, CENTER_HZ, [&](CapturedFrame&& f) { frames.push_back(std::move(f)); });
    for (const Burst& burst : bursts) { engine.addChannel(burst.frequencyHz); }

    const std::vector<uint8_t> u8 = toU8(iq);
    for (size_t off = 0; off < u8.size(); off += 32768) {
        engine.pushU8(u8.data() + off, std::min<size_t>(32768, u8.size() - off));
    }

    for (const Burst& burst : bursts) {
        const Profile& p = *burst.profile;
        const bool raw = burst.invert && p.decoderHandlesPolarity;
        std::vector<uint8_t> expected = burst.payload;
        if (raw) { for (auto& b : expected) { b = static_cast<uint8_t>(~b); } }

        bool found = false;
        for (const CapturedFrame& f : frames) {
            if (f.family == p.family && f.frequencyHz == burst.frequencyHz && f.bytes == expected &&
                f.variant == (raw ? 1 : 0)) {
                found = true;
                if (!quiet) std::printf("    %s @ %.3f MHz: %zu bytes, sync %.2f, variant %u, %.1f dBFS\n",
                            familyName(f.family), f.frequencyHz / 1e6, f.bytes.size(),
                            f.syncQuality, f.variant, f.rssiDb);
            }
        }

        if (!found && !quiet) {
            for (const CapturedFrame& f : frames) {
                if (f.family != p.family) { continue; }
                size_t diff = 0;
                for (size_t i = 0; i < f.bytes.size(); ++i) { diff += f.bytes[i] != expected[i]; }
                std::printf("    near miss: %s variant %u, %zu of %zu bytes differ\n",
                            familyName(f.family), f.variant, diff, f.bytes.size());
            }
        }

        recovered += found ? 1 : 0;
        if (quiet) { continue; }

        char what[96];
        std::snprintf(what, sizeof(what), "%s%s frame recovered exactly", familyName(p.family),
                      burst.invert ? " (inverted)" : "");
        check(found, what);
    }

    if (quiet) { return recovered; }

    size_t stray = 0;
    for (const CapturedFrame& f : frames) {
        bool expected = false;
        for (const Burst& b : bursts) {
            expected |= (f.family == b.profile->family && f.frequencyHz == b.frequencyHz);
        }
        stray += expected ? 0 : 1;
    }
    std::printf("    %zu frame(s) captured, %zu from a family that was not sent\n", frames.size(), stray);
    return recovered;
}

std::vector<uint8_t> randomPayload(size_t length, unsigned seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> out(length);
    for (auto& b : out) { b = static_cast<uint8_t>(rng()); }
    return out;
}

}  // namespace

int main() {
    const Profile* rs41 = profileFor(Family::RS41);
    const Profile* rs92 = profileFor(Family::RS92);
    const Profile* dfm = profileFor(Family::DFM);
    const Profile* m10 = profileFor(Family::M10M20);

    for (const Profile* p : {rs41, rs92, dfm, m10}) {
        std::vector<Burst> one = {{p, 403300000, 1800.0, false, randomPayload(p->capturedLength, 7)}};
        char title[64];
        std::snprintf(title, sizeof(title), "%s alone, 300 kHz off centre, 1.8 kHz mistuned", familyName(p->family));
        run(title, one, 0.05);
    }

    run("Four sondes at once in one 2.4 MHz window",
        {{rs41, 402500000, -2500.0, false, randomPayload(rs41->capturedLength, 1)},
         {dfm, 403700000, 1200.0, false, randomPayload(dfm->capturedLength, 2)},
         {m10, 404000000, 0.0, false, randomPayload(m10->capturedLength, 3)},
         {rs92, 402100000, 800.0, false, randomPayload(rs92->capturedLength, 4)}},
        0.05);

    run("Inverted polarity (DFM-06/17, mirrored spectrum)",
        {{dfm, 403100000, 0.0, true, randomPayload(dfm->capturedLength, 5)},
         {rs41, 402900000, 0.0, true, randomPayload(rs41->capturedLength, 6)},
         {m10, 403500000, 0.0, true, randomPayload(m10->capturedLength, 8)}},
        0.05);

    run("Weak RS41 (noise at full scale/6 per sample)",
        {{rs41, 402700000, 500.0, false, randomPayload(rs41->capturedLength, 9)}}, 0.17);

    // Not a pass/fail check: how the frame rate falls off as the signal
    // fades into a fixed noise floor, to set beside real-world sensitivity
    // once recordings exist. SNR is in a 20 kHz channel.
    std::printf("\nSensitivity: frames recovered of 6 per level\n");
    std::printf("  SNR dB   RS41  RS92  DFM  M10\n");
    const double noise = 0.1;
    for (double snr : {14.0, 11.0, 9.0, 7.0, 5.0, 3.0}) {
        // SNR = A^2 / (2 sigma^2) * (fs / 20 kHz)
        signalAmplitude = std::sqrt(std::pow(10.0, snr / 10.0) * 2.0 * noise * noise * 20000.0 / SAMPLE_RATE);
        std::printf("  %5.1f  ", snr);
        for (const Profile* p : {rs41, rs92, dfm, m10}) {
            int ok = 0;
            for (unsigned seed = 0; seed < 6; ++seed) {
                ok += run("", {{p, 403300000, 700.0, false, randomPayload(p->capturedLength, 100 + seed)}}, noise, true);
            }
            std::printf("  %3d ", ok);
        }
        std::printf("\n");
    }
    signalAmplitude = 0.5;

    std::printf("\n%s: %d failure(s)\n", failures == 0 ? "OK" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
