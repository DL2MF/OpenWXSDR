#include "receiver.h"

#include <chrono>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace owx {

namespace {

std::vector<Profile> profilesFor(const std::vector<Family>& families) {
    std::vector<Profile> out;
    for (const Profile& p : defaultProfiles()) {
        if (families.empty() || std::find(families.begin(), families.end(), p.family) != families.end()) {
            out.push_back(p);
        }
    }
    return out;
}

// Closer than this, two carriers are one sonde.
constexpr uint32_t CHANNEL_SPACING_HZ = 12000;
constexpr int64_t YIELD_HZ = 15000;   // around a sonde another SDR decodes

// A strong, wide sonde (M10 at 9600 bit/s) can keep a second peak above the
// threshold 15 kHz off, and that channel decodes the same frames. The same
// serial on two channels within this window is a duplicate.
constexpr double DUPLICATE_WINDOW_S = 10.0;

// Band sweep: a segment counts as busy while one of its channels decoded
// this recently.
constexpr double SWEEP_BUSY_S = 15.0;

// 2.0.17.007: a local spur that wanders (a PC or USB clock, 401.005 ..
// 401.055 MHz) shows up a little off each time and was taken for a new
// carrier on every sweep pass. Within this span of a carrier that already
// opened without a single decode it counts as the same known carrier: it
// shares that back-off and does not hold the sweep segment for a probe.
constexpr uint32_t WANDER_SPAN_HZ = 50000;

// 2.0.17.007: while sondes of other segments wait (parked, heard within the
// hold time) a new carrier gets at most this long for its first frame, so
// the sweep is back on the decoding sondes sooner.
constexpr double PROBE_WHILE_WAITING_S = 4.0;

// Spectrum bins of about 2.3 kHz whatever the sample rate (1024 at 2.4 Msps).
size_t spectrumSizeFor(double sampleRate) {
    size_t size = 256;
    while (size < 65536 && std::fabs(std::log2(sampleRate / 2343.75 / (size * 2.0))) <
                               std::fabs(std::log2(sampleRate / 2343.75 / size))) {
        size *= 2;
    }
    return size;
}

// A DecodeResult that says a sonde is really there, position or not.
bool sondeHeard(DecodeStatus status) {
    return decodeStatusIsValid(status) || status == DecodeStatus::SerialNotResolved;
}

}  // namespace

SondeType sondeTypeOf(Family family) {
    switch (family) {
        case Family::RS41: return SondeType::RS41;
        case Family::RS92: return SondeType::RS92;
        case Family::DFM: return SondeType::DFM;
        // The decoder reads M10 or M20 from the frame itself.
        case Family::M10M20: return SondeType::M10;
        case Family::IMET: return SondeType::IMET4;
        case Family::Unknown:
        default: return SondeType::Unknown;
    }
}

Receiver::Receiver(Settings settings, TelemetrySink telemetry, SpectrumSink spectrum)
    : settings_(std::move(settings)),
      telemetrySink_(std::move(telemetry)),
      spectrumSink_(std::move(spectrum)),
      engine_(settings_.sampleRate, settings_.centerHz,
              [this](CapturedFrame&& frame) { pending_.push_back(std::move(frame)); },
              profilesFor(settings_.families)),
      spectrum_(settings_.sampleRate, spectrumSizeFor(settings_.sampleRate)) {
    engine_.setThreads(std::max(1u, settings_.threads));
    std::lock_guard<std::mutex> lock(mutex_);
    sweepMid_ = settings_.sweepSegments;
    if (!sweepMid_.empty()) {
        // Start in the segment nearest the configured centre, at its midpoint
        // (the front end tunes the SDR to settings().centerHz before pushing).
        sweepVisits_.assign(sweepMid_.size(), 0);
        for (size_t i = 1; i < sweepMid_.size(); ++i) {
            if (std::llabs(static_cast<long long>(sweepMid_[i]) - settings_.centerHz) <
                std::llabs(static_cast<long long>(sweepMid_[sweepIndex_]) - settings_.centerHz)) {
                sweepIndex_ = i;
            }
        }
        settings_.centerHz = sweepMid_[sweepIndex_];
        // 2.0.18.005 sweep focus (dynamic / ai): start on the first focus
        // centre, the sweep phase follows after focusSeconds.
        focusHalf_ = settings_.focusHalfSpanHz ? settings_.focusHalfSpanHz
                                               : static_cast<uint32_t>(settings_.sampleRate * FOCUS_CORE_SHARE);
        focusS_ = std::max(10.0, settings_.focusSeconds);
        focusSweepS_ = std::max(5.0, settings_.focusSweepSeconds);
        if (sweepMid_.size() > 1 && !settings_.focusCenters.empty()) {
            focusMid_ = settings_.focusCenters;
            inFocus_ = true;
            buildFocusStops(0.0);
            stopIndex_ = 0;
            settings_.centerHz = stops_.front().centerHz;
            sweepIndex_ = sweepSegmentOf(settings_.centerHz);
            sweepCursor_ = 0;
        }
        engine_.retune(settings_.centerHz);
    }
    for (uint32_t f : settings_.pinned) {
        if (inSegment(f)) { open(f, true); }
    }
}

std::vector<uint32_t> sweepSegments(uint32_t lowHz, uint32_t highHz, double sampleRate) {
    std::vector<uint32_t> out;
    if (highHz <= lowHz || sampleRate <= 0.0) { return out; }
    // Each segment only takes the sondes in its middle 64% of the window
    // (RTL-SDR: +-0.77 MHz): towards the edges the tuner's filter rolls off
    // and the other side aliases in. The neighbour segment covers the rest.
    const double half = sampleRate * SWEEP_CORE_SHARE;
    const double span = static_cast<double>(highHz - lowHz);
    const size_t n = std::max<size_t>(1, static_cast<size_t>(std::ceil(span / (2.0 * half) - 1e-9)));
    for (size_t i = 0; i < n; ++i) {
        const double mid = lowHz + span * (2.0 * i + 1.0) / (2.0 * n);
        // Between two 10 kHz raster points, so no sonde channel sits on DC.
        out.push_back(static_cast<uint32_t>(std::floor(mid / 10000.0) * 10000.0 + 5000.0));
    }
    return out;
}

