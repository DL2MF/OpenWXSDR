#include "afsk_sync.h"

#include <algorithm>
#include <cmath>

#include "fir.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace owx {

namespace {

constexpr double MARK_HZ = 1200.0;    // bit 1, idle
constexpr double SPACE_HZ = 2200.0;   // bit 0
constexpr double AUDIO_RATE = 24000.0;
constexpr size_t AUDIO_TAPS = 32;
constexpr double AUDIO_CUTOFF_HZ = 4000.0;

}  // namespace

AfskSync::AfskSync(const Profile& profile, double sampleRate, Sink sink)
    : profile_(profile), sink_(std::move(sink)) {
    decimation_ = std::max(1u, static_cast<unsigned>(std::lround(sampleRate / AUDIO_RATE)));
    audioRate_ = sampleRate / decimation_;
    taps_ = designLowPass(AUDIO_TAPS, AUDIO_CUTOFF_HZ, sampleRate);
    std::reverse(taps_.begin(), taps_.end());
    history_.assign(taps_.size() - 1, 0.0f);

    const double baud = profile.bitRate > 0 ? profile.bitRate : 1200.0;
    bitLength_ = audioRate_ / baud;
    window_ = std::max<size_t>(4, static_cast<size_t>(std::lround(bitLength_)));
    markRing_.assign(window_, cd(0.0, 0.0));
    spaceRing_.assign(window_, cd(0.0, 0.0));
    markStep_ = std::polar(1.0, -2.0 * M_PI * MARK_HZ / audioRate_);
    spaceStep_ = std::polar(1.0, -2.0 * M_PI * SPACE_HZ / audioRate_);
}

uint16_t AfskSync::crc16(const uint8_t* bytes, size_t length) {
    uint32_t rem = 0x1D0F;
    for (size_t i = 0; i < length; ++i) {
        rem ^= static_cast<uint32_t>(bytes[i]) << 8;
        for (int j = 0; j < 8; ++j) {
            rem = (rem & 0x8000) ? ((rem << 1) ^ 0x1021) : (rem << 1);
            rem &= 0xFFFF;
        }
    }
    return static_cast<uint16_t>(rem);
}

size_t AfskSync::packetLength(const uint8_t* bytes, size_t available) {
    if (available < 2 || bytes[0] != 0x01) { return 0; }
    switch (bytes[1]) {
        case 0x01: return 14;   // PTU
        case 0x02: return 18;   // GPS
        case 0x04: return 20;   // ePTU
        case 0x05: return 30;   // eGPS
        case 0x03: {            // XDATA: SOH, id, N, N bytes, CRC
            if (available < 3) { return 1; }   // undecided yet
            const size_t n = bytes[2];
            return (n == 0 || n > 64) ? 0 : n + 5;
        }
        default: return 0;
    }
}

void AfskSync::process(const float* disc, size_t count, float channelPowerDb) {
    // Decimating low-pass: only the outputs kept are computed. history_
    // holds the last taps-1 inputs of the previous block, then this block.
    history_.insert(history_.end(), disc, disc + count);
    const size_t taps = taps_.size();
    size_t i = phase_;
    for (; i + taps <= history_.size(); i += decimation_) {
        float acc = 0.0f;
        const float* h = &history_[i];
        for (size_t k = 0; k < taps; ++k) { acc += h[k] * taps_[k]; }
        audioSample(acc, channelPowerDb);
    }
    const size_t drop = history_.size() - (taps - 1);
    phase_ = static_cast<unsigned>(i - drop);
    history_.erase(history_.begin(), history_.begin() + static_cast<std::ptrdiff_t>(drop));
}

