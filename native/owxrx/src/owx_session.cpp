// owx_session.cpp - the owxrx receiver as a library (libowxcore, owx_api.h).
//
// Everything owxrx did in main.cpp up to 2.0.17-win.007, now per session so
// several SDRs can run in one process (Android) and the executable is only
// a thin front-end (main.cpp: stdin commands, stdout lines). Output lines,
// commands and options are unchanged:
//
//   {"type":"frame", ...}    a decoded frame (telemetry)
//   {"type":"status", ...}   channels, noise floor and spectrum, every 0.5 s
//   {"type":"info"|"warning"|"error", "msg":...}
//   {"type":"iq"|"raw", ...} IQ preservation (--iq-dir)
//
// Commands (owx_session_command, owxrx's stdin):
//
//   pin <Hz> [<Hz> ...]      channels that stay open (empty = none)
//   yield <Hz> [<Hz> ...]    sondes another SDR decodes: no scan channel there
//   lock <Hz> [<Hz> ...]     band sweep stays on the segment of these (empty = sweep)
//   focus <focus_s> <sweep_s> [<Hz> ...]   2.0.18.005 sweep focus centres (empty = fixed sweep)
//   channels [<Hz> ...]      2.0.18.005 learned sonde channels: lower threshold, short back-off
//   gain <dB>|auto
//   scan on|off
//   record <Hz> <seconds> [reason]   IQ of the channel there (0 s = until it closes)
//   record_stop <Hz>
//   quit
//
// Input: an RTL-SDR (--serial / --index, Android: --fd), an Airspy / Airspy
// Mini (--airspy, --serial hex or --fd), or recorded samples from stdin
// (--stdin) or a file (--input FILE), cu8 / ci8 / ci16.
//
// A recording replays with
//   owxrx --stdin --format ci8 --rate <rate> --iq-scale <scale> --freq <Hz> --pin <Hz> < x.sigmf-data

#ifdef _WIN32
// Windows (owxrx.exe): binary stdin for --stdin recordings, console control
// events instead of SIGTERM/SIGPIPE.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#endif

#include <rtl-sdr.h>
#ifdef OWX_USB_ADOPT
#include "android/usb_adopt.h"  // Android: librtlsdr opens the descriptor the app got
#endif
#ifdef OWX_HAVE_AIRSPY
#include <libairspy/airspy.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <memory>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <stdexcept>
#include <vector>

#include "../include/owx_api.h"
#include "../core/receiver/gain_policy.h"
#include "../core/receiver/receiver.h"
#include "../core/receiver/snr_meter.h"
#include "../core/engine/channel.h"

bool rs92LoadEphemeris(const char* file);

using namespace owx;

namespace {

#if defined(_WIN32)
constexpr const char* VERSION = "2.0.18.009-win";
#elif defined(__ANDROID__)
constexpr const char* VERSION = "2.0.18.009-android";
#else
constexpr const char* VERSION = "2.0.18.009";
#endif

// About two seconds of 2.4 Msps in 256 KiB buffers; on overflow the oldest
// buffer is dropped, the decoders cope with a gap better than with lag.
constexpr size_t QUEUE_LIMIT = 40;
constexpr uint32_t BUFFER_COUNT = 12;
constexpr uint32_t BUFFER_LENGTH = 16 * 32 * 512;

// The spectrum in the status line: at most this many bins (peak hold above
// that), averaged over all spectra since the last one sent. The scan works on
// the receiver's own spectrum and is not affected.
constexpr size_t SPECTRUM_BINS = 1024;

struct Options {
    std::string serial;
    int index = -1;
    bool fromStdin = false;
    Receiver::Settings rx;
    int gainTenthsDb = -1;
    int ppm = 0;
    bool biasTee = false;
    std::string ephemeris;
    std::string device = "rtlsdr";
    unsigned spectrumEvery = 2;      // status lines carry the spectrum every n-th time
    double gainCheckSeconds = 60.0;  // overload check interval, 0 = off
    bool airspy = false;
    int airspyGains[3] = {14, 12, 10};   // LNA 0-14, mixer 0-15, VGA 0-15
    uint32_t sweepLowHz = 0;         // band sweep range, 0 = off
    uint32_t sweepHighHz = 0;
    IqSettings iq;                   // IQ preservation, iq.dir empty = off
    std::string inputFormat = "cu8"; // --stdin: cu8 | ci8 | ci16
    double inputScale = 127.5;       // --stdin ci8/ci16: stored value per 1.0
    std::string commandsFile;        // --stdin: commands from this file / pipe
    std::string inputFile;           // --input: samples from this file instead of stdin
    int usbFd = -1;                  // --fd: USB device opened by the app (Android)
    SnrMeter::Settings snr;          // SNR measurement + calibration (2.0.16.026)
    std::vector<SnrMeter::Floor> snrFloors;   // --snr-floors: learned table from disk
    bool snrLegacy = false;          // --snr-legacy: SNR as before 2.0.16.026
    unsigned snrTableEvery = 20;     // status lines carry the calibration table every n-th time
};

// --- session state -----------------------------------------------------------

// Everything one owxrx run owns; before 2.0.17.008 these were globals of the
// process. Commands come from any thread (stdin reader, Python, JNI) and go
// to the receiver while it runs; before that they wait in `pending`.
struct Session {
    Options opt;
    std::atomic<bool> stopping{false};
    bool ran = false;
    int exitCode = 0;                    // 3 when the SDR stopped streaming

    owx_line_fn sink = nullptr;
    void* user = nullptr;
    std::mutex outLock;

    std::mutex spectrumLock;
    std::vector<float> lastSpectrum;
    uint32_t lastSpectrumCenterHz = 0;   // where the SDR was tuned for it (band sweep)
    float noiseFloorDb = -120.0f;
    SnrMeter snrMeter;                   // guarded by spectrumLock
    std::atomic<int> currentGainTenths{-1};   // tuner gain now (-1 AGC), key of the SNR table

    // onSpectrum's running average (DSP thread only)
    unsigned statusCount = 0;
    std::vector<double> powerSum;        // linear power since the last spectrum sent
    unsigned sums = 0;
    uint32_t sumCenterHz = 0;

    std::mutex commandLock;
    Receiver* receiver = nullptr;        // set while the receiver runs
    std::function<void(const std::string&)> gain;
    std::function<void()> wake;
    std::vector<std::string> pending;    // commands before the receiver is up
};

// --- JSON output ------------------------------------------------------------

std::string esc(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (static_cast<unsigned char>(c) < 0x20) { out += ' '; }
        else { out += c; }
    }
    return out;
}

void num(std::ostringstream& o, const char* key, double v, int prec) {
    if (!std::isfinite(v)) { return; }
    o << ",\"" << key << "\":";
    o.setf(std::ios::fixed);
    o.precision(prec);
    o << v;
}

void emit(Session& s, const std::string& line) {
    std::lock_guard<std::mutex> lock(s.outLock);
    if (s.sink) { s.sink(s.user, line.c_str(), line.size()); }
}

void message(Session& s, const char* type, const std::string& msg) {
    emit(s, std::string("{\"type\":\"") + type + "\",\"msg\":\"" + esc(msg) + "\"}");
}

double unixNow() {
    using namespace std::chrono;
    return duration_cast<duration<double>>(system_clock::now().time_since_epoch()).count();
}

// --- spectrum helpers ---------------------------------------------------------

