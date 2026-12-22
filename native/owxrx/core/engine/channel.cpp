#include "channel.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#ifndef M_PI
#define M_PI 3.14159265358979323846   // not in <cmath> under MSVC
#endif

namespace owx {

namespace {

// Splits the total decimation into two stages, the first as large as will
// leave the second at ten or less: the expensive first filter then runs at
// the lowest output rate it can.
bool splitDecimation(unsigned total, unsigned& first, unsigned& second) {
    for (unsigned d2 = 2; d2 <= 10; ++d2) {
        if (total % d2 == 0 && total / d2 >= 2) {
            first = total / d2;
            second = d2;
            return true;
        }
    }
    return false;
}

// The largest whole decimation that leaves at least CHANNEL_RATE and splits
// into two stages; 2.4 Msps gives exactly 25. Rates up to 125% of nominal
// are accepted (3 Msps: 31 is prime, 30 gives 100 kHz).
bool totalDecimation(double inputRate, unsigned& total) {
    const double ratio = inputRate / Channel::CHANNEL_RATE;
    unsigned first = 0, second = 0;
    // A recording at (about) the channel rate, replayed: at most one small
    // stage (owxrx --stdin --rate 96000 --format ci8).
    if (ratio < 4.0) {
        for (unsigned t = std::max(1u, static_cast<unsigned>(std::floor(ratio + 1e-9))); t >= 1; --t) {
            if (inputRate / t > Channel::CHANNEL_RATE * 1.25) { return false; }
            if (inputRate / t >= Channel::CHANNEL_RATE * 0.95) {
                total = t;
                return true;
            }
        }
        return false;
    }
    for (unsigned t = static_cast<unsigned>(std::floor(ratio + 1e-9)); t >= 4; --t) {
        if (inputRate / t > Channel::CHANNEL_RATE * 1.25) { break; }
        if (splitDecimation(t, first, second)) {
            total = t;
            return true;
        }
    }
    return false;
}

}  // namespace

double Channel::wideRateFor(double inputRate) {
    unsigned total = 0, first = 0, second = 0;
    if (!totalDecimation(inputRate, total)) { return 0.0; }
    if (total < 4) { return inputRate; }
    if (!splitDecimation(total, first, second)) { return 0.0; }
    const double mid = inputRate / first;
    const unsigned d = std::max(1u, static_cast<unsigned>(mid / 220000.0));
    return mid / d;
}

void Channel::setTap(std::shared_ptr<IqTap> tap) {
    tap_ = std::move(tap);
    if (tap_ && tap_->wide() && !wideFir_ && midRate_ > 0.0) {
        const unsigned d = std::max(1u, static_cast<unsigned>(midRate_ / 220000.0));
        if (d > 1) {
            // Within the first stage's own passband (0.3125 of its rate).
            const double out = midRate_ / d;
            wideFir_ = std::make_unique<DecimatingFir>(
                designLowPass(16 * d, std::min(out * 0.42, midRate_ * 0.3125), midRate_), d);
        }
    }
}

bool Channel::supportsInputRate(double inputRate) {
    return channelRateFor(inputRate) > 0.0;
}

double Channel::channelRateFor(double inputRate) {
    unsigned total = 0;
    return totalDecimation(inputRate, total) ? inputRate / total : 0.0;
}

Channel::Channel(double inputRate, double offsetHz, uint32_t frequencyHz,
                 const std::vector<Profile>& profiles, FrameSync::Sink sink)
    : frequencyHz_(frequencyHz),
      rate_(channelRateFor(inputRate)),
      dcAlpha_(static_cast<float>(1.0 / (rate_ * 0.5))) {
    unsigned total = 0, first = 0, second = 0;

    if (!totalDecimation(inputRate, total)) {
        throw std::invalid_argument("input rate does not decimate to a sonde channel");
    }
    if (total < 4) {
        first = 1;                     // channel-rate input: the second stage only
        second = total;
    } else if (!splitDecimation(total, first, second)) {
        throw std::invalid_argument("input rate does not decimate to a sonde channel");
    }

    const double w = -2.0 * M_PI * offsetHz / inputRate;
    step_ = cf32(static_cast<float>(std::cos(w)), static_cast<float>(std::sin(w)));

    const double midRate = inputRate / first;
    midRate_ = midRate;
    // 8 taps per decimation step with the cutoff at 0.3125 of the middle
    // rate: under 0.1 dB droop across a sonde channel and better than 75 dB
    // against what folds back into it - far below an 8-bit dongle's own
    // range, at half the cost of the earlier 16 taps per step.
    if (first > 1) {
        stage1_ = std::make_unique<DecimatingFir>(designLowPass(8 * first, midRate * 0.3125, inputRate), first);
    }
    stage2_ = std::make_unique<DecimatingFir>(designLowPass(96, 24000.0, midRate), second);

    for (const Profile& profile : profiles) {
        auto stamped = [this, sink](CapturedFrame&& frame) {
            frame.frequencyHz = frequencyHz_;
            frame.carrierOffsetHz = dc_;
            sink(std::move(frame));
        };
        if (profile.afsk) {
            afsk_.push_back(std::make_unique<AfskSync>(profile, rate_, stamped));
        } else {
            syncs_.push_back(std::make_unique<FrameSync>(profile, rate_, stamped));
        }

        const float cutoff = static_cast<float>(profile.filterHz);
        Path* path = nullptr;
        for (Path& p : paths_) {
            if (p.cutoffHz == cutoff) { path = &p; }
        }
        if (path == nullptr) {
            paths_.emplace_back();
            paths_.back().cutoffHz = cutoff;
            paths_.back().filter = std::make_unique<DecimatingFir>(designLowPass(NARROW_TAPS, cutoff, rate_), 1);
            path = &paths_.back();
        }
        if (profile.afsk) {
            path->afsk.push_back(afsk_.back().get());
        } else {
            path->syncs.push_back(syncs_.back().get());
        }
    }
}

void Channel::process(const cf32* iq, size_t count) {
    mixed_.resize(count);

    for (size_t i = 0; i < count; ++i) {
        mixed_[i] = iq[i] * phasor_;
        phasor_ *= step_;

        if (++renormalise_ == 1024) {
            renormalise_ = 0;
            phasor_ /= std::abs(phasor_);
        }
    }

    const std::vector<cf32>* mid = &mixed_;
    if (stage1_) {
        mid_.clear();
        stage1_->process(mixed_.data(), mixed_.size(), mid_);
        mid = &mid_;
    }
    base_.clear();
    stage2_->process(mid->data(), mid->size(), base_);

    if (tap_) {
        if (!tap_->wide()) {
            tap_->push(base_.data(), base_.size());
        } else if (wideFir_) {
            wide_.clear();
            wideFir_->process(mid->data(), mid->size(), wide_);
            tap_->push(wide_.data(), wide_.size());
        } else {
            tap_->push(mid->data(), mid->size());
        }
    }

    const float toHz = static_cast<float>(rate_ / (2.0 * M_PI));
    tuned_.resize(base_.size());

    for (size_t i = 0; i < base_.size(); ++i) {
        const cf32 z = base_[i];
        const cf32 d = z * std::conj(previous_);
        previous_ = z;

        // The wide discriminator's slow mean is the carrier offset: sonde
        // frames are scrambled or line-coded, so their own mean is zero.
        // Noise pulls the estimate towards the channel centre, never past
        // the sonde, so it is safe to steer by.
        const float hz = std::atan2(d.imag(), d.real()) * toHz;
        dc_ += dcAlpha_ * (hz - dc_);
        // The offset moves slowly, so the AFC mixer's step is worked out
        // only every few samples.
        if (++afcCount_ == AFC_UPDATE) {
            afcCount_ = 0;
            const float w = -2.0f * static_cast<float>(M_PI) * std::clamp(dc_, -MAX_AFC_HZ, MAX_AFC_HZ) /
                            static_cast<float>(rate_);
            afcStep_ = cf32(std::cos(w), std::sin(w));
            afcPhasor_ /= std::abs(afcPhasor_);
        }
        tuned_[i] = z * afcPhasor_;
        afcPhasor_ *= afcStep_;

        powerLinear_ += 0.001f * (std::norm(z) - powerLinear_);
    }

    powerDb_ = 10.0f * std::log10(powerLinear_ + 1e-12f);

    for (Path& path : paths_) {
        path.out.clear();
        path.filter->process(tuned_.data(), tuned_.size(), path.out);
        path.disc.resize(path.out.size());

        for (size_t i = 0; i < path.out.size(); ++i) {
            const cf32 z = path.out[i];
            const cf32 d = z * std::conj(path.previous);
            path.previous = z;

            // What the AFC leaves of the offset, removed the same way.
            const float hz = std::atan2(d.imag(), d.real()) * toHz;
            path.dc += dcAlpha_ * (hz - path.dc);
            path.disc[i] = hz - path.dc;
        }

        for (FrameSync* sync : path.syncs) {
            sync->process(path.disc.data(), path.disc.size(), powerDb_);
        }
        for (AfskSync* afsk : path.afsk) {
            afsk->process(path.disc.data(), path.disc.size(), powerDb_);
        }
    }
}

}  // namespace owx
