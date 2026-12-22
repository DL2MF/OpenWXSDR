#pragma once

// SNR as OpenWXSDR shows it: a sonde's spectral peak above the noise floor,
// made comparable from one band sweep visit to the next (2.0.16.026).
//
// Before, owxrx took the peak of ONE spectrum (8 FFT blocks, 0.5 s) within
// +-6 kHz of the channel and subtracted the median of the WHOLE window the
// SDR was tuned to at that moment. Both halves moved with the sweep:
//  - the window median depends on the segment (tuner roll-off, other
//    carriers, segment gain) and on the visit (the first spectrum after a
//    hop still holds samples of the old frequency);
//  - a frame decoded just after a hop was measured against the previous
//    segment's spectrum, where the sonde may sit at the window edge;
//  - one 0.5 s FSK spectrum alone varies by +-3 to 4 dB.
// The channel power (RSSI) does not have these problems, which is why it
// stayed steady while the SNR jumped between ~19 and ~5 dB.
//
// SnrMeter instead
//  - averages the spectrum over a few updates per visit (reset on a hop or a
//    gain change, the first spectrum after it is skipped),
//  - takes the peak around the sonde's carrier (channel + AFC offset),
//  - measures the noise floor in the window's core only (where sondes are
//    decoded, without DC and the roll-off edges) and learns it per segment
//    and gain: the reference is a long average, so one odd spectrum no
//    longer shifts the SNR (calibration table, can be preset from disk),
//  - adds the SDR's calibration offsets (per device, per segment),
//  - keeps the last value per channel for frames that arrive while no valid
//    spectrum of the current window exists yet.
// Pure (no I/O), unit-tested in tests/test_receiver.cpp.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <utility>
#include <vector>

namespace owx {

class SnrMeter {
public:
    struct Settings {
        bool learn = true;              // false: live floor of each spectrum (pre-2.0.16.026 like)
        double smoothing = 0.35;        // EMA weight of a new spectrum for the peak (0.35 ~ 1.5 s)
        unsigned learnSpectra = 240;    // floor average length in spectra (~2 min in the segment)
        unsigned settleSpectra = 1;     // spectra skipped after a hop / gain change
        double coreShare = 0.32;        // floor from |offset| <= coreShare * rate
        double peakSpanHz = 6000.0;     // peak search around the carrier
        float offsetDb = 0.0f;          // device calibration offset
        std::vector<std::pair<uint32_t, float>> segmentOffsets;   // segment centre Hz -> dB
    };

    // One row of the calibration table: noise floor (dBFS per spectrum bin)
    // of a segment at a tuner gain (tenths of dB, -1 = AGC).
    struct Floor {
        uint32_t segmentHz = 0;
        int gainTenths = -1;
        float db = 0.0f;
        uint64_t spectra = 0;
    };

    SnrMeter() = default;
    explicit SnrMeter(Settings s) : settings_(std::move(s)) {}

    const Settings& settings() const { return settings_; }

    // Preset table (learned earlier, from OpenWXSDR's data folder). A preset
    // row counts as already averaged, so a few odd spectra cannot move it;
    // but when the first live measurement of the row is more than
    // PRESET_TOLERANCE_DB away (antenna, LNA or dongle changed) it is learned
    // anew.
    static constexpr float PRESET_TOLERANCE_DB = 6.0f;
    void preset(const std::vector<Floor>& rows) {
        for (const Floor& r : rows) {
            Floor f = r;
            f.spectra = std::max<uint64_t>(f.spectra, settings_.learnSpectra);
            table_[{f.segmentHz, f.gainTenths}] = f;
            unverified_[{f.segmentHz, f.gainTenths}] = true;
        }
    }

    // A new receiver spectrum (dBFS per bin, lowest frequency first) taken at
    // `centerHz`, belonging to sweep segment `segmentHz` (the centre for a
    // fixed SDR) at tuner gain `gainTenths`.
    // `sweeping`: only sondes of this segment (its core) are measured here, a
    // frequency at the window edge belongs to the neighbour segment.
    void update(const std::vector<float>& db, uint32_t centerHz, double sampleRate, uint32_t segmentHz,
                int gainTenths, bool sweeping = false) {
        if (db.empty() || sampleRate <= 0.0) { return; }
        limitHz_ = sweeping ? sampleRate * settings_.coreShare + 50000.0 : sampleRate * 0.45;
        if (centerHz != centerHz_ || gainTenths != gainTenths_ || db.size() != smooth_.size() ||
            sampleRate != rate_) {
            centerHz_ = centerHz;
            gainTenths_ = gainTenths;
            segmentHz_ = segmentHz;
            rate_ = sampleRate;
            smooth_.assign(db.size(), 0.0f);
            smoothCount_ = 0;
            settle_ = settings_.settleSpectra;
            ready_ = false;
        }
        if (settle_ > 0) { --settle_; return; }   // may still hold the old frequency

        // Peak side: an average of the linear spectrum within this visit.
        const float a = smoothCount_ == 0 ? 1.0f : static_cast<float>(settings_.smoothing);
        for (size_t i = 0; i < db.size(); ++i) {
            const float p = std::pow(10.0f, db[i] / 10.0f);
            smooth_[i] += a * (p - smooth_[i]);
        }
        ++smoothCount_;

        // Floor side: median of the core of this spectrum, learned per segment/gain.
        live_ = coreMedian(db);
        Floor& f = table_[{segmentHz, gainTenths}];
        f.segmentHz = segmentHz;
        f.gainTenths = gainTenths;
        auto check = unverified_.find({segmentHz, gainTenths});
        if (check != unverified_.end()) {
            if (std::fabs(live_ - f.db) > PRESET_TOLERANCE_DB) { f.spectra = 0; }   // stale preset
            unverified_.erase(check);
        }
        if (f.spectra == 0) {
            f.db = live_;
        } else {
            const double w = std::max(1.0 / static_cast<double>(f.spectra + 1),
                                      1.0 / std::max(1u, settings_.learnSpectra));
            f.db = static_cast<float>(f.db + w * (live_ - f.db));
        }
        ++f.spectra;
        ready_ = true;
    }