uint32_t sweepStartHz(const Receiver::Settings& settings) {
    const std::vector<uint32_t>& seg = settings.sweepSegments;
    if (seg.size() < 2) { return seg.empty() ? settings.centerHz : seg.front(); }
    if (!settings.focusCenters.empty()) { return settings.focusCenters.front(); }
    uint32_t best = seg.front();
    for (uint32_t s : seg) {
        if (std::llabs(static_cast<long long>(s) - settings.centerHz) <
            std::llabs(static_cast<long long>(best) - settings.centerHz)) { best = s; }
    }
    return best;
}

double Receiver::seconds() const {
    return static_cast<double>(samples_) / settings_.sampleRate;
}

void Receiver::pushU8(const uint8_t* data, size_t length) {
    const size_t pairs = length / 2;
    scratch_.resize(pairs);
    for (size_t i = 0; i < pairs; ++i) {
        scratch_[i] = cf32((data[2 * i] - 127.5f) / 127.5f, (data[2 * i + 1] - 127.5f) / 127.5f);
    }
    pushIq(scratch_.data(), pairs);
}

void Receiver::pushIq(const cf32* iq, size_t count) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pinnedChanged_) {
            // A pin is known by the frequency it was asked for, even after
            // its channel moved onto the carrier (followPinnedCarriers).
            auto wanted = [&](const ChannelState& c, uint32_t f) {
                const uint32_t key = c.pinnedAs ? c.pinnedAs : f;
                return std::find(nextPinned_.begin(), nextPinned_.end(), key) != nextPinned_.end();
            };
            for (auto it = channels_.begin(); it != channels_.end();) {
                const bool keep = wanted(it->second, it->first);
                if (it->second.pinned && !keep) {
                    engine_.removeChannel(it->first);
                    iqClosed(it->first, "closed");
                    it = channels_.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto it = parked_.begin(); it != parked_.end();) {
                const bool keep = wanted(it->second, it->first);
                if (it->second.pinned && !keep) { iqClosed(it->first, "closed"); }
                it = it->second.pinned && !keep ? parked_.erase(it) : std::next(it);
            }
            settings_.pinned = nextPinned_;
            for (uint32_t f : settings_.pinned) {
                if (hasPin(f)) { continue; }
                auto it = channels_.find(f);
                if (it != channels_.end()) {
                    // The scan already has this one: it becomes the pin.
                    it->second.pinned = true;
                    it->second.pinnedAs = f;
                } else if (parked_.count(f)) {
                    parked_[f].pinned = true;
                    parked_[f].pinnedAs = f;
                } else if (inSegment(f)) {
                    // A scan channel already on this carrier becomes the pin
                    // (it is on the measured peak and may be decoding).
                    uint32_t near = 0;
                    for (const auto& [g, c] : channels_) {
                        if (!c.pinned && std::llabs(static_cast<int64_t>(g) - f) < CHANNEL_SPACING_HZ) { near = g; }
                    }
                    if (near) {
                        channels_[near].pinned = true;
                        channels_[near].pinnedAs = f;
                        channels_[near].duplicate = false;
                    } else {
                        open(f, true);
                    }
                }                      // else: opened on reaching its sweep segment
            }
            pinnedChanged_ = false;
        }
        if (lockedChanged_) {
            locked_ = nextLocked_;
            lockedChanged_ = false;
        }
        if (channelsChanged_) {
            settings_.focusChannels = nextChannels_;
            channelsChanged_ = false;
        }
        if (yieldedChanged_) {
            yielded_ = nextYielded_;
            yieldedChanged_ = false;
            std::vector<uint32_t> gone;
            for (const auto& [f, c] : channels_) {
                if (!c.pinned && isYielded(f, c.sondeHz)) { gone.push_back(f); }
            }
            for (uint32_t f : gone) { close(f); }
            for (auto it = parked_.begin(); it != parked_.end();) {
                const bool gone = !it->second.pinned && isYielded(it->first, it->second.sondeHz);
                if (gone) { iqClosed(it->first, "closed"); }
                it = gone ? parked_.erase(it) : std::next(it);
            }
        }
    }

    if (iq_) {
        iq_->setClock(seconds(), std::chrono::duration<double>(
                                     std::chrono::system_clock::now().time_since_epoch()).count());
    }
    engine_.pushIq(iq, count);
    samples_ += count;
    const bool spectrumReady = spectrum_.process(iq, count);

    std::vector<ChannelStatus> status;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const CapturedFrame& frame : pending_) { decode(frame); }
        pending_.clear();
        if (spectrumReady) {
            scan();
            iqTriggers(seconds());
            status = statusLocked();
        }
    }

    if (spectrumReady && spectrumSink_) { spectrumSink_(spectrum_.db(), status); }
}

uint32_t sondeRasterHz(double carrierHz, Family family) {
    const double step = SONDE_RASTER_HZ;
    const double nearest = std::round(carrierHz / step) * step;
    if (std::fabs(carrierHz - nearest) <= 3000.0) { return static_cast<uint32_t>(nearest); }

    const double below = std::floor(carrierHz / step) * step;
    const double above = below + step;
    // iMet sondes are set in 100 kHz steps: always an even digit.
    const bool preferEven = family == Family::M10M20 || family == Family::IMET;
    const bool belowEven = (static_cast<uint64_t>(below / step) % 2) == 0;
    return static_cast<uint32_t>(belowEven == preferEven ? below : above);
}

bool sondeBandValid(uint32_t frequencyHz) {
    return frequencyHz >= SONDE_BAND_LOW_HZ && frequencyHz <= SONDE_BAND_HIGH_HZ;
}

bool Receiver::inBand(uint32_t frequencyHz, uint32_t slackHz) const {
    const uint32_t low = std::max(settings_.bandLowHz, SONDE_BAND_LOW_HZ);
    const uint32_t high = std::min(settings_.bandHighHz, SONDE_BAND_HIGH_HZ);
    return static_cast<uint64_t>(frequencyHz) + slackHz >= low &&
           frequencyHz <= static_cast<uint64_t>(high) + slackHz;
}