float median(std::vector<float> v) {
    if (v.empty()) { return -120.0f; }
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

// Before 2.0.16.026 (--snr-legacy): the peak of the latest spectrum within
// +-6 kHz of a channel minus the median of the whole window.
float legacySnrAt(const Session& s, uint32_t frequencyHz, double sampleRate) {
    const std::vector<float>& lastSpectrum = s.lastSpectrum;
    if (lastSpectrum.empty()) { return NAN; }
    const double binHz = sampleRate / static_cast<double>(lastSpectrum.size());
    const double offset = static_cast<double>(frequencyHz) - static_cast<double>(s.lastSpectrumCenterHz);
    if (std::fabs(offset) > sampleRate / 2.0) { return NAN; }   // not in this segment
    const long centre = static_cast<long>(lastSpectrum.size() / 2) + std::lround(offset / binHz);
    const long span = std::max(1L, std::lround(6000.0 / binHz));
    float best = -200.0f;
    for (long i = centre - span; i <= centre + span; ++i) {
        if (i >= 0 && i < static_cast<long>(lastSpectrum.size())) { best = std::max(best, lastSpectrum[i]); }
    }
    return best > -200.0f ? best - s.noiseFloorDb : NAN;
}

// What OpenWXSDR shows as SNR: the sonde's peak (around channel + AFC
// offset, averaged within the visit) above the learned noise floor of this
// segment and gain, plus the SDR's calibration offsets (SnrMeter).
// `calibrated` false: without the offsets (overload protection).
float snrAt(Session& s, uint32_t frequencyHz, double carrierOffsetHz = 0.0, bool calibrated = true) {
    std::lock_guard<std::mutex> lock(s.spectrumLock);
    if (s.opt.snrLegacy) { return legacySnrAt(s, frequencyHz, s.opt.rx.sampleRate); }
    return s.snrMeter.snr(frequencyHz, carrierOffsetHz, calibrated);
}

// The open channels as GainPolicy judges them: frames caught, frames that
// decoded at all (a duplicate of another channel counts), SNR.
std::vector<GainPolicy::Channel> gainProbe(const Receiver& receiver, Session& s) {
    std::vector<GainPolicy::Channel> out;
    for (const ChannelStatus& c : receiver.channels()) {
        if (c.parked) { continue; }
        out.push_back({c.frequencyHz, c.frames, c.heard, snrAt(s, c.frequencyHz, c.carrierOffsetHz, false)});
    }
    return out;
}

// --- sinks ------------------------------------------------------------------

void onFrame(Session& s, const CapturedFrame& frame, const DecodeResult& r) {
    const Options& opt = s.opt;
    // Only frames a decoder accepted reach OpenWXSDR; the rest is counted in
    // the channel status.
    if (!decodeStatusIsValid(r.status)) { return; }
    const SondeTelemetry& t = r.telemetry;
    if (t.serial[0] == '\0') { return; }

    std::ostringstream o;
    o << "{\"type\":\"frame\",\"device\":\"" << esc(opt.device) << "\"";
    num(o, "time", unixNow(), 3);
    o << ",\"freq\":" << frame.frequencyHz;
    if (frame.sondeHz) { o << ",\"sonde_freq\":" << frame.sondeHz; }
    o << ",\"family\":\"" << familyName(frame.family) << "\"";
    o << ",\"sonde_type\":\"" << sondeTypeName(t.type) << "\"";
    o << ",\"subtype\":\"" << esc(sondeTelemetryTypeName(t)) << "\"";
    o << ",\"status\":\"" << decodeStatusText(r.status) << "\"";
    o << ",\"serial\":\"" << esc(t.serial) << "\"";
    o << ",\"frame\":" << t.frameNumber;
    o << ",\"rx_frames\":" << t.receivedFrames;
    if (t.encrypted) { o << ",\"encrypted\":true"; }
    o << ",\"position_valid\":" << (r.status == DecodeStatus::Valid ? "true" : "false");
    if (r.status == DecodeStatus::Valid) {
        num(o, "lat", t.latitude, 6);
        num(o, "lon", t.longitude, 6);
        num(o, "alt", t.altitudeMetres, 1);
        num(o, "vel_h", t.horizontalSpeedMps, 2);
        num(o, "vel_v", t.verticalSpeedMps, 2);
        num(o, "heading", t.headingDegrees, 1);
    }
    if (t.satellites > 0) { o << ",\"sats\":" << static_cast<int>(t.satellites); }
    num(o, "temp", t.temperatureC, 2);
    num(o, "humidity", t.humidityPercent, 1);
    num(o, "pressure", t.pressureHpa, 2);
    num(o, "batt", t.batteryVoltage, 2);
    if (t.burstTimerS >= 0) { o << ",\"burst_timer\":" << t.burstTimerS; }
    // The sonde's own time, as sent, with its milliseconds (2.0.18.007):
    // "utc" Unix seconds.mmm, "time_ref" GPS / UTC when the family says.
    if (t.utcSeconds > 0) {
        char ts[24];
        snprintf(ts, sizeof(ts), "%lu.%03u", static_cast<unsigned long>(t.utcSeconds),
                 static_cast<unsigned>(t.utcMillis % 1000));
        o << ",\"utc\":" << ts;
        if (t.timeRef == SondeTelemetry::TIME_REF_GPS) { o << ",\"time_ref\":\"GPS\""; }
        else if (t.timeRef == SondeTelemetry::TIME_REF_UTC) { o << ",\"time_ref\":\"UTC\""; }
    }
    if (t.powerOnUtc > 0) { o << ",\"power_on\":" << t.powerOnUtc; }
    num(o, "rssi", frame.rssiDb, 1);
    num(o, "snr", snrAt(s, frame.frequencyHz, frame.carrierOffsetHz), 1);
    num(o, "sync_q", frame.syncQuality, 2);
    o << ",\"fec\":" << static_cast<int>(t.correctedErrors);
    o << "}";
    emit(s, o.str());
}

struct SweepInfo {
    bool on = false;
    size_t segment = 0;
    size_t segments = 0;
    bool locked = false;
    bool scheduled = false;          // 2.0.18.005 focus schedule (dynamic / ai)
    bool focus = false;              // ... in its focus phase
    uint32_t focusLow = 0, focusHigh = 0;   // on a focus centre: the window core it receives
};

void onSpectrum(Session& s, const std::vector<float>& db, const std::vector<ChannelStatus>& channels,
                uint64_t dropped, uint32_t centerHz, SweepInfo sweep = {}) {
    const Options& opt = s.opt;
    unsigned& count = s.statusCount;
    std::vector<double>& powerSum = s.powerSum;
    unsigned& sums = s.sums;
    uint32_t& sumCenterHz = s.sumCenterHz;
    if (powerSum.size() != db.size() || sumCenterHz != centerHz) {
        powerSum.assign(db.size(), 0.0);   // a new segment: start the average again
        sums = 0;
        sumCenterHz = centerHz;
    }
    for (size_t i = 0; i < db.size(); ++i) { powerSum[i] += std::pow(10.0, db[i] / 10.0); }
    ++sums;
    {
        std::lock_guard<std::mutex> lock(s.spectrumLock);
        s.lastSpectrum = db;
        s.lastSpectrumCenterHz = centerHz;
        s.noiseFloorDb = median(db);
        const uint32_t segmentHz = sweep.on && sweep.segment < opt.rx.sweepSegments.size()
                                       ? opt.rx.sweepSegments[sweep.segment] : centerHz;
        s.snrMeter.update(db, centerHz, opt.rx.sampleRate, segmentHz, s.currentGainTenths.load(), sweep.on);
    }

    std::ostringstream o;
    o << "{\"type\":\"status\",\"device\":\"" << esc(opt.device) << "\"";
    num(o, "time", unixNow(), 3);
    o << ",\"center\":" << centerHz << ",\"rate\":" << static_cast<uint32_t>(opt.rx.sampleRate);
    if (sweep.on) {
        o << ",\"sweep\":{\"segment\":" << sweep.segment << ",\"segments\":" << sweep.segments
          << ",\"low\":" << opt.sweepLowHz << ",\"high\":" << opt.sweepHighHz
          << (sweep.locked ? ",\"locked\":true" : "");
        if (sweep.scheduled) {
            o << ",\"phase\":\"" << (sweep.focus ? "focus" : "sweep") << "\"";
            if (sweep.focusHigh > sweep.focusLow) {
                o << ",\"focus_low\":" << sweep.focusLow << ",\"focus_high\":" << sweep.focusHigh;
            }
        }
        o << "}";
    }
    num(o, "noise_db", s.noiseFloorDb, 1);
    if (!opt.snrLegacy) {
        std::lock_guard<std::mutex> lock(s.spectrumLock);
        SnrMeter& snrMeter = s.snrMeter;
        // The SNR reference now and, every n-th line, the whole calibration
        // table (OpenWXSDR keeps it per SDR in data/snr_calibration.json).
        if (snrMeter.ready()) { num(o, "snr_floor", snrMeter.floorDb(), 1); }
        if (count % opt.snrTableEvery == 0) {
            o << ",\"snr_cal\":[";
            bool first = true;
            for (const SnrMeter::Floor& f : snrMeter.table()) {
                if (!first) { o << ","; }
                first = false;
                o << "{\"seg\":" << f.segmentHz << ",\"gain\":" << f.gainTenths;
                num(o, "floor", f.db, 2);
                o << ",\"n\":" << f.spectra << "}";
            }
            o << "]";
        }
    }
    o << ",\"dropped\":" << dropped;
    o << ",\"channels\":[";
    for (size_t i = 0; i < channels.size(); ++i) {
        const ChannelStatus& c = channels[i];
        if (i) { o << ","; }
        o << "{\"freq\":" << c.frequencyHz;
        if (!c.parked) {
            num(o, "power", c.powerDb, 1);
            num(o, "snr", snrAt(s, c.frequencyHz, c.carrierOffsetHz), 1);
        }
        o << ",\"pinned\":" << (c.pinned ? "true" : "false");
        if (c.parked) { o << ",\"parked\":true"; }
        if (c.pinHz) { o << ",\"pin\":" << c.pinHz; }
        if (!c.parked) { num(o, "offset", c.carrierOffsetHz, 0); }
        o << ",\"frames\":" << c.frames << ",\"decoded\":" << c.decoded;
        num(o, "since", c.secondsSinceDecode, 1);
        o << ",\"family\":\"" << familyName(c.family) << "\"";
        o << ",\"serial\":\"" << esc(c.serial) << "\"";
        if (c.sondeHz) { o << ",\"sonde_freq\":" << c.sondeHz; }
        o << "}";
    }
    o << "]";

    if (++count % opt.spectrumEvery == 0 && !db.empty()) {
        const size_t group = std::max<size_t>(1, db.size() / SPECTRUM_BINS);
        const double binHz = opt.rx.sampleRate / static_cast<double>(db.size());
        o << ",\"spectrum\":{\"start\":" << static_cast<int64_t>(centerHz - opt.rx.sampleRate / 2.0);
        o << ",\"step\":" << binHz * group << ",\"db\":[";
        for (size_t i = 0; i < db.size(); i += group) {
            float peak = -200.0f;
            for (size_t k = i; k < i + group && k < db.size(); ++k) {
                peak = std::max(peak, static_cast<float>(10.0 * std::log10(powerSum[k] / sums + 1e-14)));
            }
            if (i) { o << ","; }
            o << static_cast<int>(std::lround(peak * 10.0f)) / 10.0;
        }
        o << "]}";
        std::fill(powerSum.begin(), powerSum.end(), 0.0);
        sums = 0;
    }
    o << "}";
    emit(s, o.str());
}

// --- dongle -----------------------------------------------------------------

// Sample buffers from the SDR's callback thread to the DSP thread. Over the
// limit the oldest buffer is dropped. After a retune (band sweep) the queue
// is emptied and the next `skip` samples - still in flight from the old
// frequency - are thrown away.
template <typename T>
struct Queue {
    Queue(size_t limitElements, const std::atomic<bool>& stop) : limit(limitElements), stopping(stop) {}

    void push(const T* data, size_t length) {
        if (stopping) { return; }
        {
            std::lock_guard<std::mutex> guard(lock);
            if (skip >= length) { skip -= length; return; }
            data += skip;
            length -= skip;
            skip = 0;
            while (!buffers.empty() && queued + length > limit) {
                queued -= buffers.front().size();
                buffers.pop_front();
                ++dropped;
            }
            buffers.emplace_back(data, data + length);
            queued += length;
        }
        ready.notify_one();
    }

    // False after 200 ms without data (to check `stopping`).
    bool pop(std::vector<T>& out) {
        std::unique_lock<std::mutex> guard(lock);
        ready.wait_for(guard, std::chrono::milliseconds(200), [&] { return stopping || !buffers.empty(); });
        if (buffers.empty()) { return false; }
        out = std::move(buffers.front());
        buffers.pop_front();
        queued -= out.size();
        return true;
    }

    void flush(size_t skipElements) {
        std::lock_guard<std::mutex> guard(lock);
        buffers.clear();
        queued = 0;
        skip = skipElements;
    }

    std::mutex lock;
    std::condition_variable ready;
    std::deque<std::vector<T>> buffers;
    size_t queued = 0;
    size_t limit;
    size_t skip = 0;
    std::atomic<uint64_t> dropped{0};
    const std::atomic<bool>& stopping;
};

void onSamples(unsigned char* buffer, uint32_t length, void* context) {
    static_cast<Queue<uint8_t>*>(context)->push(buffer, length);
}

int nearestGain(rtlsdr_dev_t* dev, int tenths) {
    const int count = rtlsdr_get_tuner_gains(dev, nullptr);
    if (count <= 0) { return tenths; }
    std::vector<int> gains(static_cast<size_t>(count));
    rtlsdr_get_tuner_gains(dev, gains.data());
    return *std::min_element(gains.begin(), gains.end(),
                             [tenths](int a, int b) { return std::abs(a - tenths) < std::abs(b - tenths); });
}

void setGain(Session& s, rtlsdr_dev_t* dev, int tenths) {
    if (tenths < 0) {
        rtlsdr_set_tuner_gain_mode(dev, 0);
        s.currentGainTenths = -1;
    } else {
        rtlsdr_set_tuner_gain_mode(dev, 1);
        const int g = nearestGain(dev, tenths);
        rtlsdr_set_tuner_gain(dev, g);
        s.currentGainTenths = g;
    }
}

// Overload protection (GainPolicy). A sonde next to the antenna (launch
// site, desk test) overdrives the tuner: the wanted sonde no longer decodes
// and intermodulation opens spur channels across the window. The samples are
// watched for ADC clipping and the channels for a strong signal whose frames
// do not decode; either steps the tuner gain down at once, rechecked every
// 5 s. Once no strong signal is left it steps back up one notch per check
// interval to the configured gain. With --sweep every segment keeps its own
// gain (SegmentGains): a hop sets the gain of the segment it lands on.
class GainGuard {
public:
    GainGuard(Session& session, rtlsdr_dev_t* dev, int configuredTenths, double intervalSeconds,
              std::vector<uint32_t> segments = {})
        : session_(session),
          dev_(dev),
          segments_(std::move(segments)),
          policy_(tunerGains(dev), configuredTenths, intervalSeconds, std::max<size_t>(1, segments_.size())) {}

    bool enabled() const { return policy_.enabled(); }

    // Band sweep hop (from the retune sink, DSP thread): switch to the
    // segment's own gain and forget the counters of the old frequency.
    void retuned(uint32_t centerHz) {
        std::lock_guard<std::mutex> lock(mutex_);
        clipped_ = 0;
        samples_ = 0;
        peak_ = 0;
        if (segments_.size() < 2 || !enabled()) { return; }
        size_t best = 0;
        for (size_t i = 1; i < segments_.size(); ++i) {
            if (std::llabs(static_cast<long long>(segments_[i]) - centerHz) <
                std::llabs(static_cast<long long>(segments_[best]) - centerHz)) { best = i; }
        }
        if (policy_.switchTo(best, now())) { setGain(session_, dev_, policy_.currentTenths()); }
    }

    // The channels to judge, read at each check.
    void setProbe(std::function<std::vector<GainPolicy::Channel>()> probe) { probe_ = std::move(probe); }

    // From the stdin 'gain' command: a new configured gain, applied as is.
    void configure(int tenths) {
        std::lock_guard<std::mutex> lock(mutex_);
        policy_.configure(tenths, now());
        setGain(session_, dev_, tenths);
    }

    void feed(const uint8_t* data, size_t length) {
        if (!enabled()) { return; }
        uint64_t clipped = 0;
        int peak = peak_;
        for (size_t i = 0; i < length; ++i) {
            const int v = data[i];
            clipped += (v == 0 || v == 255) ? 1 : 0;
            const int d = v >= 128 ? v - 128 : 127 - v;
            if (d > peak) { peak = d; }
        }
        clipped_ += clipped;
        samples_ += length;
        peak_ = peak;

        const double t = now();
        if (t >= policy_.policy().nextCheck()) { check(t); }
    }

private:
    static std::vector<int> tunerGains(rtlsdr_dev_t* dev) {
        std::vector<int> gains;
        const int count = rtlsdr_get_tuner_gains(dev, nullptr);
        if (count > 0) {
            gains.resize(static_cast<size_t>(count));
            rtlsdr_get_tuner_gains(dev, gains.data());
            std::sort(gains.begin(), gains.end());
        }
        return gains;
    }

    static double now() {
        using namespace std::chrono;
        return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
    }

    void check(double t) {
        std::lock_guard<std::mutex> lock(mutex_);
        const double clipShare = samples_ ? static_cast<double>(clipped_) / static_cast<double>(samples_) : 0.0;
        const int peak = peak_;
        clipped_ = 0;
        samples_ = 0;
        peak_ = 0;
        const GainPolicy::Decision d =
            policy_.policy().check(t, clipShare, peak, probe_ ? probe_() : std::vector<GainPolicy::Channel>{});
        if (d.change) {
            setGain(session_, dev_, d.tenths);
            if (segments_.size() > 1) {
                char where[48];
                std::snprintf(where, sizeof(where), "segment %.3f MHz: ", segments_[policy_.active()] / 1e6);
                message(session_, "info", where + d.message);
            } else {
                message(session_, "info", d.message);
            }
        }
    }

    Session& session_;
    rtlsdr_dev_t* dev_;
    std::vector<uint32_t> segments_;
    SegmentGains policy_;
    std::function<std::vector<GainPolicy::Channel>()> probe_;
    uint64_t clipped_ = 0;
    uint64_t samples_ = 0;
    int peak_ = 0;
    std::mutex mutex_;
};

std::vector<uint32_t> parseList(std::istringstream& in) {
    std::vector<uint32_t> out;
    std::string word;
    while (in >> word) {
        const double v = std::atof(word.c_str());
        if (v > 0) { out.push_back(static_cast<uint32_t>(v < 1e4 ? v * 1e6 : v)); }  // MHz or Hz
    }
    return out;
}

SweepInfo sweepInfo(const Receiver& r) {
    SweepInfo s;
    s.on = r.sweeping();
    s.segment = r.sweepSegment();
    s.segments = r.sweepSegmentCount();
    s.locked = r.sweepLocked();
    s.scheduled = r.focusScheduled();
    s.focus = r.focusPhase();
    const auto core = r.focusCore();
    s.focusLow = core.first;
    s.focusHigh = core.second;
    return s;
}

void onIqEvent(Session& s, const IqEvent& e) {
    std::ostringstream o;
    o << "{\"type\":\"iq\",\"event\":\"" << e.event << "\"";
    num(o, "time", unixNow(), 3);
    o << ",\"freq\":" << e.frequencyHz << ",\"file\":\"" << esc(e.file) << "\"";
    if (!e.reason.empty()) { o << ",\"reason\":\"" << esc(e.reason) << "\""; }
    if (!e.why.empty()) { o << ",\"why\":\"" << esc(e.why) << "\""; }
    if (!e.message.empty()) { o << ",\"msg\":\"" << esc(e.message) << "\""; }
    if (e.event != "error") {
        o << ",\"format\":\"" << e.format << "\"";
        num(o, "rate", e.rate, 3);
        num(o, "scale", e.scale, 4);
        num(o, "pre_s", e.preSeconds, 2);
    }
    if (e.event == "stopped") {
        o << ",\"samples\":" << e.samples << ",\"segments\":[";
        for (size_t i = 0; i < e.segments.size(); ++i) {
            if (i) { o << ","; }
            o << "[" << e.segments[i].first << ",";
            o.setf(std::ios::fixed);
            o.precision(3);
            o << e.segments[i].second << "]";
            o.unsetf(std::ios::fixed);
        }
        o << "]";
    }
    o << "}";
    emit(s, o.str());
}

void onRawFrame(Session& s, const CapturedFrame& f, DecodeStatus status) {
    const Options& opt = s.opt;
    static const char* HEX = "0123456789abcdef";
    std::string hex;
    hex.reserve(f.bytes.size() * 2);
    for (uint8_t b : f.bytes) {
        hex += HEX[b >> 4];
        hex += HEX[b & 15];
    }
    std::ostringstream o;
    o << "{\"type\":\"raw\",\"device\":\"" << esc(opt.device) << "\"";
    num(o, "time", unixNow(), 3);
    o << ",\"freq\":" << f.frequencyHz << ",\"family\":\"" << familyName(f.family) << "\"";
    o << ",\"status\":\"" << decodeStatusText(status) << "\"";
    num(o, "offset", f.carrierOffsetHz, 0);
    num(o, "rssi", f.rssiDb, 1);
    num(o, "sync_q", f.syncQuality, 2);
    o << ",\"hex\":\"" << hex << "\"}";
    emit(s, o.str());
}

std::unique_ptr<Receiver> makeReceiver(Session& s, std::atomic<uint64_t>& dropped) {
    Options& opt = s.opt;
    // The spectrum sink reports the receiver's current centre; it only runs
    // inside a push, after the pointer is set.
    auto self = std::make_shared<Receiver*>(nullptr);
    auto receiver = std::make_unique<Receiver>(
        opt.rx, [&s](const CapturedFrame& f, const DecodeResult& r) { onFrame(s, f, r); },
        [&s, &dropped, self](const std::vector<float>& db, const std::vector<ChannelStatus>& ch) {
            onSpectrum(s, db, ch, dropped, (*self)->centerHz(), sweepInfo(**self));
        });
    *self = receiver.get();
    if (!opt.iq.dir.empty()) {
        auto bank = std::make_shared<IqBank>(opt.iq, opt.rx.sampleRate, opt.device,
                                             [&s](const IqEvent& e) { onIqEvent(s, e); });
        std::ostringstream info;
        info.setf(std::ios::fixed);
        info.precision(0);
        info << "IQ preservation: " << opt.iq.preSeconds << " s per channel at " << bank->rate() << " Hz "
             << (opt.iq.ci16 ? "ci16" : "ci8") << (opt.iq.wide ? " (wide)" : "") << " to " << opt.iq.dir;
        if (opt.iq.autoUndecodedSeconds > 0) { info << ", carriers without a frame after " << opt.iq.autoUndecodedSeconds << " s"; }
        if (opt.iq.recordAll) { info << ", every channel"; }
        message(s, "info", info.str());
        receiver->setIqBank(bank);
        receiver->setRawSink([&s](const CapturedFrame& f, DecodeStatus st) { onRawFrame(s, f, st); });
    }
    return receiver;
}

// One command line (owxrx's stdin, owx_session_command). Runs on the
// caller's thread; the receiver's setters are thread-safe. Caller holds
// s.commandLock and s.receiver is set.
void applyCommand(Session& s, const std::string& raw) {
    Receiver& receiver = *s.receiver;
    std::string line = raw;
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }   // CRLF from a Windows pipe
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd == "pin") {
        receiver.setPinned(parseList(in));
    } else if (cmd == "yield") {
        receiver.setYielded(parseList(in));
    } else if (cmd == "lock") {
        receiver.setSweepLock(parseList(in));
    } else if (cmd == "focus") {
        // focus <focus_s> <sweep_s> [<Hz> ...]: taken at the next phase change.
        double focusS = 240.0, sweepS = 60.0;
        in >> focusS >> sweepS;
        receiver.setFocus(parseList(in), focusS, sweepS);
    } else if (cmd == "channels") {
        receiver.setFocusChannels(parseList(in));
    } else if (cmd == "gain") {
        std::string v;
        in >> v;
        if (s.gain) { s.gain(v); }
    } else if (cmd == "scan") {
        std::string v;
        in >> v;
        receiver.setAutoScan(v != "off");
    } else if (cmd == "record" || cmd == "record_stop") {
        double hz = 0.0, seconds = 0.0;
        in >> hz;
        if (cmd == "record") { in >> seconds; }
        std::string reason;
        std::getline(in, reason);
        reason.erase(0, reason.find_first_not_of(' '));
        IqBank* bank = receiver.iqBank();
        const uint32_t f = static_cast<uint32_t>(hz < 1e4 ? hz * 1e6 : hz);
        bool ok = false;
        if (bank && bank->enabled()) {
            ok = cmd == "record" ? bank->record(f, seconds, reason.empty() ? "command" : reason)
                                 : bank->stop(f, "stop");
        }
        if (!ok) {
            message(s, "warning", cmd + " " + std::to_string(f) + ": " +
                                      (bank && bank->enabled() ? "no channel (or not recording) within 15 kHz"
                                                               : "IQ preservation is off (--iq-dir)"));
        }
    }
}