    // SNR of a channel at `frequencyHz` whose carrier sits `carrierOffsetHz`
    // away. `calibrated` adds the device/segment offsets (the gain policy
    // judges the raw value). NAN when never measured.
    float snr(uint32_t frequencyHz, double carrierOffsetHz = 0.0, bool calibrated = true) {
        float raw = NAN;
        if (ready_) {
            const double offset = static_cast<double>(frequencyHz) - static_cast<double>(centerHz_) +
                                  std::clamp(carrierOffsetHz, -settings_.peakSpanHz, settings_.peakSpanHz);
            const double fromSegment = static_cast<double>(frequencyHz) - static_cast<double>(segmentHz_);
            if (std::fabs(offset) <= rate_ * 0.45 && std::fabs(fromSegment) <= limitHz_) {
                const double binHz = rate_ / static_cast<double>(smooth_.size());
                const long centre = static_cast<long>(smooth_.size() / 2) + std::lround(offset / binHz);
                const long span = std::max(1L, std::lround(settings_.peakSpanHz / binHz));
                float best = 0.0f;
                for (long i = centre - span; i <= centre + span; ++i) {
                    if (i >= 0 && i < static_cast<long>(smooth_.size())) { best = std::max(best, smooth_[i]); }
                }
                if (best > 0.0f) { raw = 10.0f * std::log10(best) - floorDb(); }
            }
        }
        if (std::isfinite(raw)) {
            if (last_.size() > 256) { last_.clear(); }   // channels come and go
            last_[frequencyHz] = {raw, segmentHz_};
        } else {
            auto it = last_.find(frequencyHz);
            if (it == last_.end()) { return NAN; }
            raw = it->second.first;
            if (calibrated) { return raw + offsetFor(it->second.second); }
            return raw;
        }
        return calibrated ? raw + offsetFor(segmentHz_) : raw;
    }

    // Forget the cached value of a closed channel.
    void forget(uint32_t frequencyHz) { last_.erase(frequencyHz); }

    // Noise floor used as the SNR reference now (learned or live).
    float floorDb() const {
        if (!settings_.learn) { return live_; }
        auto it = table_.find({segmentHz_, gainTenths_});
        return it == table_.end() ? live_ : it->second.db;
    }
    float liveFloorDb() const { return live_; }
    bool ready() const { return ready_; }

    std::vector<Floor> table() const {
        std::vector<Floor> out;
        for (const auto& [k, f] : table_) { out.push_back(f); }
        return out;
    }

    float offsetFor(uint32_t segmentHz) const {
        float extra = 0.0f;
        uint32_t bestDist = UINT32_MAX;
        // The configured segment nearest this one (within 100 kHz: the
        // segment midpoints are written in MHz with three decimals).
        for (const auto& [hz, db] : settings_.segmentOffsets) {
            const uint32_t d = static_cast<uint32_t>(std::llabs(static_cast<long long>(hz) - segmentHz));
            if (d <= 100000 && d < bestDist) { bestDist = d; extra = db; }
        }
        return settings_.offsetDb + extra;
    }

private:
    float coreMedian(const std::vector<float>& db) const {
        const size_t n = db.size();
        const double binHz = rate_ / static_cast<double>(n);
        const double limit = rate_ * settings_.coreShare;
        std::vector<float> core;
        core.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            const double off = (static_cast<double>(i) - static_cast<double>(n / 2)) * binHz;
            if (std::fabs(off) <= limit && std::fabs(off) >= 10000.0) { core.push_back(db[i]); }
        }
        if (core.size() < 16) { core = db; }
        std::nth_element(core.begin(), core.begin() + static_cast<std::ptrdiff_t>(core.size() / 2), core.end());
        return core[core.size() / 2];
    }

    Settings settings_;
    std::map<std::pair<uint32_t, int>, Floor> table_;
    std::map<std::pair<uint32_t, int>, bool> unverified_;   // preset rows not yet compared
    std::map<uint32_t, std::pair<float, uint32_t>> last_;   // channel -> raw SNR, segment
    std::vector<float> smooth_;
    unsigned smoothCount_ = 0;
    unsigned settle_ = 0;
    uint32_t centerHz_ = 0;
    uint32_t segmentHz_ = 0;
    int gainTenths_ = -2;
    double rate_ = 0.0;
    double limitHz_ = 0.0;
    float live_ = -120.0f;
    bool ready_ = false;
};

}  // namespace owx