void AfskSync::audioSample(float x, float channelPowerDb) {
    // Sliding DFT over one bit at both tones.
    const cd m = static_cast<double>(x) * markPhasor_;
    const cd s = static_cast<double>(x) * spacePhasor_;
    markSum_ += m - markRing_[ringPos_];
    spaceSum_ += s - spaceRing_[ringPos_];
    markRing_[ringPos_] = m;
    spaceRing_[ringPos_] = s;
    ringPos_ = (ringPos_ + 1) % window_;
    markPhasor_ *= markStep_;
    spacePhasor_ *= spaceStep_;
    if (++refresh_ >= 8192) {
        // Rounding must not let the running sums or the phasors drift.
        refresh_ = 0;
        markPhasor_ /= std::abs(markPhasor_);
        spacePhasor_ /= std::abs(spacePhasor_);
        markSum_ = spaceSum_ = cd(0.0, 0.0);
        for (size_t k = 0; k < window_; ++k) {
            markSum_ += markRing_[k];
            spaceSum_ += spaceRing_[k];
        }
    }

    const double am = std::abs(markSum_);
    const double as = std::abs(spaceSum_);
    const float soft = static_cast<float>((am - as) / (am + as + 1e-9));
    const double now = static_cast<double>(t_);

    if (state_ == State::Hunt) {
        // The falling edge of a start bit: mark -> space.
        if (previousSoft_ > 0.0f && soft <= 0.0f) {
            const double frac = previousSoft_ / (previousSoft_ - soft);   // 0..1 after the previous sample
            const double crossing = now - 1.0 + frac;
            // The soft bit crosses zero when the one-bit window is half
            // filled with the start bit; it is filled entirely (the peak of
            // the bit) half a bit later. Each next bit one bit length on.
            nextSampleAt_ = crossing + bitLength_ * 0.5;
            bitIndex_ = 0;
            shift_ = 0;
            qualitySum_ = 0.0f;
            state_ = State::Byte;
        }
    }

    if (state_ == State::Byte && now >= nextSampleAt_) {
        const bool one = soft > 0.0f;
        qualitySum_ += std::fabs(soft);
        if (bitIndex_ == 0) {
            if (one) { state_ = State::Hunt; }        // a glitch, not a start bit
        } else if (bitIndex_ <= 8) {
            if (one) { shift_ |= static_cast<uint8_t>(1u << (bitIndex_ - 1)); }
        } else {
            state_ = State::Hunt;
            if (one) { byteDone(shift_, qualitySum_ / 10.0f, channelPowerDb); }   // stop bit good
        }
        ++bitIndex_;
        nextSampleAt_ += bitLength_;
    }

    previousSoft_ = soft;
    ++t_;

    if (burstPackets_ > 0 && static_cast<double>(t_ - lastPacketAt_) > BURST_GAP_S * audioRate_) {
        flush(channelPowerDb);
    }
}

void AfskSync::byteDone(uint8_t value, float quality, float channelPowerDb) {
    bytes_.push_back(value);
    byteQuality_.push_back(quality);
    parse(channelPowerDb);
    if (bytes_.size() > MAX_BUFFER) {
        const size_t drop = bytes_.size() - MAX_BUFFER;
        bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(drop));
        byteQuality_.erase(byteQuality_.begin(), byteQuality_.begin() + static_cast<std::ptrdiff_t>(drop));
    }
}

void AfskSync::parse(float channelPowerDb) {
    while (!bytes_.empty()) {
        if (bytes_[0] != 0x01) {
            bytes_.erase(bytes_.begin());
            byteQuality_.erase(byteQuality_.begin());
            continue;
        }
        if (bytes_.size() < 2) { return; }
        const size_t length = packetLength(bytes_.data(), bytes_.size());
        if (length == 0) {
            bytes_.erase(bytes_.begin());
            byteQuality_.erase(byteQuality_.begin());
            continue;
        }
        if (length == 1 || bytes_.size() < length) { return; }   // wait for more bytes

        const uint16_t want = static_cast<uint16_t>((bytes_[length - 2] << 8) | bytes_[length - 1]);
        if (crc16(bytes_.data(), length - 2) != want) {
            bytes_.erase(bytes_.begin());
            byteQuality_.erase(byteQuality_.begin());
            continue;
        }

        if (burst_.size() + length > MAX_BURST) { flush(channelPowerDb); }
        burst_.insert(burst_.end(), bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(length));
        float q = 0.0f;
        for (size_t k = 0; k < length; ++k) { q += byteQuality_[k]; }
        burstQuality_ += q / static_cast<float>(length);
        ++burstPackets_;
        lastPacketAt_ = t_;
        bytes_.erase(bytes_.begin(), bytes_.begin() + static_cast<std::ptrdiff_t>(length));
        byteQuality_.erase(byteQuality_.begin(), byteQuality_.begin() + static_cast<std::ptrdiff_t>(length));
    }
}

void AfskSync::flush(float channelPowerDb) {
    if (burstPackets_ == 0) { return; }
    CapturedFrame frame;
    frame.family = profile_.family;
    frame.variant = 0;
    frame.rssiDb = channelPowerDb;
    frame.syncQuality = burstQuality_ / static_cast<float>(burstPackets_);
    frame.sampleIndex = t_ * decimation_;
    frame.bytes = std::move(burst_);
    burst_.clear();
    burstPackets_ = 0;
    burstQuality_ = 0.0f;
    if (sink_) { sink_(std::move(frame)); }
}

}  // namespace owx
