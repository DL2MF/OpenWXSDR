#include "engine.h"

#include <algorithm>
#include <cmath>

namespace owx {

Engine::Engine(double sampleRate, uint32_t centerHz, FrameSync::Sink sink,
               std::vector<Profile> profiles)
    : sampleRate_(sampleRate),
      centerHz_(centerHz),
      sink_(std::move(sink)),
      profiles_(profiles.empty() ? defaultProfiles() : std::move(profiles)) {}

Engine::~Engine() {
    setThreads(1);
}

void Engine::setThreads(unsigned threads) {
    {
        std::lock_guard<std::mutex> lock(poolLock_);
        quit_ = true;
    }
    poolWake_.notify_all();
    for (std::thread& t : workers_) { t.join(); }
    workers_.clear();
    quit_ = false;

    // The caller's thread works too, so n threads means n - 1 workers.
    for (unsigned i = 1; i < threads; ++i) { workers_.emplace_back([this] { worker(); }); }
}

void Engine::worker() {
    uint64_t seen = 0;
    while (true) {
        {
            std::unique_lock<std::mutex> lock(poolLock_);
            poolWake_.wait(lock, [&] { return quit_ || generation_ != seen; });
            if (quit_) { return; }
            seen = generation_;
        }
        for (size_t i = nextSlot_++; i < channels_.size(); i = nextSlot_++) {
            channels_[i]->channel->process(jobIq_, jobCount_);
        }
        {
            std::lock_guard<std::mutex> lock(poolLock_);
            --busyWorkers_;
        }
        poolDone_.notify_all();
    }
}

void Engine::runSlots(const cf32* iq, size_t count) {
    if (workers_.empty() || channels_.size() < 2) {
        for (auto& slot : channels_) { slot->channel->process(iq, count); }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(poolLock_);
        jobIq_ = iq;
        jobCount_ = count;
        nextSlot_ = 0;
        busyWorkers_ = workers_.size();
        ++generation_;
    }
    poolWake_.notify_all();
    for (size_t i = nextSlot_++; i < channels_.size(); i = nextSlot_++) {
        channels_[i]->channel->process(iq, count);
    }
    std::unique_lock<std::mutex> lock(poolLock_);
    poolDone_.wait(lock, [this] { return busyWorkers_ == 0; });
}

bool Engine::addChannel(uint32_t frequencyHz) {
    const double offset = static_cast<double>(frequencyHz) - static_cast<double>(centerHz_);

    // Keep clear of the band edges, where the dongle's own filter rolls off.
    if (std::fabs(offset) > sampleRate_ * 0.45 || !Channel::supportsInputRate(sampleRate_)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    for (const auto& slot : channels_) {
        if (slot->channel->frequencyHz() == frequencyHz) { return true; }
    }

    // A channel may run on a worker thread: it only collects its frames,
    // pushIq() hands them on once the block is done.
    auto slot = std::make_unique<Slot>();
    Slot* raw = slot.get();
    slot->channel = std::make_unique<Channel>(sampleRate_, offset, frequencyHz, profiles_,
                                              [raw](CapturedFrame&& f) { raw->frames.push_back(std::move(f)); });
    auto tap = taps_.find(frequencyHz);
    if (tap != taps_.end()) { slot->channel->setTap(tap->second); }
    channels_.push_back(std::move(slot));
    return true;
}

void Engine::setTap(uint32_t frequencyHz, std::shared_ptr<IqTap> tap) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (tap) {
        taps_[frequencyHz] = tap;
    } else {
        taps_.erase(frequencyHz);
    }
    for (const auto& slot : channels_) {
        if (slot->channel->frequencyHz() == frequencyHz) { slot->channel->setTap(tap); }
    }
}

void Engine::retune(uint32_t centerHz) {
    std::lock_guard<std::mutex> lock(mutex_);
    channels_.clear();
    centerHz_ = centerHz;
}

void Engine::removeChannel(uint32_t frequencyHz) {
    std::lock_guard<std::mutex> lock(mutex_);
    channels_.erase(
        std::remove_if(channels_.begin(), channels_.end(),
                       [frequencyHz](const auto& s) { return s->channel->frequencyHz() == frequencyHz; }),
        channels_.end());
}

std::vector<uint32_t> Engine::channels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint32_t> out;
    for (const auto& slot : channels_) { out.push_back(slot->channel->frequencyHz()); }
    return out;
}

float Engine::carrierOffsetHz(uint32_t frequencyHz) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& slot : channels_) {
        if (slot->channel->frequencyHz() == frequencyHz) { return slot->channel->carrierOffsetHz(); }
    }
    return 0.0f;
}

std::vector<std::pair<uint32_t, float>> Engine::channelLevels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::pair<uint32_t, float>> out;
    for (const auto& slot : channels_) { out.emplace_back(slot->channel->frequencyHz(), slot->channel->powerDb()); }
    return out;
}

void Engine::pushU8(const uint8_t* data, size_t length) {
    const size_t pairs = length / 2;
    scratch_.resize(pairs);

    for (size_t i = 0; i < pairs; ++i) {
        scratch_[i] = cf32((data[2 * i] - 127.5f) / 127.5f, (data[2 * i + 1] - 127.5f) / 127.5f);
    }

    pushIq(scratch_.data(), pairs);
}

void Engine::pushIq(const cf32* iq, size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    runSlots(iq, count);
    for (auto& slot : channels_) {
        for (CapturedFrame& frame : slot->frames) { sink_(std::move(frame)); }
        slot->frames.clear();
    }
}

}  // namespace owx
