#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../engine/engine.h"
#include "../openwxdeck/decoders/decoder_manager.h"
#include "iq_recorder.h"
#include "spectrum.h"

namespace owx {

// What the Receiver tab shows for one channel.
struct ChannelStatus {
    uint32_t frequencyHz = 0;
    float powerDb = -120.0f;
    bool pinned = false;           // asked for in Settings, never closed by the scan
    uint32_t frames = 0;           // frames the sync word caught
    uint32_t decoded = 0;          // of those, frames a decoder accepted
    uint32_t heard = 0;            // frames that decoded at all, duplicates of another channel included
    double secondsSinceDecode = -1.0;
    Family family = Family::Unknown;
    std::string serial;            // the last sonde decoded here
    uint32_t sondeHz = 0;          // its frequency on the 10 kHz raster, 0 = none yet
    bool parked = false;           // band sweep: in another segment, kept for the return
    float carrierOffsetHz = 0.0f;  // measured carrier less frequencyHz (whether it decodes or not)
    uint32_t pinHz = 0;            // pinned: the frequency asked for (the channel may sit on the carrier)
};

// Radiosonde frequency rules (OpenWXSDR uploads them to SondeHub/OpenWX):
// 400.010-405.990 MHz on a 10 kHz raster. RS41, RS92 and DFM mostly sit on
// an odd 10 kHz digit (403.110), M10/M20 on an even one (401.000).
constexpr uint32_t SONDE_BAND_LOW_HZ = 400010000;
constexpr uint32_t SONDE_BAND_HIGH_HZ = 405990000;
constexpr uint32_t SONDE_RASTER_HZ = 10000;

// The raster frequency for a measured carrier: the nearest raster point when
// the carrier is within 3 kHz of it, otherwise the neighbour whose 10 kHz
// digit has the family's usual parity.
uint32_t sondeRasterHz(double carrierHz, Family family);
bool sondeBandValid(uint32_t frequencyHz);

// Band sweep: the segment midpoints that let one SDR at `sampleRate` cover
// lowHz..highHz (RTL-SDR, 400-406 MHz: 4 segments). Each segment only
// receives the sondes nearest its midpoint, at most +-0.77 MHz off at
// 2.4 Msps, well inside the tuner's flat passband. It is visited at its
// midpoint -20 kHz and +20 kHz in turn (the scan is blind to +-8 kHz around
// the DC spike, the shift uncovers it).
// One midpoint means the SDR covers the range without moving.
std::vector<uint32_t> sweepSegments(uint32_t lowHz, uint32_t highHz, double sampleRate);
constexpr uint32_t SWEEP_SHIFT_HZ = 20000;
constexpr double SWEEP_CORE_SHARE = 0.32;   // of the sample rate: +-0.77 MHz at 2.4 Msps

// 2.0.18.005 sweep focus (band_sweep mode dynamic / ai): a focus centre
// receives the sondes within this share of the sample rate either side
// (+-1.0 MHz at 2.4 Msps), about what a fixed (not sweeping) SDR covers.
constexpr double FOCUS_CORE_SHARE = 0.42;

// The whole receiver above the USB layer: 8-bit I/Q in, sonde telemetry out.
//
//   Engine      channels, FM demodulation, sync-word search (the SX1262 part)
//   decoders    OpenWXDeck's, unchanged, one set per channel because DFM and
//               M10/M20 learn from earlier frames
//   Spectrum    the passband's power, for the scan and the Receiver tab
//   band scan   opens a channel on every carrier that stands out of the noise
//               and closes it again when nothing decodes there
//
// Time is counted in samples, so a recording replays exactly like the live
// stream it was made from. Not thread-safe by itself except where noted: one
// thread pushes; settings may be changed from another.
class Receiver {
public:
    struct Settings {
        double sampleRate = 2400000.0;
        uint32_t centerHz = 403000000;

        // Channels that stay open whatever the scan sees.
        std::vector<uint32_t> pinned;

        // Threads the channels are spread over (OpenWXSDR on a Pi: 4).
        unsigned threads = 1;

        // Carriers the scan never opens (OpenWXSDR: frequency_blacklist).
        std::vector<uint32_t> blocked;

        // Families to listen for; empty means all.
        std::vector<Family> families;

        bool autoScan = true;
        float scanThresholdDb = 10.0f;
        size_t maxChannels = 6;

        // A channel the scan opened is closed again after this long without a
        // decoded frame - the shorter time if nothing ever decoded there.
        double idleSeconds = 20.0;
        double holdSeconds = 120.0;

