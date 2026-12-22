#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <thread>
#include <mutex>
#include <utility>
#include <vector>

#include "channel.h"

namespace owx {

// The receiver core: interleaved 8-bit IQ in (what an RTL-SDR delivers, live
// or from a .cu8 recording), CapturedFrames out. It knows nothing about USB,
// JNI or Android, so the same code runs in the app and in the PC test harness.
//
// The band scan that opens and closes channels by itself, and the OpenWXDeck
// decoders that turn a CapturedFrame into telemetry, sit one level up in
// receiver/receiver.h.
class Engine {
public:
    // `profiles` are the families every channel listens for; empty means all.
    Engine(double sampleRate, uint32_t centerHz, FrameSync::Sink sink,
           std::vector<Profile> profiles = {});
    ~Engine();

    // Channels are independent, so a block of samples is worked on by up to
    // `threads` threads at once, one channel each (OpenWXSDR: a Raspberry Pi
    // has four cores). Frames still reach the sink in channel order, on the
    // thread that pushed the samples. 1 = everything on the caller's thread.
    void setThreads(unsigned threads);

    // Opens a virtual receiver on an absolute frequency inside the passband.
    bool addChannel(uint32_t frequencyHz);
    void removeChannel(uint32_t frequencyHz);
    std::vector<uint32_t> channels() const;

    // Each channel's frequency and its received power, dB full scale.
    std::vector<std::pair<uint32_t, float>> channelLevels() const;

    // Each channel's measured carrier offset, Hz.
    float carrierOffsetHz(uint32_t frequencyHz) const;

    // Unsigned 8-bit I/Q pairs, as read from the dongle.
    void pushU8(const uint8_t* data, size_t length);

    // Float I/Q, for tests and file replay.
    void pushIq(const cf32* iq, size_t count);

    // The SDR was tuned elsewhere (band sweep): every channel is closed, new
    // ones are placed relative to the new centre.
    void retune(uint32_t centerHz);

    // IQ preservation: the channel on this frequency (now or when it is
    // opened again, e.g. back in its sweep segment) feeds this tap;
    // nullptr removes it.
    void setTap(uint32_t frequencyHz, std::shared_ptr<IqTap> tap);

    double sampleRate() const { return sampleRate_; }
    uint32_t centerHz() const { return centerHz_; }

private:
    double sampleRate_;
    uint32_t centerHz_;
    FrameSync::Sink sink_;
    std::vector<Profile> profiles_;

    struct Slot {
        std::unique_ptr<Channel> channel;
        std::vector<CapturedFrame> frames;   // caught during the current block
    };

    void worker();
    void runSlots(const cf32* iq, size_t count);

    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Slot>> channels_;
    std::map<uint32_t, std::shared_ptr<IqTap>> taps_;
    std::vector<cf32> scratch_;

    // Worker pool for runSlots().
    std::vector<std::thread> workers_;
    std::mutex poolLock_;
    std::condition_variable poolWake_;
    std::condition_variable poolDone_;
    uint64_t generation_ = 0;
    bool quit_ = false;
    const cf32* jobIq_ = nullptr;
    size_t jobCount_ = 0;
    std::atomic<size_t> nextSlot_{0};
    size_t busyWorkers_ = 0;
};

}  // namespace owx