void Receiver::decode(const CapturedFrame& frame) {
    auto it = channels_.find(frame.frequencyHz);
    if (it == channels_.end()) { return; }
    ChannelState& channel = it->second;
    ++channel.frames;

    const int rssi = static_cast<int>(std::lround(std::clamp(frame.rssiDb, -127.0f, 0.0f)));
    DecodeResult result = channel.decoders->decode(
        sondeTypeOf(frame.family), frame.bytes.data(), frame.bytes.size(),
        static_cast<int8_t>(rssi), frame.variant);
    if (sondeHeard(result.status)) { ++channel.heard; }
    if (rawSink_ && iq_ && iq_->recording(frame.frequencyHz)) { rawSink_(frame, result.status); }

    // The sonde's own frequency: channel plus the measured carrier offset,
    // put on the 10 kHz raster. Outside the sonde band nothing is reported.
    const uint32_t sondeHz =
        sondeRasterHz(static_cast<double>(frame.frequencyHz) + frame.carrierOffsetHz, frame.family);

    if (sondeHeard(result.status) && !sondeBandValid(sondeHz)) {
        if (!channel.pinned) { channel.outOfBand = true; }
        return;
    }
    // Outside the configured band (band_min_hz/band_max_hz): a scan channel
    // is closed (back-off) and nothing is reported; a pin still decodes.
    if (sondeHeard(result.status) && !channel.pinned && !inBand(sondeHz)) {
        channel.outOfBand = true;
        return;
    }

    if (sondeHeard(result.status) && result.telemetry.serial[0] != '\0') {
        // One sonde, one channel. The channel the sonde sits in the middle
        // of wins: the other one only hears it because its AFC pulled the
        // carrier in from the edge (a strong M10 15 kHz off). With offsets
        // within 1.5 kHz of each other, a pinned channel wins, otherwise the
        // one that had the sonde first. The loser sends nothing and the
        // scan closes it.
        const std::string serial = result.telemetry.serial;
        const double now = seconds();
        const float offset = std::fabs(frame.carrierOffsetHz);
        for (auto& [f, other] : channels_) {
            if (f == frame.frequencyHz || other.duplicate || other.serial != serial ||
                other.lastDecodeAt < 0.0 || now - other.lastDecodeAt > DUPLICATE_WINDOW_S) {
                continue;
            }
            const float otherOffset = std::fabs(other.offsetHz);
            bool dropThis;
            if (std::fabs(offset - otherOffset) > 1500.0f) {
                dropThis = offset > otherOffset;
            } else {
                dropThis = channel.pinned == other.pinned ? channel.openedAt >= other.openedAt : other.pinned;
            }
            if (dropThis) {
                // A pin beside the channel that is centred on the sonde
                // hands its pin over to it: the manual decode goes on there.
                if (channel.pinned && !other.pinned) {
                    other.pinned = true;
                    other.pinnedAs = channel.pinnedAs ? channel.pinnedAs : frame.frequencyHz;
                    channel.pinned = false;
                    channel.pinnedAs = 0;
                }
                if (!channel.pinned) { channel.duplicate = true; }
                return;
            }
            if (!other.pinned) { other.duplicate = true; }
        }
    }

    if (sondeHeard(result.status)) {
        channel.offsetHz = frame.carrierOffsetHz;
        channel.sondeHz = sondeHz;
        ++channel.decoded;
        channel.lastDecodeAt = seconds();
        if (sweeping()) { recent_[sondeHz] = channel.lastDecodeAt; }   // 2.0.18.006 learned channel
        // A real sonde: forget any back-off this carrier had.
        auto cd = cooldownNear(frame.frequencyHz);
        if (cd != cooldown_.end()) { cooldown_.erase(cd); }
        channel.family = frame.family;
        if (result.telemetry.serial[0] != '\0') {
            channel.serial = result.telemetry.serial;
            result.telemetry.receivedFrames = ++framesPerSerial_[channel.serial];
        }
    }

    if (telemetrySink_) {
        CapturedFrame out = frame;
        out.sondeHz = sondeHz;
        telemetrySink_(out, result);
    }
}