// "quit" from anywhere, the rest to the receiver - or kept until it runs.
void command(Session& s, const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    in >> cmd;
    if (cmd.empty()) { return; }
    if (cmd == "quit") {
        s.stopping = true;
        std::lock_guard<std::mutex> lock(s.commandLock);
        if (s.wake) { s.wake(); }
        return;
    }
    std::lock_guard<std::mutex> lock(s.commandLock);
    if (s.receiver) {
        applyCommand(s, line);
    } else if (s.pending.size() < 256) {
        s.pending.push_back(line);
    }
}

// While it lives the receiver takes commands (and the ones that came early).
// Declared after the receiver and the gain guard, so it detaches first.
class CommandTarget {
public:
    CommandTarget(Session& s, Receiver& receiver, std::function<void(const std::string&)> gain,
                  std::function<void()> wake)
        : s_(s) {
        std::lock_guard<std::mutex> lock(s_.commandLock);
        s_.receiver = &receiver;
        s_.gain = std::move(gain);
        s_.wake = std::move(wake);
        for (const std::string& line : s_.pending) { applyCommand(s_, line); }
        s_.pending.clear();
    }
    ~CommandTarget() {
        std::lock_guard<std::mutex> lock(s_.commandLock);
        s_.receiver = nullptr;
        s_.gain = nullptr;
        s_.wake = nullptr;
    }
    CommandTarget(const CommandTarget&) = delete;
    CommandTarget& operator=(const CommandTarget&) = delete;

private:
    Session& s_;
};