        // After closing an idle channel the scan ignores that carrier this
        // long, so a birdie or a data link does not open it again at once.
        double cooldownSeconds = 60.0;

        // Each time the same carrier is opened and closed again without a
        // single decode, its cooldown doubles up to this cap, so a spur or a
        // local transmitter stops taking a channel every minute. A carrier
        // that comes back clearly stronger (a sonde arriving there) is let
        // through at once.
        double maxCooldownSeconds = 1800.0;
        float strongerByDb = 6.0f;

        // Band sweep (one SDR, more band than its window). Empty = stay at
        // centerHz. Otherwise the receiver steps through these segment
        // midpoints (sweepSegments()): an empty segment is left after
        // sweepDwellSeconds, one with a new carrier is given
        // sweepProbeSeconds for a first frame, and one with a sonde decoding
        // (or a pinned channel) is kept sweepHoldSeconds before the others
        // get a look - 0 keeps it while the sonde is heard. All channels of
        // every segment keep decoding in parallel while it is tuned.
        std::vector<uint32_t> sweepSegments;
        double sweepDwellSeconds = 2.5;
        double sweepProbeSeconds = 8.0;
        double sweepHoldSeconds = 60.0;

        // The configured band (detection.band_sweep band_min_hz/band_max_hz,
        // --sweep or --band): the scan opens no channel outside it and a
        // scan channel whose sonde decodes outside it is closed. Pinned
        // (manual) frequencies are exempt. Always within 400.01-405.99 MHz.
        uint32_t bandLowHz = SONDE_BAND_LOW_HZ;
        uint32_t bandHighHz = SONDE_BAND_HIGH_HZ;

        // 2.0.18.005 sweep schedule (detection.band_sweep.mode). Empty =
        // mode fixed: the sweep steps through sweepSegments all the time.
        // Otherwise it alternates two phases: focusSeconds on these centres
        // (dynamic: the SDR's center_freq; ai: the learned busiest
        // channels), then focusSweepSeconds of the usual band sweep to find
        // new sondes. A sonde found in the sweep phase outside every focus
        // window keeps its sweep segment in the focus rotation while it is
        // heard (holdSeconds), as do pinned frequencies, so nothing decoding
        // is dropped for the whole focus phase. Several stops in the focus
        // phase are visited like sweep segments (dwell / probe / hold).
        std::vector<uint32_t> focusCenters;
        double focusSeconds = 240.0;
        double focusSweepSeconds = 60.0;
        uint32_t focusHalfSpanHz = 0;  // 0 = sampleRate * FOCUS_CORE_SHARE

        // 2.0.18.005 channels where sondes are expected (mode ai: the
        // learned ones). A carrier within 10 kHz opens at
        // focusChannelThresholdDb below scanThresholdDb (2.0.18.006: not
        // below 3 dB, before 6 dB; band sweep: also within 10 kHz of a sonde
        // decoded in the last recentChannelSeconds) and
        // its back-off never grows beyond cooldownSeconds, so a weak sonde
        // (7-9 dB) on a known launch channel is not missed for half an hour.
        std::vector<uint32_t> focusChannels;
        float focusChannelThresholdDb = 3.0f;

        // 2.0.18.006 band sweep: a sonde that decoded is kept with its
        // decoders (RS41 calibration, DFM/M10 state), serial and carrier
        // offset this long after its last frame while the sweep is in other
        // segments (before: holdSeconds, 120 s), and reopened on its
        // corrected frequency when the sweep returns.
        double sondeKeepSeconds = 300.0;

        // 2.0.18.006: a carrier that opened without a decode gets a full
        // probe and the base cooldown for its first probeTries attempts;
        // only then does its back-off double (a weak sonde rising out of the
        // noise needs a few looks, a spur is stopped after them).
        unsigned probeTries = 3;

        // 2.0.18.006 band sweep (every mode): frequencies decoded within
        // this time are learned channels like focusChannels (lower
        // threshold, back-off not growing).
        double recentChannelSeconds = 21600.0;
    };

    using TelemetrySink = std::function<void(const CapturedFrame& frame, const DecodeResult& result)>;
    using SpectrumSink = std::function<void(const std::vector<float>& db, const std::vector<ChannelStatus>& channels)>;

    // Band sweep: called (on the pushing thread) when the receiver wants the
    // SDR tuned to a new centre. Samples pushed after it returns must come
    // from the new frequency; the front end drops what is still in flight.
    using RetuneSink = std::function<void(uint32_t centerHz)>;