void Receiver::scan() {
    const double now = seconds();

    // Back-off entries are kept while they still count strikes; one that has
    // been free for as long as its cap is forgotten.
    for (auto it = cooldown_.begin(); it != cooldown_.end();) {
        it = it->second.until + settings_.maxCooldownSeconds <= now ? cooldown_.erase(it) : std::next(it);
    }

    // 2.0.18.006: decoded sonde frequencies stay learned channels for
    // recentChannelSeconds; parked sondes are kept sondeKeepSeconds.
    for (auto it = recent_.begin(); it != recent_.end();) {
        it = now - it->second > settings_.recentChannelSeconds ? recent_.erase(it) : std::next(it);
    }
    const double keepS = std::max(settings_.holdSeconds, settings_.sondeKeepSeconds);
    for (auto it = parked_.begin(); it != parked_.end();) {
        const bool old = !it->second.pinned && now - it->second.lastDecodeAt > keepS;
        if (old) { iqClosed(it->first, "closed"); }
        it = old ? parked_.erase(it) : std::next(it);
    }

    // Close what has gone quiet.
    std::vector<uint32_t> idle;
    for (const auto& [frequency, channel] : channels_) {
        if (channel.pinned) { continue; }
        if (channel.duplicate || channel.outOfBand) { idle.push_back(frequency); continue; }
        const bool everDecoded = channel.lastDecodeAt >= 0.0;
        // Time away in another sweep segment does not count against it.
        const double since = now - (everDecoded ? std::max(channel.lastDecodeAt, channel.resumedAt) : channel.openedAt);
        if (since > (everDecoded ? settings_.holdSeconds : settings_.idleSeconds)) { idle.push_back(frequency); }
    }
    for (uint32_t f : idle) {
        const ChannelState& c = channels_[f];
        // 2.0.18.006 band sweep: a sonde that decoded and has gone quiet is
        // kept (decoders, serial, offset) for sondeKeepSeconds like one in
        // another segment; the scan reopens it with that state.
        if (sweeping() && settings_.sondeKeepSeconds > settings_.holdSeconds && c.lastDecodeAt >= 0.0 &&
            !c.duplicate && !c.outOfBand) {
            park(f);
        } else {
            retire(f, now);
        }
    }

    followPinnedCarriers(now);

    if (sweepStep(now)) { return; }

    if (!settings_.autoScan) { return; }

    // 2.0.18.005: learned sonde channels open a little lower; 2.0.18.006
    // also the recently decoded ones, and the full focusChannelThresholdDb
    // lower (not below 3 dB).
    const float focusThr = settings_.focusChannels.empty() && recent_.empty()
                               ? settings_.scanThresholdDb
                               : std::max(std::min(3.0f, settings_.scanThresholdDb),
                                          settings_.scanThresholdDb - settings_.focusChannelThresholdDb);
    std::vector<Peak> peaks = findPeaks(spectrum_.db(), settings_.sampleRate, settings_.centerHz, focusThr);
    if (focusThr < settings_.scanThresholdDb) {
        peaks.erase(std::remove_if(peaks.begin(), peaks.end(), [&](const Peak& p) {
                        return p.snrDb < settings_.scanThresholdDb && !focusChannelNear(p.frequencyHz);
                    }), peaks.end());
    }
    std::sort(peaks.begin(), peaks.end(), [](const Peak& a, const Peak& b) { return a.snrDb > b.snrDb; });

    for (const Peak& peak : peaks) {
        if (channels_.size() >= settings_.maxChannels) { break; }
        if (nearChannel(peak.frequencyHz, CHANNEL_SPACING_HZ)) { continue; }
        // Band sweep: a carrier near the window edge is left to the
        // segment it sits in the middle of.
        if (!inSegment(peak.frequencyHz)) { continue; }
        // Only the configured band (band_min_hz..band_max_hz, never beyond
        // 400.01-405.99 MHz); half a raster step for the peak estimate.
        // Before 2.0.16.016 the sweep's first segment opened carriers below
        // band_min_hz (e.g. 400.525 with band_min 400.800).
        if (!inBand(peak.frequencyHz, SONDE_RASTER_HZ / 2)) { continue; }

        bool skip = isYielded(peak.frequencyHz);   // another SDR has this sonde
        for (uint32_t b : settings_.blocked) {
            skip |= std::abs(static_cast<int64_t>(b) - static_cast<int64_t>(peak.frequencyHz)) < CHANNEL_SPACING_HZ;
        }
        auto cd = cooldownNear(peak.frequencyHz);
        if (cd != cooldown_.end() && cd->second.until > now &&
            peak.snrDb < cd->second.snrDb + settings_.strongerByDb) {
            skip = true;
        }
        if (skip) { continue; }

        open(peak.frequencyHz, false);
        auto ch = channels_.find(peak.frequencyHz);
        if (ch != channels_.end()) {
            ch->second.openSnrDb = peak.snrDb;
            // Still decoded if it is a sonde; it just does not hold the sweep.
            auto known = knownCarrierNear(peak.frequencyHz);
            // 2.0.18.006: only after probeTries failed probes.
            ch->second.knownCarrier = known != cooldown_.end() && known->second.strikes >= settings_.probeTries &&
                                      peak.snrDb < known->second.snrDb + settings_.strongerByDb;
        }
    }
}

// Closes a channel the scan opened and starts or extends its back-off.
void Receiver::retire(uint32_t f, double now) {
    const ChannelState& channel = channels_[f];
    // A duplicate backs off like a dead carrier, so its peak is not
    // reopened every scan while the strong sonde stays on the air.
    const bool everDecoded = channel.lastDecodeAt >= 0.0 && !channel.duplicate && !channel.outOfBand;
    const float snr = channel.openSnrDb;
    close(f);

    auto it = cooldownNear(f);
    if (it == cooldown_.end() && !everDecoded) {
        // A wandering spur: carry its strikes over to where it is now.
        auto known = knownCarrierNear(f);
        if (known != cooldown_.end()) {
            const Cooldown kept = known->second;
            cooldown_.erase(known);
            it = cooldown_.emplace(f, kept).first;
        }
    }
    if (it == cooldown_.end()) { it = cooldown_.emplace(f, Cooldown{}).first; }
    Cooldown& cd = it->second;
    cd.strikes = everDecoded ? 0 : cd.strikes + 1;
    cd.snrDb = snr;
    // 2.0.18.006: the base cooldown for the first probeTries strikes, then
    // doubling (probeTries 1: 1, 2, 4, ... as before).
    const unsigned tries = std::max(1u, settings_.probeTries);
    double factor = cd.strikes > tries ? std::ldexp(1.0, static_cast<int>(std::min(cd.strikes - tries, 16u))) : 1.0;
    if (focusChannelNear(f)) { factor = 1.0; }   // 2.0.18.005: a learned channel is retried every minute
    cd.until = now + std::min(settings_.cooldownSeconds * factor,
                              std::max(settings_.cooldownSeconds, settings_.maxCooldownSeconds));
}

// Band sweep: decides after each spectrum whether to stay in this segment.
// Returns true when it moved on (the spectrum just seen is the old one).
// The segment a frequency belongs to: the one whose midpoint is nearest, so
// a sonde is always received in the middle of a window, never at its edge.
size_t Receiver::sweepSegmentOf(uint32_t frequencyHz) const {
    size_t best = 0;
    for (size_t i = 1; i < sweepMid_.size(); ++i) {
        if (std::llabs(static_cast<long long>(sweepMid_[i]) - frequencyHz) <
            std::llabs(static_cast<long long>(sweepMid_[best]) - frequencyHz)) {
            best = i;
        }
    }
    return best;
}

size_t Receiver::segmentOf(uint32_t frequencyHz) const {
    return sweepSegmentOf(frequencyHz);
}

// 2.0.18.005: a focus stop covers its window core (focus centre) or, when
// it is a sweep segment kept for a sonde, what that segment covers.
bool Receiver::coveredBy(uint32_t stopHz, int sweepSeg, uint32_t frequencyHz) const {
    if (sweepSeg >= 0) { return sweepSegmentOf(frequencyHz) == static_cast<size_t>(sweepSeg); }
    return std::llabs(static_cast<long long>(stopHz) - frequencyHz) <= static_cast<long long>(focusHalf_);
}