void sweepMessage(Session& s, const Receiver& receiver) {
    const Options& opt = s.opt;
    if (!receiver.sweeping()) { return; }
    std::ostringstream o;
    o.setf(std::ios::fixed);
    o.precision(3);
    o << "band sweep " << opt.sweepLowHz / 1e6 << "-" << opt.sweepHighHz / 1e6 << " MHz in "
      << receiver.sweepSegmentCount() << " segments:";
    for (uint32_t s : opt.rx.sweepSegments) { o << " " << s / 1e6; }
    o.precision(1);
    o << " MHz; dwell " << opt.rx.sweepDwellSeconds << " s, hold " << opt.rx.sweepHoldSeconds << " s";
    if (!opt.rx.focusCenters.empty()) {
        o.precision(3);
        o << "; focus";
        for (uint32_t c : opt.rx.focusCenters) { o << " " << c / 1e6; }
        o.precision(0);
        o << " MHz " << opt.rx.focusSeconds << " s / sweep " << opt.rx.focusSweepSeconds << " s";
    }
    message(s, "info", o.str());
}

int runDongle(Session& s) {
    Options& opt = s.opt;
    int index = opt.index;
#ifdef OWX_USB_ADOPT
    // usb_adopt.c hands one descriptor to the next rtlsdr_open(): one
    // session at a time from adopt to open.
    static std::mutex adoptLock;
    std::unique_lock<std::mutex> adopting(adoptLock, std::defer_lock);
#endif
    if (opt.usbFd >= 0) {
#ifdef OWX_USB_ADOPT
        // Android: the app opened the dongle (UsbManager); librtlsdr sees it
        // as the only device on the bus.
        adopting.lock();
        owx_usb_adopt_fd(opt.usbFd);
        index = 0;
#else
        message(s, "error", "--fd needs owxrx built with OWX_USB_ADOPT (Android)");
        return 4;
#endif
    } else if (!opt.serial.empty()) {
        index = rtlsdr_get_index_by_serial(opt.serial.c_str());
        if (index < 0) {
            message(s, "error", "no RTL-SDR with serial " + opt.serial);
            return 3;
        }
    }
    if (index < 0) { index = 0; }

    rtlsdr_dev_t* dev = nullptr;
    if (rtlsdr_open(&dev, static_cast<uint32_t>(index)) < 0 || dev == nullptr) {
        message(s, "error", "cannot open RTL-SDR #" + std::to_string(index) + " (in use or missing)");
        return 3;
    }
#ifdef OWX_USB_ADOPT
    if (adopting.owns_lock()) { adopting.unlock(); }
#endif
    rtlsdr_set_sample_rate(dev, static_cast<uint32_t>(opt.rx.sampleRate));
    if (opt.ppm != 0) { rtlsdr_set_freq_correction(dev, opt.ppm); }
    // The receiver starts in the segment nearest --freq, at its midpoint,
    // or with --focus (2.0.18.005) on the first focus centre.
    opt.rx.centerHz = sweepStartHz(opt.rx);
    if (rtlsdr_set_center_freq(dev, opt.rx.centerHz) < 0) {
        message(s, "error", "tuning to " + std::to_string(opt.rx.centerHz) + " Hz failed");
        rtlsdr_close(dev);
        return 3;
    }
    rtlsdr_set_agc_mode(dev, 0);
    setGain(s, dev, opt.gainTenthsDb);
    rtlsdr_set_bias_tee(dev, opt.biasTee ? 1 : 0);
    rtlsdr_reset_buffer(dev);

    char vendor[256] = {}, product[256] = {}, serial[256] = {};
    rtlsdr_get_usb_strings(dev, vendor, product, serial);
    message(s, "info", std::string("owxrx ") + VERSION + " on RTL-SDR #" + std::to_string(index) + " " + product +
                           " serial " + serial + ", " + std::to_string(opt.rx.centerHz) + " Hz");

    GainGuard gainGuard(s, dev, opt.gainTenthsDb, opt.gainCheckSeconds, opt.rx.sweepSegments);
    if (gainGuard.enabled()) {
        message(s, "info", "overload protection on, signal check every " +
                               std::to_string(static_cast<int>(opt.gainCheckSeconds)) + " s");
    }

    Queue<uint8_t> queue(QUEUE_LIMIT * BUFFER_LENGTH, s.stopping);
    std::unique_ptr<Receiver> receiver = makeReceiver(s, queue.dropped);
    // Band sweep: tune, then drop what libusb still holds from the old
    // frequency (all its buffers) plus 20 ms for the PLL to settle.
    receiver->setRetuneSink([&](uint32_t centerHz) {
        rtlsdr_set_center_freq(dev, centerHz);
        gainGuard.retuned(centerHz);
        queue.flush(static_cast<size_t>(BUFFER_COUNT) * BUFFER_LENGTH +
                    static_cast<size_t>(opt.rx.sampleRate * 0.02) * 2);
    });
    sweepMessage(s, *receiver);
    gainGuard.setProbe([&] { return gainProbe(*receiver, s); });

    std::atomic<bool> readerDone{false};
    std::thread reader([&] {
        const int r = rtlsdr_read_async(dev, onSamples, &queue, BUFFER_COUNT, BUFFER_LENGTH);
        readerDone = true;
        if (!s.stopping) {
            message(s, "error", "the dongle stopped streaming (" + std::to_string(r) + ")");
            s.exitCode = 3;
            s.stopping = true;
        }
        queue.ready.notify_all();
    });

    {
        CommandTarget commands(
            s, *receiver,
            [&](const std::string& v) {
                gainGuard.configure(v == "auto" ? -1 : static_cast<int>(std::lround(std::atof(v.c_str()) * 10.0)));
            },
            [&] { queue.ready.notify_all(); });

        std::vector<uint8_t> buffer;
        while (!s.stopping) {
            if (!queue.pop(buffer)) { continue; }
            gainGuard.feed(buffer.data(), buffer.size());
            receiver->pushU8(buffer.data(), buffer.size());
        }
    }

    while (!readerDone) {
        rtlsdr_cancel_async(dev);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    reader.join();
    rtlsdr_set_bias_tee(dev, 0);
    rtlsdr_close(dev);
    return s.exitCode;
}

#ifdef OWX_HAVE_AIRSPY
// Overload protection for the Airspy, like GainGuard for the RTL-SDR: on
// clipping the VGA, then the mixer, then the LNA step down at once; once the
// strong signal has gone they step back up, one step per check interval, in
// the reverse order to the configured gains.
class AirspyGuard {
public:
    AirspyGuard(Session& session, airspy_device* dev, const int configured[3], double intervalSeconds)
        : session_(session), dev_(dev), interval_(intervalSeconds) {
        for (int i = 0; i < 3; ++i) { configured_[i] = current_[i] = configured[i]; }
        nextCheck_ = now() + std::min(interval_, FAST_RECHECK_S);
    }

    bool enabled() const { return interval_ > 0.0; }

    void configure(const int gains[3]) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < 3; ++i) { configured_[i] = current_[i] = gains[i]; }
        apply(nullptr);
    }

    void apply(const char* why) {
        // SNR table key for an Airspy: 10000 + LNA*256 + mixer*16 + VGA.
        session_.currentGainTenths = 10000 + current_[0] * 256 + current_[1] * 16 + current_[2];
        airspy_set_lna_gain(dev_, static_cast<uint8_t>(current_[0]));
        airspy_set_mixer_gain(dev_, static_cast<uint8_t>(current_[1]));
        airspy_set_vga_gain(dev_, static_cast<uint8_t>(current_[2]));
        if (why) {
            message(session_, "info", std::string(why) + ": gain LNA/mixer/VGA " + std::to_string(current_[0]) + "/" +
                                          std::to_string(current_[1]) + "/" + std::to_string(current_[2]));
        }
    }

    void feed(const int16_t* data, size_t length) {
        if (!enabled()) { return; }
        uint64_t clipped = 0;
        int peak = peak_;
        for (size_t i = 0; i < length; ++i) {
            const int v = data[i] < 0 ? -data[i] : data[i];
            clipped += v >= CLIP_LEVEL ? 1 : 0;
            if (v > peak) { peak = v; }
        }
        clipped_ += clipped;
        samples_ += length;
        peak_ = peak;
        const double t = now();
        if (t >= nextCheck_) { check(t); }
    }

