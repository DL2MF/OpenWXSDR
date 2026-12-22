#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace owx {

// Overload protection for a front end with stepped gains (RTL-SDR tuner).
//
// Two signs of overload are acted on:
//  - ADC clipping: more than CLIP_LIMIT of the samples at full scale.
//  - A strong signal that does not decode: a channel at SNR >= STRONG_SNR_DB
//    whose sync word keeps catching frames, but none of them decode for
//    STARVE_WINDOW_S. A sonde on the desk overdrives the tuner's LNA and
//    mixer long before the 8-bit ADC clips (it sits near -30 dBFS there), so
//    clipping alone never saw it; tuner AGC decoded it because it lowers the
//    LNA gain. This rule steps the manual gain down the same way, at most
//    STARVE_MAX_TENTHS below the configured gain.
// The gain steps back up one notch per interval once nothing clips, the
// samples are quiet and no strong signal is left in the window.
//
// Pure logic, no device calls: owxrx applies the returned decisions.
class GainPolicy {
public:
    struct Channel {
        uint32_t frequencyHz = 0;
        uint32_t frames = 0;    // sync words caught, running total
        uint32_t decoded = 0;   // frames that decoded (duplicates included), running total
        float snrDb = 0.0f;     // NaN or <= 0 when unknown
    };

    struct Decision {
        bool change = false;
        int tenths = 0;               // the gain to set, -1 = tuner AGC
        std::string message;          // for the log
    };

    static constexpr double CLIP_LIMIT = 2e-4;
    static constexpr int QUIET_PEAK = 50;          // strongest sample, counts from mid-scale
    static constexpr double CHECK_S = 5.0;         // overload checks
    static constexpr int STEP_DOWN_TENTHS = 60;
    static constexpr int STEP_UP_TENTHS = 30;
    static constexpr float STRONG_SNR_DB = 25.0f;
    static constexpr double STARVE_WINDOW_S = 15.0;
    static constexpr uint32_t STARVE_FRAMES = 5;
    static constexpr int STARVE_MAX_TENTHS = 200;
    static constexpr double RESUME_SETTLE_S = 1.0;

    GainPolicy(std::vector<int> gainsAscending, int configuredTenths, double intervalSeconds)
        : gains_(std::move(gainsAscending)), configured_(configuredTenths), interval_(intervalSeconds) {
        current_ = configuredIndex();
    }

    bool enabled() const { return interval_ > 0.0 && !gains_.empty(); }
    bool reduced() const { return reduced_; }
    int currentTenths() const { return reduced_ ? gains_[current_] : configured_; }

    // A new configured gain (stdin 'gain'): applied as is, the watch restarts.
    void configure(int tenths, double now) {
        configured_ = tenths;
        current_ = configuredIndex();
        reduced_ = false;
        seen_.clear();
        nextStepUp_ = now + interval_;
    }

    double nextCheck() const { return nextCheck_; }

    // Band sweep: the SDR is back on this policy's segment. Frames counted
    // while it was away say nothing about this gain, and the PLL and tuner
    // need a moment to settle before the next check.
    void resume(double now) {
        seen_.clear();
        nextCheck_ = now + RESUME_SETTLE_S;
    }

    Decision check(double now, double clipShare, int peak, const std::vector<Channel>& channels) {
        Decision d;
        nextCheck_ = now + CHECK_S;
        if (!enabled()) { return d; }
        if (nextStepUp_ == 0.0) { nextStepUp_ = now + interval_; }

        float strongest = 0.0f;
        const Channel* starved = nullptr;
        uint32_t starvedFrames = 0;
        std::map<uint32_t, Seen> keep;
        for (const Channel& c : channels) {
            const bool snrKnown = c.snrDb == c.snrDb && c.snrDb > 0.0f;
            if (snrKnown && c.snrDb > strongest) { strongest = c.snrDb; }
            auto it = seen_.find(c.frequencyHz);
            if (it == seen_.end() || c.frames < it->second.frames) {
                keep[c.frequencyHz] = {c.frames, c.decoded, now};
                continue;
            }
            Seen s = it->second;
            if (now - s.since >= STARVE_WINDOW_S) {
                if (snrKnown && c.snrDb >= STRONG_SNR_DB && c.frames - s.frames >= STARVE_FRAMES &&
                    c.decoded == s.decoded && starved == nullptr) {
                    starved = &c;
                    starvedFrames = c.frames - s.frames;
                }
                s = {c.frames, c.decoded, now};
            }
            keep[c.frequencyHz] = s;
        }
        seen_.swap(keep);

        if (clipShare > CLIP_LIMIT) {
            d = stepDown(0, "overload (ADC clipping)");
        } else if (starved != nullptr) {
            const size_t floor = starveFloor();
            char why[160];
            std::snprintf(why, sizeof(why), "overload (strong signal %.3f MHz, SNR %.0f dB, %u frames, none decoded)",
                          starved->frequencyHz / 1e6, starved->snrDb, starvedFrames);
            if (currentIndex() > floor) { d = stepDown(floor, why); }
        } else if (reduced_ && now >= nextStepUp_ && peak < QUIET_PEAK && strongest < STRONG_SNR_DB) {
            size_t to = current_;
            while (to < configuredIndex() && gains_[to] < gains_[current_] + STEP_UP_TENTHS) { ++to; }
            d = apply(to, "signal level normal");
            nextStepUp_ = now + interval_;
        }
        if (d.change) {
            seen_.clear();   // judge the new gain on fresh frames
            nextStepUp_ = now + interval_;
        }
        return d;
    }

private:
    struct Seen {
        uint32_t frames;
        uint32_t decoded;
        double since;
    };