bool Receiver::inSegment(uint32_t frequencyHz) const {
    if (sweepMid_.size() < 2) { return true; }
    if (inFocus_ && stopIndex_ < stops_.size()) {
        const Stop& stop = stops_[stopIndex_];
        return coveredBy(stop.centerHz, stop.sweepSegment, frequencyHz);
    }
    return sweepSegmentOf(frequencyHz) == sweepIndex_;
}

std::pair<uint32_t, uint32_t> Receiver::focusCore() const {
    if (!inFocus_ || stopIndex_ >= stops_.size() || stops_[stopIndex_].sweepSegment >= 0) { return {0, 0}; }
    const uint32_t c = stops_[stopIndex_].centerHz;
    return {c > focusHalf_ ? c - focusHalf_ : 0, c + focusHalf_};
}

void Receiver::setFocus(std::vector<uint32_t> centersHz, double focusSeconds, double sweepSeconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    nextFocus_ = std::move(centersHz);
    nextFocusS_ = std::max(10.0, focusSeconds);
    nextFocusSweepS_ = std::max(5.0, sweepSeconds);
    focusChanged_ = true;
}

// The focus phase's rotation: the focus centres, then a sweep segment for
// every sonde still heard (or pinned / locked frequency) that no focus
// window covers, so a sonde found in the sweep phase is not left alone for
// the whole focus phase.
void Receiver::buildFocusStops(double now) {
    stops_.clear();
    for (uint32_t c : focusMid_) { stops_.push_back(Stop{c, -1}); }
    std::vector<uint32_t> want(settings_.pinned.begin(), settings_.pinned.end());
    want.insert(want.end(), locked_.begin(), locked_.end());
    auto heard = [&](uint32_t f, const ChannelState& c) {
        if (c.pinned || (c.lastDecodeAt >= 0.0 && !c.duplicate && !c.outOfBand &&
                         now - c.lastDecodeAt <= settings_.holdSeconds)) {
            want.push_back(f);
        }
    };
    for (const auto& [f, c] : channels_) { heard(f, c); }
    for (const auto& [f, c] : parked_) { heard(f, c); }
    for (uint32_t f : want) {
        bool covered = false;
        for (const Stop& s : stops_) { covered |= coveredBy(s.centerHz, s.sweepSegment, f); }
        if (covered) { continue; }
        const size_t seg = sweepSegmentOf(f);
        stops_.push_back(Stop{sweepMid_[seg], static_cast<int>(seg)});
    }
}

// Phase change of the sweep schedule (focus <-> sweep). True when it
// retuned. New focus centres (stdin 'focus') are taken here.
bool Receiver::phaseStep(double now) {
    auto takeNew = [&] {
        if (!focusChanged_) { return; }
        focusMid_ = nextFocus_;
        focusS_ = nextFocusS_;
        focusSweepS_ = nextFocusSweepS_;
        focusChanged_ = false;
    };
    if (focusMid_.empty()) {
        if (!focusChanged_) { return false; }
        // Plain sweep until now: the sweep phase starts here.
        takeNew();
        phaseSince_ = now;
        inFocus_ = false;
        return false;
    }
    if (now - phaseSince_ < (inFocus_ ? focusS_ : focusSweepS_)) { return false; }
    phaseSince_ = now;
    if (inFocus_) {
        inFocus_ = false;
        stops_.clear();
        takeNew();
        retuneTo(sweepCursor_ % sweepMid_.size(), now);
        return true;
    }
    takeNew();
    if (focusMid_.empty()) { return false; }   // back to mode fixed
    inFocus_ = true;
    buildFocusStops(now);
    focusTo(0, now);
    return true;
}

bool Receiver::sweepStep(double now) {
    if (sweepMid_.size() < 2) { return false; }
    const double elapsed = now - segmentSince_;

    // Landing lock: stay where the locked sonde is, or go there.
    if (!locked_.empty()) {
        for (uint32_t f : locked_) {
            if (inSegment(f)) { return false; }
        }
        if (inFocus_) {
            buildFocusStops(now);              // includes the locked frequency
            for (size_t i = 0; i < stops_.size(); ++i) {
                if (coveredBy(stops_[i].centerHz, stops_[i].sweepSegment, locked_.front())) {
                    focusTo(i, now);
                    return true;
                }
            }
            inFocus_ = false;
            stops_.clear();
        }
        retuneTo(segmentOf(locked_.front()), now);
        return true;
    }

    if (phaseStep(now)) { return true; }

    // Sondes of other segments waiting for the sweep to come back.
    bool waiting = false;
    for (const auto& [f, c] : parked_) {
        waiting |= !c.pinned && c.lastDecodeAt >= 0.0 && now - c.lastDecodeAt <= settings_.holdSeconds;
    }
    const double probeS = waiting ? std::min(settings_.sweepProbeSeconds,
                                             std::max(settings_.sweepDwellSeconds, PROBE_WHILE_WAITING_S))
                                  : settings_.sweepProbeSeconds;

    bool busy = false, probing = false;
    for (const auto& [f, c] : channels_) {
        if (c.pinned) { busy = true; }
        if (c.duplicate || c.outOfBand) { continue; }
        if (c.lastDecodeAt >= 0.0 && now - c.lastDecodeAt < SWEEP_BUSY_S) {
            busy = true;
        } else if (c.lastDecodeAt < 0.0 && now - c.openedAt < probeS && !c.knownCarrier) {
            probing = true;            // a new carrier: give it time for a first frame
        } else if (c.resumedAt >= 0.0 && c.lastDecodeAt < c.resumedAt && now - c.resumedAt < settings_.sweepProbeSeconds) {
            probing = true;            // a sonde from the last visit, not heard again yet
        }
    }

    // 2.0.18.005: in the sweep phase of a focus schedule the sweep is there
    // to find new sondes; the focus phase serves the known ones. A busy
    // segment is kept only for a probe's time.
    double holdS = settings_.sweepHoldSeconds;
    if (!focusMid_.empty() && !inFocus_) {
        holdS = holdS > 0.0 ? std::min(holdS, settings_.sweepProbeSeconds) : settings_.sweepProbeSeconds;
    }
    const bool leave = busy ? holdS > 0.0 && elapsed >= holdS
                            : !probing && elapsed >= settings_.sweepDwellSeconds;
    if (!leave) { return false; }

    if (inFocus_) {
        // The rotation is rebuilt at every step: sondes come and go.
        const Stop current = stopIndex_ < stops_.size() ? stops_[stopIndex_] : Stop{};
        buildFocusStops(now);
        size_t next = 0;
        bool found = false;
        for (size_t i = 0; i < stops_.size(); ++i) {
            if (stops_[i].centerHz == current.centerHz && stops_[i].sweepSegment == current.sweepSegment) {
                next = (i + 1) % stops_.size();
                found = true;
                if (stops_.size() == 1) {
                    stopIndex_ = 0;
                    return false;      // one stop: stay
                }
            }
        }
        if (!found) { next = 0; }
        focusTo(next, now);
        return true;
    }
    retuneTo((sweepIndex_ + 1) % sweepMid_.size(), now);
    return true;
}