private:
    static constexpr double CLIP_LIMIT = 2e-4;
    static constexpr int CLIP_LEVEL = 30000;
    static constexpr int QUIET_PEAK = 12000;       // about -8 dBFS
    static constexpr double FAST_RECHECK_S = 5.0;
    static constexpr int STEP_DOWN = 4;            // gain steps per overloaded check
    static constexpr int STEP_UP = 2;              // per quiet check interval

    static double now() {
        using namespace std::chrono;
        return duration_cast<duration<double>>(steady_clock::now().time_since_epoch()).count();
    }

    void check(double t) {
        std::lock_guard<std::mutex> lock(mutex_);
        const double clipShare = samples_ ? static_cast<double>(clipped_) / static_cast<double>(samples_) : 0.0;
        const int peak = peak_;
        clipped_ = samples_ = 0;
        peak_ = 0;
        if (clipShare > CLIP_LIMIT) {
            int left = STEP_DOWN;
            for (int stage = 2; stage >= 0 && left > 0; --stage) {
                const int d = std::min(left, current_[stage]);
                current_[stage] -= d;
                left -= d;
            }
            if (left < STEP_DOWN) { apply("overload"); }
            nextCheck_ = t + FAST_RECHECK_S;
            return;
        }
        bool reduced = false;
        for (int i = 0; i < 3; ++i) { reduced |= current_[i] < configured_[i]; }
        if (reduced && peak < QUIET_PEAK) {
            int left = STEP_UP;
            for (int stage = 0; stage < 3 && left > 0; ++stage) {
                const int d = std::min(left, configured_[stage] - current_[stage]);
                current_[stage] += d;
                left -= d;
            }
            apply("signal level normal");
        }
        nextCheck_ = t + interval_;
    }

    Session& session_;
    airspy_device* dev_;
    double interval_;
    int configured_[3];
    int current_[3];
    uint64_t clipped_ = 0;
    uint64_t samples_ = 0;
    int peak_ = 0;
    double nextCheck_ = 0.0;
    std::mutex mutex_;
};

int onAirspySamples(airspy_transfer* transfer) {
    auto* q = static_cast<Queue<int16_t>*>(transfer->ctx);
    if (transfer->dropped_samples) { ++q->dropped; }
    q->push(static_cast<const int16_t*>(transfer->samples), static_cast<size_t>(transfer->sample_count) * 2);
    return 0;
}

// The Airspy's own LO is offset by its crystal error; tuning to f / (1 + ppm)
// puts the real centre where the receiver expects it.
uint32_t airspyTuning(uint32_t centerHz, int ppm) {
    return static_cast<uint32_t>(std::llround(centerHz / (1.0 + ppm * 1e-6)));
}

