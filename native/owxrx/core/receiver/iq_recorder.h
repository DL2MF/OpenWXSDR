#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../engine/iq_tap.h"

namespace owx {

// Triggered IQ preservation (unidentified sonde detection, work package B).
//
// Every open channel keeps the last preSeconds of its baseband in a ring
// (8- or 16-bit I/Q at a fixed scale). A trigger - a carrier that never
// decodes, a command from OpenWXSDR (candidate sonde, operator) or "record
// all" for testing - writes the ring (the pre-trigger part) and everything
// after it to <dir>/<device>_<UTC>_<Hz>.sigmf-data until the time asked
// for, the channel closes (the signal is gone and the scan's hold time has
// passed) or maxSeconds. A writer thread does the file I/O, so the DSP
// threads never wait for the SD card.
//
// Band sweep: a channel parked in another segment keeps its ring and its
// recording; the missing time is noted as a gap.
struct IqSettings {
    std::string dir;                  // empty = off
    double preSeconds = 60.0;
    bool ci16 = false;                // ci8 (default) or ci16_le
    bool wide = false;                // channel rate (~96 kHz) or wide (~240 kHz)
    double autoUndecodedSeconds = 0;  // record a carrier this long without a frame, 0 = off
    double autoRepeatSeconds = 21600; // the same carrier (15 kHz) auto-recorded at most this often
    bool recordAll = false;           // every channel (testing the recording path)
    double maxSeconds = 900.0;
    double postSeconds = 120.0;       // after a decoder starts on an 'undecoded' recording
};

struct IqEvent {
    std::string event;                // "started" | "stopped" | "error"
    uint32_t frequencyHz = 0;
    std::string file;
    std::string reason;               // trigger
    std::string why;                  // stopped: until, closed, max, stop, end
    std::string format;               // ci8 | ci16_le
    double rate = 0.0;
    double scale = 1.0;               // stored value = sample * scale
    double preSeconds = 0.0;          // ring part at the start of the file
    uint64_t samples = 0;
    std::vector<std::pair<uint64_t, double>> segments;   // (sample index, wall time) at start and after each gap
    std::string message;
};

class IqBank {
public:
    using EventSink = std::function<void(const IqEvent&)>;

    IqBank(IqSettings settings, double inputRate, std::string device, EventSink sink);
    ~IqBank();

    bool enabled() const { return !settings_.dir.empty(); }
    const IqSettings& settings() const { return settings_; }
    double rate() const { return rate_; }

    // A channel was opened / closed for good (not parked).
    std::shared_ptr<IqTap> attach(uint32_t frequencyHz);
    void detach(uint32_t frequencyHz, const char* why);
    void rekey(uint32_t from, uint32_t to);

    // Starts (or extends) the recording of the channel within 15 kHz of the
    // frequency, for `seconds` from now (0 = until the channel closes or
    // maxSeconds). False when no channel is there.
    bool record(uint32_t frequencyHz, double seconds, const std::string& reason);
    bool stop(uint32_t frequencyHz, const char* why);
    // Ends a running recording at the latest `seconds` from now.
    void limit(uint32_t frequencyHz, double seconds);
    bool recording(uint32_t frequencyHz) const;
    std::string reason(uint32_t frequencyHz) const;

    // The receiver's sample clock and the wall clock, before each block.
    void setClock(double rxSeconds, double wallSeconds);

    // Every recording ends (end of input, quit); waits for the files.
    void finishAll(const char* why);

    class Tap;

private:
    void writer();
    std::shared_ptr<Tap> nearest(uint32_t frequencyHz) const;
    void finish(const std::shared_ptr<Tap>& tap);

    IqSettings settings_;
    double rate_;
    std::string device_;
    EventSink sink_;

    mutable std::mutex mutex_;
    std::map<uint32_t, std::shared_ptr<Tap>> taps_;
    std::vector<std::shared_ptr<Tap>> closing_;

    std::atomic<double> rxNow_{0.0};
    std::atomic<double> unixNow_{0.0};

    std::thread writer_;
    std::mutex wakeLock_;
    std::condition_variable wake_;
    bool quit_ = false;

    friend class Tap;
};

}  // namespace owx
