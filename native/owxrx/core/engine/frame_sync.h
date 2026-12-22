#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

#include "profiles.h"

namespace owx {

// A frame as the SX1262 would have handed it over: the bytes after the sync
// word, MSB first, plus which polarity of the sync word matched.
struct CapturedFrame {
    Family family = Family::Unknown;
    uint8_t variant = 0;
    uint32_t frequencyHz = 0;
    float rssiDb = 0.0f;                 // channel power, dB full scale
    float syncQuality = 0.0f;            // normalised correlation at lock, 0..1
    uint64_t sampleIndex = 0;            // channel sample at which the sync ended
    float carrierOffsetHz = 0.0f;        // sonde carrier less the channel frequency (AFC estimate)
    uint32_t sondeHz = 0;                // the sonde's frequency on the 10 kHz raster (Receiver)
    std::vector<uint8_t> bytes;
};

// Software stand-in for the SX1262 packet engine, for one profile.
//
// Input is the FM discriminator output at the channel rate. A running
// integrate-and-dump over one bit period turns it into a bit-energy stream;
// the sync word is found by correlating that stream against the pattern, at
// both polarities, sampled one bit period apart. The best peak fixes the bit
// timing, and the bits after it are sliced from there with a Gardner loop
// following the sonde's bit clock: an M10 sends ~9616 bit/s, not the
// nominal 9600, which is 2-3 bits of drift over one frame.
class FrameSync {
public:
    using Sink = std::function<void(CapturedFrame&&)>;

    FrameSync(const Profile& profile, double sampleRate, Sink sink);

    void process(const float* discriminator, size_t count, float channelPowerDb);

    // Normalised correlation a lock needs, 0..1. Noise sits well under 0.5.
    void setThreshold(float threshold) { threshold_ = threshold; }

    const Profile& profile() const { return profile_; }

private:
    enum class State { Search, Peak, Capture };

    float bitEnergyAt(uint64_t index) const;
    float correlate(uint64_t endIndex, float& magnitude, float& bias) const;
    size_t bitErrors(uint64_t endIndex, bool inverted, float bias) const;
    void startCapture();
    void finishCapture(float channelPowerDb);

    Profile profile_;
    Sink sink_;
    double samplesPerBit_;
    size_t integrateLength_;
    std::vector<int8_t> pattern_;        // +1 / -1 per sync bit
    float patternSum_ = 0.0f;            // ones less zeros in the sync word
    std::vector<uint64_t> bitBack_;      // samples from each sync bit to the last
    std::vector<float> patternF_;        // pattern_ as floats, for the correlation
    mutable std::vector<float> gather_;  // bit energies of one correlation

    // Alignments tested per bit while searching (see process()).
    static constexpr double SEARCH_STEPS_PER_BIT = 8.0;
    uint64_t searchStride_ = 1;

    // Ring of bit-energy values, indexed by absolute sample number.
    std::vector<float> ring_;
    size_t ringMask_;
    uint64_t sample_ = 0;

    // Running integrate-and-dump.
    std::vector<float> window_;
    size_t windowPos_ = 0;
    float windowSum_ = 0.0f;

    State state_ = State::Search;
    float threshold_ = 0.8f;
    size_t maxSyncErrors_;               // hard-decision bit errors a lock tolerates

    float peakValue_ = 0.0f;             // normalised correlation at the peak
    float peakRaw_ = 0.0f;               // un-normalised, for finding the peak
    uint64_t peakIndex_ = 0;
    bool peakInverted_ = false;
    float sliceLevel_ = 0.0f;            // decision threshold for this frame
    float amplitude_ = 0.0f;             // bit energy of a one, less the offset, at the sync word

    // How fast the decision threshold follows a drifting offset, per bit.
    static constexpr float SLICE_TRACKING = 1.0f / 32.0f;

    // Bit-clock tracking (Gardner): share of the measured timing error taken
    // out per bit. Needed for the M10, whose ~9616 bit/s drift 2-3 bits over
    // a frame when sliced at the nominal 9600.
    static constexpr double TIMING_GAIN = 0.05;
    static constexpr double RATE_GAIN = 0.002;
    float previousBit_ = 0.0f;           // last bit energy less the slice level
    double bitStep_ = 0.0;               // tracked samples per bit in this frame

    double nextBitAt_ = 0.0;
    size_t bitsWanted_ = 0;
    std::vector<uint8_t> bits_;
};

}  // namespace owx