int runAirspy(Session& s) {
    Options& opt = s.opt;
    airspy_device* dev = nullptr;
    int r;
    if (opt.usbFd >= 0) {
#ifdef OWX_HAVE_AIRSPY_FD
        r = airspy_open_fd(&dev, opt.usbFd);   // Android: the descriptor from UsbManager
#else
        message(s, "error", "--fd needs libairspy with airspy_open_fd (Android build)");
        return 4;
#endif
    } else if (!opt.serial.empty()) {
        const uint64_t sn = std::strtoull(opt.serial.c_str(), nullptr, 16);
        r = airspy_open_sn(&dev, sn);
    } else {
        r = airspy_open(&dev);
    }
    if (r != AIRSPY_SUCCESS || dev == nullptr) {
        message(s, "error", std::string("cannot open Airspy") + (opt.serial.empty() ? "" : " " + opt.serial) +
                                " (in use or missing): " + airspy_error_name(static_cast<airspy_error>(r)));
        return 3;
    }

    uint32_t count = 0;
    airspy_get_samplerates(dev, &count, 0);
    std::vector<uint32_t> rates(count);
    if (count) { airspy_get_samplerates(dev, rates.data(), count); }
    const uint32_t wanted = static_cast<uint32_t>(opt.rx.sampleRate);
    if (std::find(rates.begin(), rates.end(), wanted) == rates.end()) {
        std::string list;
        for (uint32_t x : rates) { list += (list.empty() ? "" : ", ") + std::to_string(x); }
        message(s, "error", "the Airspy does not support " + std::to_string(wanted) + " sps (supported: " + list + ")");
        airspy_close(dev);
        return 3;
    }

    airspy_set_sample_type(dev, AIRSPY_SAMPLE_INT16_IQ);
    airspy_set_samplerate(dev, wanted);
    airspy_set_lna_agc(dev, 0);
    airspy_set_mixer_agc(dev, 0);
    airspy_set_rf_bias(dev, opt.biasTee ? 1 : 0);
    opt.rx.centerHz = sweepStartHz(opt.rx);
    if (airspy_set_freq(dev, airspyTuning(opt.rx.centerHz, opt.ppm)) != AIRSPY_SUCCESS) {
        message(s, "error", "tuning the Airspy to " + std::to_string(opt.rx.centerHz) + " Hz failed");
        airspy_close(dev);
        return 3;
    }

    AirspyGuard guard(s, dev, opt.airspyGains, opt.gainCheckSeconds);
    s.currentGainTenths = 10000 + opt.airspyGains[0] * 256 + opt.airspyGains[1] * 16 + opt.airspyGains[2];
    guard.apply(nullptr);

    uint8_t board = 0;
    airspy_board_id_read(dev, &board);
    airspy_read_partid_serialno_t part{};
    airspy_board_partid_serialno_read(dev, &part);
    char serial[32];
    std::snprintf(serial, sizeof(serial), "%08X%08X", part.serial_no[2], part.serial_no[3]);
    std::ostringstream info;
    info << "owxrx " << VERSION << " on " << airspy_board_id_name(static_cast<airspy_board_id>(board)) << " serial "
         << serial << ", " << opt.rx.centerHz << " Hz, " << wanted / 1e6 << " Msps, gain LNA/mixer/VGA "
         << opt.airspyGains[0] << "/" << opt.airspyGains[1] << "/" << opt.airspyGains[2];
    message(s, "info", info.str());
    if (guard.enabled()) {
        message(s, "info", "overload protection on, signal check every " +
                               std::to_string(static_cast<int>(opt.gainCheckSeconds)) + " s");
    }

    // At most 0.75 s of samples waiting (6 Msps: 18 MB).
    Queue<int16_t> queue(static_cast<size_t>(opt.rx.sampleRate * 2 * 0.75), s.stopping);
    std::unique_ptr<Receiver> receiver = makeReceiver(s, queue.dropped);
    // Band sweep: libairspy keeps about 0.1 s of transfers in flight.
    receiver->setRetuneSink([&](uint32_t centerHz) {
        airspy_set_freq(dev, airspyTuning(centerHz, opt.ppm));
        queue.flush(static_cast<size_t>(opt.rx.sampleRate * 0.12) * 2);
    });
    sweepMessage(s, *receiver);

    if (airspy_start_rx(dev, onAirspySamples, &queue) != AIRSPY_SUCCESS) {
        message(s, "error", "the Airspy did not start streaming");
        airspy_close(dev);
        return 3;
    }

    {
    CommandTarget commands(
        s, *receiver,
        [&](const std::string& v) {
            // gain <lna>[,<mixer>,<vga>]; one number sets all three like
            // OpenWXSDR's sdr.airspy.gain (clamped to 14/15/15).
            int g[3];
            int n = std::sscanf(v.c_str(), "%d,%d,%d", &g[0], &g[1], &g[2]);
            if (n == 1) { g[1] = g[2] = g[0]; }
            if (n == 1 || n == 3) {
                g[0] = std::clamp(g[0], 0, 14);
                g[1] = std::clamp(g[1], 0, 15);
                g[2] = std::clamp(g[2], 0, 15);
                guard.configure(g);
            }
        },
        [&] { queue.ready.notify_all(); });

    std::vector<int16_t> buffer;
    std::vector<cf32> iq;
    while (!s.stopping) {
        if (!airspy_is_streaming(dev)) {
            message(s, "error", "the Airspy stopped streaming");
            s.exitCode = 3;
            break;
        }
        if (!queue.pop(buffer)) { continue; }
        guard.feed(buffer.data(), buffer.size());
        iq.resize(buffer.size() / 2);
        constexpr float scale = 1.0f / 32768.0f;
        for (size_t i = 0; i < iq.size(); ++i) {
            iq[i] = cf32(buffer[2 * i] * scale, buffer[2 * i + 1] * scale);
        }
        receiver->pushIq(iq.data(), iq.size());
    }
    }

    s.stopping = true;
    airspy_stop_rx(dev);
    airspy_set_rf_bias(dev, 0);
    airspy_close(dev);
    return s.exitCode;
}
#endif

// Recorded samples from stdin (--stdin) or a file (--input). Commands from
// owx_session_command (no gain: there is no tuner) or a --commands file.
int runStdin(Session& s, std::shared_ptr<Session> keep) {
    Options& opt = s.opt;
    if (!opt.rx.sweepSegments.empty()) {
        message(s, "info", "band sweep needs an SDR; reading stdin at the --freq centre");
        opt.rx.sweepSegments.clear();
    }
    FILE* input = stdin;
    if (!opt.inputFile.empty()) {
        input = std::fopen(opt.inputFile.c_str(), "rb");
        if (!input) {
            message(s, "error", "cannot open " + opt.inputFile);
            return 3;
        }
    }
    message(s, "info", std::string("owxrx ") + VERSION + " reading ." + opt.inputFormat + " from " +
                           (opt.inputFile.empty() ? std::string("stdin") : opt.inputFile) + ", " +
                           std::to_string(opt.rx.centerHz) + " Hz");
    std::atomic<uint64_t> dropped{0};
    std::unique_ptr<Receiver> receiver = makeReceiver(s, dropped);
    CommandTarget commands(s, *receiver, nullptr, [] {});
    if (!opt.commandsFile.empty()) {
        // e.g. a named pipe: 'record' and 'pin' while a recording replays.
        // The thread keeps the session alive; it may outlive this run.
        auto in = std::make_shared<std::ifstream>(opt.commandsFile);
        if (*in) {
            std::thread([keep, in] {
                std::string line;
                while (!keep->stopping && std::getline(*in, line)) {
                    if (line.rfind("quit", 0) == 0) { break; }   // ends the commands, not the replay
                    command(*keep, line);
                }
            }).detach();
        }
    }
    std::vector<uint8_t> buffer(BUFFER_LENGTH);
    size_t n;
    if (opt.inputFormat == "cu8") {
        while (!s.stopping && (n = std::fread(buffer.data(), 1, buffer.size(), input)) > 0) {
            receiver->pushU8(buffer.data(), n & ~static_cast<size_t>(1));
        }
    } else {
        // A recording (IQ preservation): signed 8 or 16 bit at a known scale.
        const size_t bytes = opt.inputFormat == "ci16" ? 4 : 2;
        const float k = static_cast<float>(1.0 / std::max(1e-9, opt.inputScale));
        std::vector<cf32> iq;
        while (!s.stopping && (n = std::fread(buffer.data(), 1, buffer.size() - buffer.size() % bytes, input)) > 0) {
            const size_t count = n / bytes;
            iq.resize(count);
            for (size_t i = 0; i < count; ++i) {
                const uint8_t* p = &buffer[i * bytes];
                if (bytes == 2) {
                    iq[i] = cf32(static_cast<int8_t>(p[0]) * k, static_cast<int8_t>(p[1]) * k);
                } else {
                    iq[i] = cf32(static_cast<int16_t>(p[0] | (p[1] << 8)) * k, static_cast<int16_t>(p[2] | (p[3] << 8)) * k);
                }
            }
            receiver->pushIq(iq.data(), count);
        }
    }
    if (input != stdin) { std::fclose(input); }
    if (receiver->iqBank()) { receiver->iqBank()->finishAll("end"); }
    message(s, "info", "end of input");
    return 0;
}

Family familyFromName(const std::string& name) {
    std::string n = name;
    std::transform(n.begin(), n.end(), n.begin(), ::toupper);
    if (n == "RS41") { return Family::RS41; }
    if (n == "RS92") { return Family::RS92; }
    if (n.rfind("DFM", 0) == 0) { return Family::DFM; }
    if (n == "M10" || n == "M20" || n == "M10M20") { return Family::M10M20; }
    if (n == "IMET" || n == "IMET4" || n == "IMET-4" || n == "IMET1" || n == "IMET-1") { return Family::IMET; }
    return Family::Unknown;
}