void Receiver::retuneTo(size_t segment, double now) {
    sweepIndex_ = segment;
    sweepCursor_ = (segment + 1) % sweepMid_.size();
    const unsigned visit = sweepVisits_[segment]++;
    const int64_t shift = visit % 2 == 0 ? -static_cast<int64_t>(SWEEP_SHIFT_HZ) : SWEEP_SHIFT_HZ;
    hop(static_cast<uint32_t>(static_cast<int64_t>(sweepMid_[segment]) + shift), now);
}

// 2.0.18.005: a stop of the focus rotation. A focus centre is tuned as
// given (the configured center_freq, or a learned centre placed off the
// busy channels); a sweep segment kept for a sonde like a sweep visit.
void Receiver::focusTo(size_t stop, double now) {
    stopIndex_ = stop;
    const Stop& s = stops_[stop];
    if (s.sweepSegment >= 0) {
        sweepIndex_ = static_cast<size_t>(s.sweepSegment);
        const unsigned visit = sweepVisits_[sweepIndex_]++;
        const int64_t shift = visit % 2 == 0 ? -static_cast<int64_t>(SWEEP_SHIFT_HZ) : SWEEP_SHIFT_HZ;
        hop(static_cast<uint32_t>(static_cast<int64_t>(sweepMid_[sweepIndex_]) + shift), now);
    } else {
        sweepIndex_ = sweepSegmentOf(s.centerHz);
        hop(s.centerHz, now);
    }
}

// Moves the SDR: the caller has set where (sweepIndex_ / focus stop) so
// inSegment() answers for the new window.
void Receiver::hop(uint32_t centerHz, double now) {
    // Sondes that decoded wait for the return with their decoders (DFM and
    // M10/M20 learn from earlier frames); carriers that never decoded are
    // closed and back off as if idle.
    std::vector<uint32_t> leaving;
    for (const auto& [f, c] : channels_) { leaving.push_back(f); }
    for (uint32_t f : leaving) {
        ChannelState& c = channels_[f];
        if (c.pinned || (c.lastDecodeAt >= 0.0 && !c.duplicate && !c.outOfBand)) {
            engine_.removeChannel(f);
            parked_[f] = std::move(c);
            channels_.erase(f);
        } else {
            retire(f, now);
        }
    }

    settings_.centerHz = centerHz;
    engine_.retune(settings_.centerHz);
    spectrum_ = Spectrum(settings_.sampleRate, spectrumSizeFor(settings_.sampleRate));
    segmentSince_ = now;
    if (retuneSink_) { retuneSink_(settings_.centerHz); }

    // Reopen what this segment had: pinned channels always, sondes heard
    // within sondeKeepSeconds (2.0.18.006, before: the hold time). Older
    // ones are forgotten (the scan finds them again if they are still there).
    const double keepS = std::max(settings_.holdSeconds, settings_.sondeKeepSeconds);
    std::vector<std::pair<uint32_t, ChannelState>> resumed;
    for (auto it = parked_.begin(); it != parked_.end();) {
        ChannelState& c = it->second;
        if (!c.pinned && now - c.lastDecodeAt > keepS) {
            iqClosed(it->first, "closed");
            it = parked_.erase(it);
            continue;
        }
        // 2.0.18.006: on the sonde's corrected frequency (channel plus the
        // carrier offset of its last frame), so the AFC starts on it.
        uint32_t at = it->first;
        if (!c.pinned && std::fabs(c.offsetHz) >= 2000.0f) {
            const int64_t t = std::llround((static_cast<double>(it->first) + c.offsetHz) / 1000.0) * 1000;
            if (t > 0 && !channels_.count(static_cast<uint32_t>(t)) && !parked_.count(static_cast<uint32_t>(t))) {
                at = static_cast<uint32_t>(t);
            }
        }
        if (!inSegment(at) || !engine_.addChannel(at)) { ++it; continue; }
        if (at != it->first) {
            if (iq_ && iq_->enabled()) { iq_->rekey(it->first, at); }
            c.offsetHz -= static_cast<float>(static_cast<int64_t>(at) - static_cast<int64_t>(it->first));
        }
        c.resumedAt = now;
        resumed.emplace_back(at, std::move(c));
        it = parked_.erase(it);
    }
    for (auto& [f, c] : resumed) { channels_[f] = std::move(c); }
    for (uint32_t f : settings_.pinned) {
        if (inSegment(f) && !hasPin(f)) { open(f, true); }
    }
}

bool Receiver::hasPin(uint32_t pinHz) const {
    for (const auto& [f, c] : channels_) {
        if (c.pinned && (c.pinnedAs ? c.pinnedAs : f) == pinHz) { return true; }
    }
    for (const auto& [f, c] : parked_) {
        if (c.pinned && (c.pinnedAs ? c.pinnedAs : f) == pinHz) { return true; }
    }
    return false;
}