    Receiver(Settings settings, TelemetrySink telemetry, SpectrumSink spectrum);

    void pushU8(const uint8_t* data, size_t length);
    void pushIq(const cf32* iq, size_t count);

    // Thread-safe: takes effect before the next block of samples.
    void setPinned(std::vector<uint32_t> pinned);

    // Sondes another SDR decodes (multi-SDR): no scan channel is opened
    // within 15 kHz of them, and open scan channels there are closed.
    // Pinned channels are kept. Replaces the previous list.
    void setYielded(std::vector<uint32_t> frequenciesHz);
    // 2.0.17.001 band sweep landing lock (stdin 'lock'): while a frequency
    // is locked the sweep stays on its segment (and goes there if it is on
    // another one); empty = sweep as usual. OpenWXSDR locks a sonde that
    // comes down near the station (detection.band_sweep.landing_pin) so the
    // last frames before the landing are not lost to the other segments.
    void setSweepLock(std::vector<uint32_t> frequenciesHz);
    bool sweepLocked() const { return !locked_.empty(); }
    // 2.0.18.005 (stdin 'focus'): new focus centres and phase lengths,
    // taken at the next phase change (empty = mode fixed from then on).
    void setFocus(std::vector<uint32_t> centersHz, double focusSeconds, double sweepSeconds);
    // In the focus phase on a focus centre (not on a sweep segment kept for
    // a sonde): the window core it receives, else {0, 0}.
    std::pair<uint32_t, uint32_t> focusCore() const;
    bool focusPhase() const { return inFocus_; }
    bool focusScheduled() const { return !focusMid_.empty(); }
    // 2.0.18.005 (stdin 'channels'): Settings::focusChannels, at once.
    void setFocusChannels(std::vector<uint32_t> frequenciesHz);
    void setAutoScan(bool enabled);

    // Before the first push.
    void setRetuneSink(RetuneSink sink) { retuneSink_ = std::move(sink); }

    // IQ preservation (unidentified sonde detection): before the first push.
    // Every frame caught on a channel being recorded - accepted by a decoder
    // or not - also goes to the raw sink, as evidence for later decoding.
    using RawSink = std::function<void(const CapturedFrame& frame, DecodeStatus status)>;
    void setIqBank(std::shared_ptr<IqBank> bank) { iq_ = std::move(bank); }
    void setRawSink(RawSink sink) { rawSink_ = std::move(sink); }
    IqBank* iqBank() const { return iq_.get(); }

    // The centre the receiver is tuned to now (moves with the band sweep).
    uint32_t centerHz() const { return settings_.centerHz; }
    bool sweeping() const { return sweepMid_.size() > 1; }
    // Within the configured band (Settings::bandLowHz..bandHighHz), with
    // `slackHz` either side for a peak estimate.
    bool inBand(uint32_t frequencyHz, uint32_t slackHz = 0) const;
    // On a focus centre: the sweep segment nearest it (gain, SNR table).
    size_t sweepSegment() const { return sweepIndex_; }
    size_t sweepSegmentCount() const { return sweepMid_.size(); }

    std::vector<ChannelStatus> channels() const;
    double seconds() const;

    const Settings& settings() const { return settings_; }

private:
    struct ChannelState {
        bool pinned = false;
        double openedAt = 0.0;
        double lastDecodeAt = -1.0;
        float openSnrDb = 0.0f;        // the peak that made the scan open it
        uint32_t frames = 0;
        uint32_t decoded = 0;
        uint32_t heard = 0;
        Family family = Family::Unknown;
        std::string serial;
        bool duplicate = false;        // decodes a sonde another channel already has
        bool outOfBand = false;        // decodes a sonde outside 400.01-405.99 MHz
        float offsetHz = 0.0f;         // carrier offset at the last decode
        uint32_t sondeHz = 0;
        double resumedAt = -1.0;       // band sweep: reopened on returning to its segment
        uint32_t pinnedAs = 0;         // the frequency it was pinned on (it may follow the carrier)
        bool knownCarrier = false;     // near a carrier that opened before without a decode
        bool iqTriggered = false;      // the automatic IQ trigger fired for this channel
        bool iqLimited = false;        // ... and was limited when a decoder started
        std::unique_ptr<DecoderManager> decoders;
    };