// --list: every connected SDR as one JSON line, then exit. Replaces
// `rtl_test -t` (Linux) for the web UI and the Windows device check.
//   {"type":"device","driver":"rtlsdr","index":0,"serial":"00000001","name":"...","vendor":"...","product":"..."}
//   {"type":"device","driver":"airspy","serial":"0x..."}
//   {"type":"devices","rtlsdr":N,"airspy":M}
int listDevices(Session& s) {
    const uint32_t n = rtlsdr_get_device_count();
    for (uint32_t i = 0; i < n; ++i) {
        char vendor[256] = {0}, product[256] = {0}, serial[256] = {0};
        const int r = rtlsdr_get_device_usb_strings(i, vendor, product, serial);
        const char* name = rtlsdr_get_device_name(i);
        emit(s, std::string("{\"type\":\"device\",\"driver\":\"rtlsdr\",\"index\":") + std::to_string(i) +
             ",\"serial\":\"" + esc(r == 0 ? serial : "") + "\",\"name\":\"" + esc(name ? name : "") +
             "\",\"vendor\":\"" + esc(r == 0 ? vendor : "") + "\",\"product\":\"" + esc(r == 0 ? product : "") +
             "\",\"usable\":" + (r == 0 ? "true" : "false") + "}");
    }
    int airspyCount = 0;
#ifdef OWX_HAVE_AIRSPY
    uint64_t serials[16] = {0};
    airspyCount = std::max(0, airspy_list_devices(serials, 16));
    for (int i = 0; i < airspyCount; ++i) {
        char sn[32];
        std::snprintf(sn, sizeof(sn), "0x%016llX", static_cast<unsigned long long>(serials[i]));
        emit(s, std::string("{\"type\":\"device\",\"driver\":\"airspy\",\"index\":") + std::to_string(i) +
             ",\"serial\":\"" + sn + "\"}");
    }
#endif
    emit(s, std::string("{\"type\":\"devices\",\"rtlsdr\":") + std::to_string(n) + ",\"airspy\":" +
         std::to_string(airspyCount) + ",\"version\":\"" + VERSION + "\"}");
    return 0;
}

std::string usageText() {
    char head[96];
    std::snprintf(head, sizeof(head), "owxrx %s - multi-sonde receiver for OpenWXSDR\n", VERSION);
    return std::string(head) +
                 "  --list                   print connected RTL-SDR / Airspy devices as JSON lines, exit\n"
                 "  --serial S | --index N   RTL-SDR to open (default index 0)\n"
                 "  --airspy                 open an Airspy / Airspy Mini instead (--serial hex)\n"
                 "  --airspy-gains L,M,V     Airspy LNA 0-14, mixer 0-15, VGA 0-15 (14,12,10)\n"
                 "  --stdin                  read .cu8 from stdin instead\n"
                 "  --input FILE             read samples from FILE instead of stdin (like --stdin)\n"
                 "  --fd N                   Android: USB device descriptor from the app (RTL-SDR / --airspy)\n"
                 "  --freq Hz                centre frequency (required)\n"
                 "  --rate Hz                sample rate (2400000; Airspy 2500000/3000000/6000000/10000000)\n"
                 "  --gain dB|auto  --ppm N  --bias-tee\n"
                 "  --sweep LOW-HIGH         band sweep, MHz or Hz (e.g. 400-406)\n"
                 "  --band LOW-HIGH          open channels only in this band (MHz or Hz)\n"
                 "  --sweep-dwell s --sweep-probe s --sweep-hold s   (2.5 / 8 / 60, hold 0 = stay)\n"
                 "  stdin 'lock Hz[ Hz]'     sweep-lock: stay on the segment of a landing sonde\n"
                 "  --focus Hz[,Hz]          sweep-focus: these centres --focus-time s, then sweep\n"
                 "  --focus-time s --focus-sweep s   (240 / 60); stdin 'focus <s> <s> Hz[ Hz]'\n"
                 "  --focus-channels Hz[,Hz] learned sonde channels: threshold -3 dB, back-off 60 s\n"
                 "  --types RS41,RS92,DFM,M10,M20,IMET   families (default all)\n"
                 "  --max-channels N         parallel channels (6)\n"
                 "  --threshold dB           scan threshold above noise (10)\n"
                 "  --pin Hz[,Hz]            channels always open\n"
                 "  --block Hz[,Hz]          carriers never opened\n"
                 "  --gain-check s           overload check interval, 0 = off (60)\n"
                 "  --idle s --hold s        close unused / silent channels (20 / 120)\n"
                 "  --cooldown s --max-cooldown s   back-off for dead carriers (60 / 1800)\n"
                 "  --probe-tries N          full probes of a dead carrier before its back-off doubles (3)\n"
                 "  --sonde-keep s           band sweep: a decoded sonde's state kept after its last frame (300)\n"
                 "  --no-scan                only the pinned channels\n"
                 "  --threads N              DSP threads (default: CPU cores)\n"
                 "  --ephemeris FILE         RINEX 2 nav file for RS92\n"
                 "  --name ID                device id in the JSON output\n"
                 "  --iq-dir DIR             IQ preservation on: SigMF recordings to DIR\n"
                 "  --iq-pre s --iq-max s --iq-post s   ring per channel / longest file / after a decode (60/900/120)\n"
                 "  --iq-format ci8|ci16     sample format (ci8)   --iq-wide  ~240 kHz instead of ~96 kHz\n"
                 "  --iq-auto s              record a carrier with no frame after s seconds (0 = off)\n"
                 "  --iq-repeat s            the same carrier auto-recorded at most every s seconds (21600)\n"
                 "  --iq-all                 record every channel (testing)\n"
                 "  --format cu8|ci8|ci16    --stdin input; ci8/ci16 with --iq-scale S (a recording)\n"
                 "  --commands FILE          --stdin: read commands from FILE (e.g. a named pipe)\n"
                 "  --snr-offset dB          SNR calibration offset of this SDR (0)\n"
                 "  --snr-segment-offsets MHz:dB[,MHz:dB]   extra offset per sweep segment\n"
                 "  --snr-floors Hz:gain:dB[:n][,...]       learned noise floor table (from OpenWXSDR)\n"
                 "  --snr-live               noise floor of each spectrum instead of the learned one\n"
                 "  --snr-smoothing a        peak averaging weight 0.05-1 (0.35, 1 = none)\n"
                 "  --snr-legacy             SNR as before 2.0.16.026 (peak - window median)\n";
}

std::vector<uint32_t> hzList(const char* s) {
    std::vector<uint32_t> out;
    std::string item;
    std::istringstream in(s);
    while (std::getline(in, item, ',')) {
        const double v = std::atof(item.c_str());
        if (v > 0) { out.push_back(static_cast<uint32_t>(v < 1e4 ? v * 1e6 : v)); }
    }
    return out;
}