    size_t configuredIndex() const {
        if (gains_.empty()) { return 0; }
        // Tuner AGC has no fixed gain: a notch two thirds up stands for it.
        if (configured_ < 0) { return gains_.size() * 2 / 3; }
        size_t best = 0;
        for (size_t i = 1; i < gains_.size(); ++i) {
            if (std::abs(gains_[i] - configured_) < std::abs(gains_[best] - configured_)) { best = i; }
        }
        return best;
    }

    size_t currentIndex() const { return reduced_ ? current_ : configuredIndex(); }

    size_t starveFloor() const {
        const int lowest = gains_[configuredIndex()] - STARVE_MAX_TENTHS;
        size_t i = 0;
        while (i + 1 < gains_.size() && gains_[i] < lowest) { ++i; }
        return i;
    }

    Decision stepDown(size_t floor, const std::string& why) {
        const size_t from = currentIndex();
        size_t to = from;
        while (to > floor && gains_[to] > gains_[from] - STEP_DOWN_TENTHS) { --to; }
        if (to >= from) { return {}; }
        return apply(to, why);
    }

    Decision apply(size_t index, const std::string& why) {
        const int from = currentTenths();
        current_ = index;
        // Back at the configured notch means back to the configured
        // setting, tuner AGC included.
        reduced_ = index < configuredIndex();
        Decision d;
        d.change = true;
        d.tenths = currentTenths();
        d.message = why + ": gain " + text(from) + " -> " + text(d.tenths);
        return d;
    }

    static std::string text(int tenths) {
        if (tenths < 0) { return "auto"; }
        char b[16];
        std::snprintf(b, sizeof(b), "%.1f dB", tenths / 10.0);
        return b;
    }

    std::vector<int> gains_;
    int configured_;
    double interval_;
    size_t current_ = 0;
    bool reduced_ = false;
    double nextCheck_ = 0.0;
    double nextStepUp_ = 0.0;
    std::map<uint32_t, Seen> seen_;
};

// Band sweep: one GainPolicy per segment. A strong sonde or a local carrier
// in one segment used to pull the gain down for the whole band, and the
// gain then jumped up and down with every hop (horizontal stripes and
// per-segment blocks in the waterfall). Each segment now keeps its own
// reduction; on a hop the gain of the new segment is set.
class SegmentGains {
public:
    SegmentGains(const std::vector<int>& gainsAscending, int configuredTenths, double intervalSeconds,
                 size_t segments) {
        if (segments == 0) { segments = 1; }
        for (size_t i = 0; i < segments; ++i) { policies_.emplace_back(gainsAscending, configuredTenths, intervalSeconds); }
    }

    bool enabled() const { return policies_.front().enabled(); }
    size_t segments() const { return policies_.size(); }
    size_t active() const { return active_; }
    GainPolicy& policy() { return policies_[active_]; }
    const GainPolicy& policy() const { return policies_[active_]; }
    int currentTenths() const { return policy().currentTenths(); }

    void configure(int tenths, double now) {
        for (GainPolicy& p : policies_) { p.configure(tenths, now); }
    }

    // A hop to another segment. Returns true when the tuner gain must change
    // (the new segment runs at another gain than the one before).
    bool switchTo(size_t segment, double now) {
        if (segment >= policies_.size()) { segment = 0; }
        const int before = currentTenths();
        active_ = segment;
        policies_[active_].resume(now);
        return currentTenths() != before;
    }

private:
    std::vector<GainPolicy> policies_;
    size_t active_ = 0;
};

}  // namespace owx