    void decode(const CapturedFrame& frame);
    void scan();
    void open(uint32_t frequencyHz, bool pinned);
    void close(uint32_t frequencyHz);
    void retire(uint32_t frequencyHz, double now);
    void iqOpened(uint32_t frequencyHz);
    void iqClosed(uint32_t frequencyHz, const char* why);
    void iqTriggers(double now);
    bool sweepStep(double now);
    void followPinnedCarriers(double now);
    bool hasPin(uint32_t pinHz) const;
    size_t segmentOf(uint32_t frequencyHz) const;
    bool inSegment(uint32_t frequencyHz) const;
    void retuneTo(size_t segment, double now);
    void focusTo(size_t stop, double now);
    void hop(uint32_t centerHz, double now);
    size_t sweepSegmentOf(uint32_t frequencyHz) const;
    bool coveredBy(uint32_t stopHz, int sweepSeg, uint32_t frequencyHz) const;
    void buildFocusStops(double now);
    bool phaseStep(double now);
    bool nearChannel(uint32_t frequencyHz, uint32_t spacingHz) const;
    std::vector<ChannelStatus> statusLocked() const;

    Settings settings_;
    TelemetrySink telemetrySink_;
    SpectrumSink spectrumSink_;

    Engine engine_;
    Spectrum spectrum_;

    mutable std::mutex mutex_;
    std::map<uint32_t, ChannelState> channels_;
    struct Cooldown {
        double until = 0.0;            // scan ignores the carrier until then
        unsigned strikes = 0;          // opened and closed with no decode, in a row
        float snrDb = 0.0f;            // how strong it was the last time
    };
    std::map<uint32_t, Cooldown>::iterator cooldownNear(uint32_t frequencyHz);
    std::map<uint32_t, Cooldown>::iterator knownCarrierNear(uint32_t frequencyHz);

    std::map<uint32_t, Cooldown> cooldown_;       // frequency -> back-off state
    std::map<std::string, uint32_t> framesPerSerial_;
    std::vector<CapturedFrame> pending_;
    std::vector<cf32> scratch_;
    uint64_t samples_ = 0;

    bool pinnedChanged_ = false;
    std::vector<uint32_t> nextPinned_;
    bool yieldedChanged_ = false;
    std::vector<uint32_t> nextYielded_;
    std::vector<uint32_t> yielded_;
    bool lockedChanged_ = false;
    std::vector<uint32_t> nextLocked_;
    std::vector<uint32_t> locked_;
    bool isYielded(uint32_t frequencyHz, uint32_t sondeHz = 0) const;

    std::shared_ptr<IqBank> iq_;
    RawSink rawSink_;
    std::map<uint32_t, double> iqAutoDone_;   // carrier -> when it was last auto-recorded

    // Band sweep.
    RetuneSink retuneSink_;
    std::vector<uint32_t> sweepMid_;
    std::vector<unsigned> sweepVisits_;
    size_t sweepIndex_ = 0;
    double segmentSince_ = 0.0;
    std::map<uint32_t, ChannelState> parked_;     // decoded channels of the other segments

    // 2.0.18.005 sweep focus (Settings::focusCenters).
    struct Stop {
        uint32_t centerHz = 0;
        int sweepSegment = -1;         // -1 = a focus centre, else the sweep segment kept for a sonde
    };
    std::vector<uint32_t> focusMid_;
    double focusS_ = 240.0;
    double focusSweepS_ = 60.0;
    uint32_t focusHalf_ = 0;
    bool focusChanged_ = false;
    bool channelsChanged_ = false;
    std::vector<uint32_t> nextChannels_;
    bool focusChannelNear(uint32_t frequencyHz) const;
    std::map<uint32_t, double> recent_;  // 2.0.18.006 decoded sonde frequency -> last frame
    void park(uint32_t frequencyHz);
    bool adoptParked(uint32_t frequencyHz);
    std::vector<uint32_t> nextFocus_;
    double nextFocusS_ = 240.0, nextFocusSweepS_ = 60.0;
    bool inFocus_ = false;
    double phaseSince_ = 0.0;
    std::vector<Stop> stops_;          // the focus phase's rotation
    size_t stopIndex_ = 0;
    size_t sweepCursor_ = 0;           // the sweep phase resumes where the last one stopped
};

SondeType sondeTypeOf(Family family);

// Where the SDR is tuned first: with a sweep schedule (focusCenters) the
// first focus centre, else with a band sweep the segment midpoint nearest
// centerHz, else centerHz.
uint32_t sweepStartHz(const Receiver::Settings& settings);

}  // namespace owx