// A pinned (manual, fixed, priority, Import API) frequency is typed on the
// raster, the sonde rarely is: an M10 at 401.985 pinned as 402.000 sits
// 15 kHz off, more than the channel's AFC follows (6 kHz), and nothing
// decodes. The scan places its channels on the measured peak; a pinned
// channel that hears a clear carrier off its centre and decodes nothing
// moves onto it, up to 25 kHz from where it was pinned.
void Receiver::followPinnedCarriers(double now) {
    constexpr float MOVE_ABOVE_HZ = 3000.0f;
    constexpr double SETTLE_S = 3.0;
    constexpr double QUIET_S = 10.0;
    constexpr int64_t MAX_FROM_PIN_HZ = 25000;

    const std::vector<float>& db = spectrum_.db();
    if (db.size() < 16) { return; }
    std::vector<float> sorted(db);
    std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2), sorted.end());
    const float noise = sorted[sorted.size() / 2];
    const double binHz = settings_.sampleRate / static_cast<double>(db.size());

    std::vector<std::pair<uint32_t, uint32_t>> moves;
    for (const auto& [f, c] : channels_) {
        if (!c.pinned || now - c.openedAt < SETTLE_S) { continue; }
        if (c.lastDecodeAt >= 0.0 && now - c.lastDecodeAt < QUIET_S) { continue; }
        const float offset = engine_.carrierOffsetHz(f);
        if (std::fabs(offset) < MOVE_ABOVE_HZ) { continue; }
        const int64_t target = std::llround((static_cast<double>(f) + offset) / 1000.0) * 1000;
        const uint32_t pin = c.pinnedAs ? c.pinnedAs : f;
        if (std::llabs(target - static_cast<int64_t>(pin)) > MAX_FROM_PIN_HZ) { continue; }

        // Only for a real carrier: the spectrum must show it there.
        const long centre = static_cast<long>(db.size() / 2) +
                            std::lround((static_cast<double>(target) - settings_.centerHz) / binHz);
        float peak = -200.0f;
        for (long i = centre - 2; i <= centre + 2; ++i) {
            if (i >= 0 && i < static_cast<long>(db.size())) { peak = std::max(peak, db[i]); }
        }
        if (peak - noise < settings_.scanThresholdDb) { continue; }
        moves.emplace_back(f, static_cast<uint32_t>(target));
    }

    for (const auto& [from, to] : moves) {
        if (channels_.count(to) || !engine_.addChannel(to)) { continue; }
        engine_.removeChannel(from);
        if (iq_ && iq_->enabled()) {
            iq_->rekey(from, to);
            engine_.setTap(from, nullptr);
            engine_.setTap(to, iq_->attach(to));
        }
        ChannelState state = std::move(channels_[from]);
        channels_.erase(from);
        if (!state.pinnedAs) { state.pinnedAs = from; }
        state.openedAt = now;
        // A scan channel on the same carrier would only duplicate it.
        std::vector<uint32_t> beside;
        for (const auto& [f, c] : channels_) {
            if (!c.pinned && std::llabs(static_cast<int64_t>(f) - to) < CHANNEL_SPACING_HZ) { beside.push_back(f); }
        }
        for (uint32_t f : beside) { close(f); }
        channels_[to] = std::move(state);
    }
}

// A carrier within WANDER_SPAN_HZ that was opened before and never decoded.
std::map<uint32_t, Receiver::Cooldown>::iterator Receiver::knownCarrierNear(uint32_t frequencyHz) {
    auto best = cooldown_.end();
    int64_t bestOff = WANDER_SPAN_HZ;
    for (auto it = cooldown_.begin(); it != cooldown_.end(); ++it) {
        const int64_t off = std::abs(static_cast<int64_t>(it->first) - static_cast<int64_t>(frequencyHz));
        if (it->second.strikes >= 1 && off <= bestOff) { best = it; bestOff = off; }
    }
    return best;
}

bool Receiver::focusChannelNear(uint32_t frequencyHz) const {
    for (uint32_t c : settings_.focusChannels) {
        if (std::llabs(static_cast<int64_t>(c) - static_cast<int64_t>(frequencyHz)) <= 10000) { return true; }
    }
    // 2.0.18.006: and the recently decoded sonde frequencies.
    for (const auto& [c, t] : recent_) {
        if (std::llabs(static_cast<int64_t>(c) - static_cast<int64_t>(frequencyHz)) <= 10000) { return true; }
    }
    return false;
}

void Receiver::setFocusChannels(std::vector<uint32_t> frequenciesHz) {
    std::lock_guard<std::mutex> lock(mutex_);
    nextChannels_ = std::move(frequenciesHz);
    channelsChanged_ = true;
}

std::map<uint32_t, Receiver::Cooldown>::iterator Receiver::cooldownNear(uint32_t frequencyHz) {
    for (auto it = cooldown_.begin(); it != cooldown_.end(); ++it) {
        if (std::abs(static_cast<int64_t>(it->first) - static_cast<int64_t>(frequencyHz)) < CHANNEL_SPACING_HZ) {
            return it;
        }
    }
    return cooldown_.end();
}

// 2.0.18.006: a sonde kept from earlier (parked) takes over a channel the
// scan opens on its carrier: decoders, serial and counters go on.
bool Receiver::adoptParked(uint32_t frequencyHz) {
    auto best = parked_.end();
    int64_t bestOff = CHANNEL_SPACING_HZ;
    for (auto it = parked_.begin(); it != parked_.end(); ++it) {
        const int64_t off = std::llabs(static_cast<int64_t>(it->first) - static_cast<int64_t>(frequencyHz));
        if (off == 0 || (off < bestOff && !it->second.pinned)) {
            best = it;
            bestOff = off;
            if (off == 0) { break; }
        }
    }
    if (best == parked_.end()) { return false; }
    const uint32_t from = best->first;
    ChannelState state = std::move(best->second);
    parked_.erase(best);
    if (from != frequencyHz) {
        if (iq_ && iq_->enabled()) { iq_->rekey(from, frequencyHz); }
        state.offsetHz -= static_cast<float>(static_cast<int64_t>(frequencyHz) - static_cast<int64_t>(from));
    }
    state.resumedAt = seconds();
    channels_[frequencyHz] = std::move(state);
    return true;
}

// 2.0.18.006: a quiet sonde channel set aside with its state (band sweep).
void Receiver::park(uint32_t frequencyHz) {
    auto it = channels_.find(frequencyHz);
    if (it == channels_.end()) { return; }
    engine_.removeChannel(frequencyHz);
    parked_[frequencyHz] = std::move(it->second);
    channels_.erase(it);
}

