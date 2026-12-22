#include "frame_sync.h"

#include <algorithm>
#include <cmath>

namespace owx {

namespace {

size_t nextPowerOfTwo(size_t value) {
    size_t p = 1;
    while (p < value) { p <<= 1; }
    return p;
}

}  // namespace

FrameSync::FrameSync(const Profile& profile, double sampleRate, Sink sink)
    : profile_(profile),
      sink_(std::move(sink)),
      samplesPerBit_(sampleRate / profile.bitRate),
      integrateLength_(static_cast<size_t>(std::lround(sampleRate / profile.bitRate))) {
    for (uint8_t byte : profile_.syncWord) {
        for (int bit = 7; bit >= 0; --bit) {
            pattern_.push_back(((byte >> bit) & 1) ? 1 : -1);
        }
    }

    const size_t span = static_cast<size_t>((pattern_.size() + 4) * samplesPerBit_) + 64;
    ring_.assign(nextPowerOfTwo(span), 0.0f);
    ringMask_ = ring_.size() - 1;

    window_.assign(integrateLength_ > 0 ? integrateLength_ : 1, 0.0f);

    // The correlation alone lets noise through often enough to matter at
    // ~100k tests a second per pattern and polarity, and a false lock costs a
    // whole frame of capture time. Asking that the sliced sync bits be right
    // as well, bar one in 32, makes a lock on noise a once-a-year event.
    maxSyncErrors_ = pattern_.size() / 32;

    for (int8_t p : pattern_) { patternSum_ += p; }
    patternF_.assign(pattern_.begin(), pattern_.end());
    searchStride_ = std::max<uint64_t>(1, static_cast<uint64_t>(samplesPerBit_ / SEARCH_STEPS_PER_BIT));
    gather_.assign(pattern_.size(), 0.0f);

    // Where each sync bit sits, counted back from the last one: the same
    // for every test, so worked out once rather than at 96k tests a second.
    for (size_t k = 0; k < pattern_.size(); ++k) {
        const double back = static_cast<double>(pattern_.size() - 1 - k) * samplesPerBit_;
        bitBack_.push_back(static_cast<uint64_t>(std::lround(back)));
    }
}

size_t FrameSync::bitErrors(uint64_t endIndex, bool inverted, float bias) const {
    const size_t bits = pattern_.size();
    size_t errors = 0;

    for (size_t k = 0; k < bits; ++k) {
        const float y = bitEnergyAt(endIndex - bitBack_[k]) - bias;
        const bool one = (y > 0.0f) != inverted;
        errors += (one != (pattern_[k] > 0)) ? 1 : 0;
    }

    return errors;
}

float FrameSync::bitEnergyAt(uint64_t index) const {
    return ring_[index & ringMask_];
}

// Correlation of the sync pattern with the bit energies, for a sync word
// whose last bit ends at `endIndex`, with whatever carrier offset the AFC
// has not caught up with yet taken out first. Over the sync word the bit
// energies are y = bias + amplitude * pattern; both unknowns follow from two
// sums, so a sonde that is still a kilohertz off when its frame starts locks
// as well as a centred one. Normalised by the summed magnitudes, so a
// perfect match is +1 (or -1 at the opposite polarity) whatever the level.
float FrameSync::correlate(uint64_t endIndex, float& magnitude, float& bias) const {
    const size_t bits = pattern_.size();

    // Gather the bit energies once; both passes then run over a small
    // contiguous buffer (this is the hottest loop of the receiver).
    float* y = gather_.data();
    for (size_t k = 0; k < bits; ++k) {
        y[k] = bitEnergyAt(endIndex - bitBack_[k]);
    }

    const float* p = patternF_.data();
    float sumY = 0.0f;
    float sumPY = 0.0f;
    for (size_t k = 0; k < bits; ++k) {
        sumY += y[k];
        sumPY += p[k] * y[k];
    }

    const float n = static_cast<float>(bits);
    const float amplitude = (n * sumPY - patternSum_ * sumY) / (n * n - patternSum_ * patternSum_);
    bias = (sumY - amplitude * patternSum_) / n;

    magnitude = 0.0f;
    for (size_t k = 0; k < bits; ++k) {
        magnitude += std::fabs(y[k] - bias);
    }

    return magnitude > 0.0f ? (sumPY - bias * patternSum_) / magnitude : 0.0f;
}

void FrameSync::startCapture() {
    // What is left of the carrier offset shows as a bias on the bit energies.
    // The sync word is known, so the bias can be measured on it: the mean of
    // the energies, less what the pattern itself contributes.
    const size_t bits = pattern_.size();
    float sum = 0.0f;
    float signal = 0.0f;
    float ones = 0.0f;

    for (size_t k = 0; k < bits; ++k) {
        const double back = static_cast<double>(bits - 1 - k) * samplesPerBit_;
        const float y = bitEnergyAt(peakIndex_ - static_cast<uint64_t>(std::lround(back)));
        const float p = peakInverted_ ? -pattern_[k] : pattern_[k];
        sum += y;
        signal += p * y;
        ones += p;
    }

    amplitude_ = signal / bits;
    sliceLevel_ = (sum - amplitude_ * ones) / bits;

    state_ = State::Capture;
    nextBitAt_ = static_cast<double>(peakIndex_) + samplesPerBit_;
    bitsWanted_ = profile_.capturedLength * 8;
    bits_.clear();
    bits_.reserve(bitsWanted_);
    previousBit_ = 0.0f;
    bitStep_ = samplesPerBit_;
}

void FrameSync::finishCapture(float channelPowerDb) {
    CapturedFrame frame;
    frame.family = profile_.family;
    frame.rssiDb = channelPowerDb;
    frame.syncQuality = peakValue_;
    frame.sampleIndex = peakIndex_;

    // Matching the complement means the bit stream is upside down. Families
    // whose decoder reads that as a variant get the raw bits, as the SX1262
    // would deliver them after matching the inverse sync word; the rest get
    // them turned right way up here.
    const bool flip = peakInverted_ && !profile_.decoderHandlesPolarity;
    frame.variant = (peakInverted_ && profile_.decoderHandlesPolarity) ? 1 : 0;

    frame.bytes.assign(profile_.capturedLength, 0);
    for (size_t i = 0; i < bits_.size(); ++i) {
        const uint8_t bit = static_cast<uint8_t>(bits_[i] ^ (flip ? 1 : 0));
        frame.bytes[i / 8] |= static_cast<uint8_t>(bit << (7 - (i % 8)));
    }

    state_ = State::Search;

    if (sink_) {
        sink_(std::move(frame));
    }
}

void FrameSync::process(const float* discriminator, size_t count, float channelPowerDb) {
    const uint64_t warmUp = static_cast<uint64_t>(pattern_.size() * samplesPerBit_) + 1;

    for (size_t i = 0; i < count; ++i) {
        // Integrate-and-dump over one bit period, as a running sum.
        windowSum_ += discriminator[i] - window_[windowPos_];
        window_[windowPos_] = discriminator[i];
        windowPos_ = (windowPos_ + 1) % window_.size();

        // A running float sum drifts over hours of samples; re-add it from
        // scratch once per window so the error never accumulates.
        if (windowPos_ == 0) {
            windowSum_ = 0.0f;
            for (float v : window_) { windowSum_ += v; }
        }

        const uint64_t n = sample_;
        ring_[n & ringMask_] = windowSum_;
        ++sample_;

        if (state_ == State::Capture) {
            while (bits_.size() < bitsWanted_ && std::llround(nextBitAt_) <= static_cast<long long>(n)) {
                const float y = bitEnergyAt(static_cast<uint64_t>(std::llround(nextBitAt_)));
                const bool one = y > sliceLevel_;
                bits_.push_back(one ? 1 : 0);

                // Follow a carrier that still drifts during the frame (the
                // AFC settling, a sonde warming up): each decided bit says
                // where its energy should have been, the rest is offset.
                sliceLevel_ += SLICE_TRACKING * ((y - (one ? amplitude_ : -amplitude_)) - sliceLevel_);

                // Gardner timing error: the window half a bit back straddles
                // this bit and the last; at a transition it sums to zero when
                // the timing is right and leans towards the later bit when
                // sampling late. Normalised by the bit energy, so it is a
                // fraction of a bit whatever the level.
                const float current = y - sliceLevel_;
                if (bits_.size() > 1 && amplitude_ > 0.0f) {
                    const float mid = bitEnergyAt(static_cast<uint64_t>(
                        std::llround(nextBitAt_ - samplesPerBit_ / 2.0))) - sliceLevel_;
                    double late = -mid * (previousBit_ - current) / (4.0 * amplitude_ * amplitude_);
                    late = std::max(-0.25, std::min(0.25, late));
                    nextBitAt_ -= TIMING_GAIN * late * samplesPerBit_;

                    // Second order: learn the sonde's actual bit rate, so a
                    // steady drift leaves no lasting timing error. Bounded
                    // to +-1 %, far more than any sonde is off.
                    bitStep_ -= RATE_GAIN * late * samplesPerBit_;
                    bitStep_ = std::max(samplesPerBit_ * 0.99, std::min(samplesPerBit_ * 1.01, bitStep_));
                }
                previousBit_ = current;
                nextBitAt_ += bitStep_;
            }

            if (bits_.size() >= bitsWanted_) {
                finishCapture(channelPowerDb);
            }
            continue;
        }

        if (n < warmUp) { continue; }

        // While searching, test every searchStride_-th alignment only: a sync
        // word scores above the threshold over a good part of a bit, and the
        // peak search below runs on every sample again.
        if (state_ == State::Search && n % searchStride_ != 0) { continue; }

        float magnitude = 0.0f;
        float bias = 0.0f;
        const float c = correlate(n, magnitude, bias);
        const float strength = std::fabs(c);

        // The normalised value decides whether this is a sync word at all; the
        // raw one (normalised value times summed magnitude) decides where it
        // is. Normalised, every alignment whose samples all have the right
        // sign scores 1.0, a plateau a good part of a bit wide - taking its
        // first sample would slice every bit early.
        const float raw = strength * magnitude;

        if (state_ == State::Search) {
            if (strength >= threshold_ && bitErrors(n, c < 0.0f, bias) <= maxSyncErrors_) {
                state_ = State::Peak;
                peakValue_ = strength;
                peakRaw_ = raw;
                peakIndex_ = n;
                peakInverted_ = c < 0.0f;
            }
            continue;
        }

        // State::Peak: follow the correlation up to its maximum, then lock
        // once it has had half a bit to rise further and has not.
        if (raw > peakRaw_ && (c < 0.0f) == peakInverted_) {
            peakValue_ = strength;
            peakRaw_ = raw;
            peakIndex_ = n;
        }

        if (static_cast<double>(n - peakIndex_) > samplesPerBit_ / 2.0) {
            startCapture();
        }
    }
}

}  // namespace owx