// owxrx's command line into s.opt. 0 = fine, 2 = bad option (error line sent).
int parseOptions(Session& s, int argc, const char* const* argv) {
    Options& opt = s.opt;
    opt.rx.sampleRate = 2400000.0;
    opt.rx.centerHz = 0;
    opt.rx.threads = std::max(1u, std::thread::hardware_concurrency());

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) { throw std::invalid_argument(a + " needs a value"); }
            return argv[++i];
        };
        if (a == "--serial") { opt.serial = next(); }
        else if (a == "--index") { opt.index = std::atoi(next()); }
        else if (a == "--stdin") { opt.fromStdin = true; }
        else if (a == "--input") { opt.inputFile = next(); opt.fromStdin = true; }
        else if (a == "--fd") { opt.usbFd = std::atoi(next()); }
        else if (a == "--freq") { opt.rx.centerHz = hzList(next()).at(0); }
        else if (a == "--rate") { opt.rx.sampleRate = std::atof(next()); }
        else if (a == "--gain") {
            const std::string g = next();
            opt.gainTenthsDb = g == "auto" ? -1 : static_cast<int>(std::lround(std::atof(g.c_str()) * 10.0));
        }
        else if (a == "--ppm") { opt.ppm = std::atoi(next()); }
        else if (a == "--bias-tee") { opt.biasTee = true; }
        else if (a == "--types") {
            std::string item;
            std::istringstream in(next());
            while (std::getline(in, item, ',')) {
                const Family f = familyFromName(item);
                if (f != Family::Unknown &&
                    std::find(opt.rx.families.begin(), opt.rx.families.end(), f) == opt.rx.families.end()) {
                    opt.rx.families.push_back(f);
                }
            }
        }
        else if (a == "--max-channels") { opt.rx.maxChannels = static_cast<size_t>(std::max(1, std::atoi(next()))); }
        else if (a == "--threshold") { opt.rx.scanThresholdDb = static_cast<float>(std::atof(next())); }
        else if (a == "--pin") { opt.rx.pinned = hzList(next()); }
        else if (a == "--block") { opt.rx.blocked = hzList(next()); }
        else if (a == "--gain-check") { opt.gainCheckSeconds = std::max(0.0, std::atof(next())); }
        else if (a == "--idle") { opt.rx.idleSeconds = std::atof(next()); }
        else if (a == "--hold") { opt.rx.holdSeconds = std::atof(next()); }
        else if (a == "--cooldown") { opt.rx.cooldownSeconds = std::atof(next()); }
        else if (a == "--sonde-keep") { opt.rx.sondeKeepSeconds = std::atof(next()); }
        else if (a == "--probe-tries") { opt.rx.probeTries = static_cast<unsigned>(std::max(1, std::atoi(next()))); }
        else if (a == "--max-cooldown") { opt.rx.maxCooldownSeconds = std::atof(next()); }
        else if (a == "--no-scan") { opt.rx.autoScan = false; }
        else if (a == "--threads") { opt.rx.threads = static_cast<unsigned>(std::max(1, std::atoi(next()))); }
        else if (a == "--ephemeris") { opt.ephemeris = next(); }
        else if (a == "--name") { opt.device = next(); }
        else if (a == "--airspy") { opt.airspy = true; }
        else if (a == "--airspy-gains") {
            int g[3] = {14, 12, 10};
            const int n = std::sscanf(next(), "%d,%d,%d", &g[0], &g[1], &g[2]);
            if (n == 1) { g[1] = g[2] = g[0]; }
            opt.airspyGains[0] = std::clamp(g[0], 0, 14);
            opt.airspyGains[1] = std::clamp(g[1], 0, 15);
            opt.airspyGains[2] = std::clamp(g[2], 0, 15);
        }
        else if (a == "--sweep") {
            const std::string s = next();
            const size_t dash = s.find('-');
            if (dash == std::string::npos) { throw std::invalid_argument(a + " needs LOW-HIGH"); }
            auto hz = [](const std::string& t) {
                const double v = std::atof(t.c_str());
                return static_cast<uint32_t>(std::llround(v < 1e4 ? v * 1e6 : v));
            };
            opt.sweepLowHz = hz(s.substr(0, dash));
            opt.sweepHighHz = hz(s.substr(dash + 1));
        }
        else if (a == "--band") {
            // Band limits without sweeping (2.0.16.016), MHz or Hz.
            const std::string s = next();
            const size_t dash = s.find('-');
            if (dash == std::string::npos) { throw std::invalid_argument(a + " needs LOW-HIGH"); }
            auto hz = [](const std::string& t) {
                const double v = std::atof(t.c_str());
                return static_cast<uint32_t>(std::llround(v < 1e4 ? v * 1e6 : v));
            };
            opt.rx.bandLowHz = hz(s.substr(0, dash));
            opt.rx.bandHighHz = hz(s.substr(dash + 1));
        }
        else if (a == "--sweep-dwell") { opt.rx.sweepDwellSeconds = std::max(0.5, std::atof(next())); }
        else if (a == "--sweep-probe") { opt.rx.sweepProbeSeconds = std::max(1.0, std::atof(next())); }
        else if (a == "--sweep-hold") { opt.rx.sweepHoldSeconds = std::max(0.0, std::atof(next())); }
        else if (a == "--focus") { opt.rx.focusCenters = hzList(next()); }
        else if (a == "--focus-channels") { opt.rx.focusChannels = hzList(next()); }
        else if (a == "--focus-time") { opt.rx.focusSeconds = std::max(10.0, std::atof(next())); }
        else if (a == "--focus-sweep") { opt.rx.focusSweepSeconds = std::max(5.0, std::atof(next())); }
        else if (a == "--iq-dir") { opt.iq.dir = next(); }
        else if (a == "--iq-pre") { opt.iq.preSeconds = std::clamp(std::atof(next()), 1.0, 600.0); }
        else if (a == "--iq-max") { opt.iq.maxSeconds = std::max(10.0, std::atof(next())); }
        else if (a == "--iq-post") { opt.iq.postSeconds = std::max(0.0, std::atof(next())); }
        else if (a == "--iq-format") { opt.iq.ci16 = std::string(next()) == "ci16"; }
        else if (a == "--iq-wide") { opt.iq.wide = true; }
        else if (a == "--iq-auto") { opt.iq.autoUndecodedSeconds = std::max(0.0, std::atof(next())); }
        else if (a == "--iq-all") { opt.iq.recordAll = true; }
        else if (a == "--iq-repeat") { opt.iq.autoRepeatSeconds = std::max(0.0, std::atof(next())); }
        else if (a == "--format") { opt.inputFormat = next(); }
        else if (a == "--iq-scale") { opt.inputScale = std::atof(next()); }
        else if (a == "--commands") { opt.commandsFile = next(); }
        else if (a == "--snr-offset") { opt.snr.offsetDb = static_cast<float>(std::atof(next())); }
        else if (a == "--snr-segment-offsets") {
            std::string item;
            std::istringstream in(next());
            while (std::getline(in, item, ',')) {
                const size_t colon = item.find(':');
                if (colon == std::string::npos) { continue; }
                const double f = std::atof(item.substr(0, colon).c_str());
                if (f <= 0) { continue; }
                opt.snr.segmentOffsets.push_back({static_cast<uint32_t>(f < 1e4 ? f * 1e6 : f),
                                                  static_cast<float>(std::atof(item.substr(colon + 1).c_str()))});
            }
        }
        else if (a == "--snr-floors") {
            std::string item;
            std::istringstream in(next());
            while (std::getline(in, item, ',')) {
                SnrMeter::Floor f;
                double hz = 0.0, db = 0.0;
                int gain = -1;
                unsigned long long n = 0;
                const int got = std::sscanf(item.c_str(), "%lf:%d:%lf:%llu", &hz, &gain, &db, &n);
                if (got < 3 || hz <= 0) { continue; }
                f.segmentHz = static_cast<uint32_t>(hz < 1e4 ? hz * 1e6 : hz);
                f.gainTenths = gain;
                f.db = static_cast<float>(db);
                f.spectra = n;
                opt.snrFloors.push_back(f);
            }
        }
        else if (a == "--snr-live") { opt.snr.learn = false; }
        else if (a == "--snr-smoothing") { opt.snr.smoothing = std::clamp(std::atof(next()), 0.05, 1.0); }
        else if (a == "--snr-legacy") { opt.snrLegacy = true; }
        else { throw std::invalid_argument("unknown option " + a); }
    }
    if (opt.rx.centerHz == 0) { throw std::invalid_argument("--freq is required"); }
    if (opt.airspy && opt.device == "rtlsdr") { opt.device = opt.serial.empty() ? "airspy" : opt.serial; }
    if (opt.device == "rtlsdr" && !opt.serial.empty()) { opt.device = opt.serial; }
    if (opt.sweepHighHz > opt.sweepLowHz) {
        // The sweep range is also the band the scan may open channels in.
        opt.rx.bandLowHz = std::max(opt.rx.bandLowHz, opt.sweepLowHz);
        opt.rx.bandHighHz = std::min(opt.rx.bandHighHz, opt.sweepHighHz);
        opt.rx.sweepSegments = sweepSegments(opt.sweepLowHz, opt.sweepHighHz, opt.rx.sampleRate);
        // One segment covers it all: no sweep, just the middle of the range.
        if (opt.rx.sweepSegments.size() == 1) {
            opt.rx.centerHz = opt.rx.sweepSegments.front();
            opt.rx.sweepSegments.clear();
        }
    }
    s.snrMeter = SnrMeter(opt.snr);
    s.snrMeter.preset(opt.snrFloors);
    if (!Channel::supportsInputRate(opt.rx.sampleRate)) {
        throw std::invalid_argument("sample rate " + std::to_string(static_cast<long>(opt.rx.sampleRate)) +
                                    " is not supported");
    }
    return 0;
}

int run(Session& s, std::shared_ptr<Session> keep) {
    Options& opt = s.opt;

    if (!opt.ephemeris.empty()) {
        message(s, "info", std::string("RS92 ephemeris ") + (rs92LoadEphemeris(opt.ephemeris.c_str()) ? "loaded" : "unavailable") +
                            ": " + opt.ephemeris);
    }

    if (opt.fromStdin) { return runStdin(s, keep); }
    if (opt.airspy) {
#ifdef OWX_HAVE_AIRSPY
        return runAirspy(s);
#else
        message(s, "error", "owxrx was built without Airspy support: apt install libairspy-dev, then rebuild owxrx");
        return 4;
#endif
    }
    return runDongle(s);
}

}  // namespace

// --- C API (owx_api.h) ---------------------------------------------------------

struct owx_session {
    std::shared_ptr<Session> s;
};

extern "C" {

const char* owx_version(void) { return VERSION; }

int owx_api_version(void) { return OWX_API_VERSION; }

const char* owx_usage(void) {
    static const std::string text = usageText();
    return text.c_str();
}

int owx_list_devices(owx_line_fn fn, void* user) {
    Session s;
    s.sink = fn;
    s.user = user;
    return listDevices(s);
}

owx_session* owx_session_create(int argc, const char* const* argv, owx_line_fn fn, void* user, int* exit_code) {
    auto s = std::make_shared<Session>();
    s->sink = fn;
    s->user = user;
    s->opt.rx.sampleRate = 2400000.0;
    s->opt.rx.centerHz = 0;
    s->opt.rx.threads = std::max(1u, std::thread::hardware_concurrency());
    try {
        parseOptions(*s, argc, argv);
    } catch (const std::exception& e) {
        message(*s, "error", e.what());
        if (exit_code) { *exit_code = 2; }
        return nullptr;
    }
    if (exit_code) { *exit_code = 0; }
    return new owx_session{s};
}

int owx_session_run(owx_session* session) {
    if (!session) { return 2; }
    Session& s = *session->s;
    if (s.ran) {
        message(s, "error", "a session runs once");
        return 2;
    }
    s.ran = true;
    try {
        return run(s, session->s);
    } catch (const std::exception& e) {
        message(s, "error", std::string("owxrx failed: ") + e.what());
        return 1;
    }
}

int owx_session_command(owx_session* session, const char* line) {
    if (!session || !line) { return -1; }
    command(*session->s, line);
    return 0;
}

void owx_session_stop(owx_session* session) {
    if (session) { session->s->stopping = true; }
}

void owx_session_destroy(owx_session* session) {
    if (!session) { return; }
    {
        // No more lines from a --commands thread that outlives the run.
        std::lock_guard<std::mutex> lock(session->s->outLock);
        session->s->sink = nullptr;
    }
    delete session;
}

}  // extern "C"