void Receiver::open(uint32_t frequencyHz, bool pinned) {
    if (!engine_.addChannel(frequencyHz)) { return; }
    adoptParked(frequencyHz);
    ChannelState& channel = channels_[frequencyHz];
    channel.pinned = pinned;
    if (pinned && !channel.pinnedAs) { channel.pinnedAs = frequencyHz; }
    channel.openedAt = seconds();
    if (!channel.decoders) { channel.decoders = std::make_unique<DecoderManager>(); }
    iqOpened(frequencyHz);
}

void Receiver::close(uint32_t frequencyHz) {
    engine_.removeChannel(frequencyHz);
    iqClosed(frequencyHz, "closed");
    channels_.erase(frequencyHz);
}

void Receiver::iqOpened(uint32_t frequencyHz) {
    if (iq_ && iq_->enabled()) { engine_.setTap(frequencyHz, iq_->attach(frequencyHz)); }
}

void Receiver::iqClosed(uint32_t frequencyHz, const char* why) {
    if (!iq_ || !iq_->enabled()) { return; }
    iq_->detach(frequencyHz, why);
    engine_.setTap(frequencyHz, nullptr);
}

// Automatic IQ triggers: every channel ("record all", for testing), or a
// carrier that has not decoded a frame for autoUndecodedSeconds - kept until
// the channel closes, or postSeconds after a decoder finally starts on it.
void Receiver::iqTriggers(double now) {
    if (!iq_ || !iq_->enabled()) { return; }
    const IqSettings& st = iq_->settings();
    for (auto& [f, c] : channels_) {
        if (!c.iqTriggered) {
            if (st.recordAll && now - c.openedAt >= 0.5) {
                c.iqTriggered = iq_->record(f, 0.0, "all");
            } else if (st.autoUndecodedSeconds > 0.0 && c.lastDecodeAt < 0.0 && !c.duplicate &&
                       now - c.openedAt >= st.autoUndecodedSeconds) {
                // A birdie or data link coming back after its back-off is
                // recorded once per autoRepeatSeconds, not every time.
                bool recent = false;
                for (auto it = iqAutoDone_.begin(); it != iqAutoDone_.end();) {
                    if (now - it->second > st.autoRepeatSeconds) { it = iqAutoDone_.erase(it); continue; }
                    recent = recent || std::llabs(static_cast<int64_t>(it->first) - static_cast<int64_t>(f)) <= 15000;
                    ++it;
                }
                c.iqTriggered = true;
                if (!recent && iq_->record(f, 0.0, "undecoded")) { iqAutoDone_[f] = now; }
            }
        } else if (!c.iqLimited && c.lastDecodeAt >= 0.0 && !st.recordAll && iq_->reason(f) == "undecoded") {
            iq_->limit(f, st.postSeconds);
            c.iqLimited = true;
        }
    }
}

bool Receiver::nearChannel(uint32_t frequencyHz, uint32_t spacingHz) const {
    for (const auto& [f, channel] : channels_) {
        if (std::abs(static_cast<int64_t>(f) - static_cast<int64_t>(frequencyHz)) < spacingHz) { return true; }
    }
    return false;
}

void Receiver::setPinned(std::vector<uint32_t> pinned) {
    std::lock_guard<std::mutex> lock(mutex_);
    nextPinned_ = std::move(pinned);
    pinnedChanged_ = true;
}

void Receiver::setYielded(std::vector<uint32_t> frequenciesHz) {
    std::lock_guard<std::mutex> lock(mutex_);
    nextYielded_ = std::move(frequenciesHz);
    yieldedChanged_ = true;
}

bool Receiver::isYielded(uint32_t frequencyHz, uint32_t sondeHz) const {
    for (uint32_t y : yielded_) {
        if (std::llabs(static_cast<int64_t>(y) - static_cast<int64_t>(frequencyHz)) < YIELD_HZ) { return true; }
        if (sondeHz && std::llabs(static_cast<int64_t>(y) - static_cast<int64_t>(sondeHz)) < 5000) { return true; }
    }
    return false;
}

void Receiver::setSweepLock(std::vector<uint32_t> frequenciesHz) {
    std::lock_guard<std::mutex> lock(mutex_);
    nextLocked_ = std::move(frequenciesHz);
    lockedChanged_ = true;
}

void Receiver::setAutoScan(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    settings_.autoScan = enabled;
}

std::vector<ChannelStatus> Receiver::channels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return statusLocked();
}

std::vector<ChannelStatus> Receiver::statusLocked() const {
    std::vector<ChannelStatus> out;
    const double now = seconds();
    for (const auto& [frequency, level] : engine_.channelLevels()) {
        auto it = channels_.find(frequency);
        if (it == channels_.end()) { continue; }
        const ChannelState& c = it->second;
        ChannelStatus s;
        s.frequencyHz = frequency;
        s.powerDb = level;
        s.pinned = c.pinned;
        s.frames = c.frames;
        s.decoded = c.decoded;
        s.heard = c.heard;
        s.secondsSinceDecode = c.lastDecodeAt >= 0.0 ? now - c.lastDecodeAt : -1.0;
        s.family = c.family;
        s.serial = c.serial;
        s.sondeHz = c.sondeHz;
        s.carrierOffsetHz = engine_.carrierOffsetHz(frequency);
        s.pinHz = c.pinned ? (c.pinnedAs ? c.pinnedAs : frequency) : 0;
        out.push_back(std::move(s));
    }
    for (const auto& [frequency, c] : parked_) {
        ChannelStatus s;
        s.frequencyHz = frequency;
        s.pinned = c.pinned;
        s.frames = c.frames;
        s.decoded = c.decoded;
        s.secondsSinceDecode = c.lastDecodeAt >= 0.0 ? now - c.lastDecodeAt : -1.0;
        s.family = c.family;
        s.serial = c.serial;
        s.sondeHz = c.sondeHz;
        s.parked = true;
        s.pinHz = c.pinned ? (c.pinnedAs ? c.pinnedAs : frequency) : 0;
        out.push_back(std::move(s));
    }
    std::sort(out.begin(), out.end(), [](const ChannelStatus& a, const ChannelStatus& b) {
        return a.frequencyHz < b.frequencyHz;
    });
    return out;
}

}  // namespace owx
