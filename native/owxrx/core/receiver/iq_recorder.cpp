#include "iq_recorder.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>

#include "../engine/channel.h"

namespace owx {

namespace {
constexpr uint32_t NEAR_HZ = 15000;
constexpr double GAP_S = 0.05;

std::string utcStamp(double wallSeconds) {
    const std::time_t t = static_cast<std::time_t>(wallSeconds);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);   // Windows: arguments swapped, no gmtime_r
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &tm);
    return buf;
}

double wallNow() {
    return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
}
}  // namespace

class IqBank::Tap : public IqTap {
public:
    Tap(IqBank* bank, uint32_t frequencyHz)
        : bank_(bank), frequencyHz(frequencyHz),
          bytes_(bank->settings_.ci16 ? 4 : 2),
          capacity_(std::max<size_t>(1, static_cast<size_t>(bank->settings_.preSeconds * bank->rate_))) {
        ring_.assign(capacity_ * bytes_, 0);
    }

    bool wide() const override { return bank_->settings_.wide; }

    void push(const cf32* iq, size_t count) override {
        if (count == 0) { return; }
        const double rx = bank_->rxNow_.load();
        const double wall = bank_->unixNow_.load();
        std::lock_guard<std::mutex> lock(m);
        if (total == 0 || (lastRxEnd >= 0.0 && rx - lastRxEnd > GAP_S)) {
            segments.emplace_back(total, wall);
        }
        if (scale <= 0.0f) {
            // Fixed for the tap's life: the carrier that opened the channel at
            // a quarter of full scale leaves 12 dB of headroom.
            double power = 0.0;
            for (size_t i = 0; i < count; ++i) { power += std::norm(iq[i]); }
            const double rms = std::sqrt(power / static_cast<double>(count));
            const double full = bank_->settings_.ci16 ? 32767.0 : 127.0;
            scale = static_cast<float>(std::clamp(full * 0.25 / std::max(rms, 1e-9), 1.0, 1e9));
        }
        const float full = bank_->settings_.ci16 ? 32767.0f : 127.0f;
        const size_t start = pending.size();
        const bool append = rec && !finishing;
        if (append) { pending.resize(start + count * bytes_); }
        for (size_t i = 0; i < count; ++i) {
            const float re = std::clamp(iq[i].real() * scale, -full, full);
            const float im = std::clamp(iq[i].imag() * scale, -full, full);
            uint8_t* r = &ring_[head_ * bytes_];
            if (bytes_ == 2) {
                r[0] = static_cast<uint8_t>(static_cast<int8_t>(std::lround(re)));
                r[1] = static_cast<uint8_t>(static_cast<int8_t>(std::lround(im)));
            } else {
                const int16_t a = static_cast<int16_t>(std::lround(re));
                const int16_t b = static_cast<int16_t>(std::lround(im));
                r[0] = static_cast<uint8_t>(a & 0xFF);
                r[1] = static_cast<uint8_t>((a >> 8) & 0xFF);
                r[2] = static_cast<uint8_t>(b & 0xFF);
                r[3] = static_cast<uint8_t>((b >> 8) & 0xFF);
            }
            if (append) { std::copy(r, r + bytes_, &pending[start + i * bytes_]); }
            head_ = (head_ + 1) % capacity_;
            fill_ = std::min(capacity_, fill_ + 1);
        }
        total += count;
        lastRxEnd = rx + static_cast<double>(count) / bank_->rate_;
        if (rec && !finishing) {
            if (until > 0.0 && rx > until) {
                finishing = true;
                why = "until";
            } else if (rx - startRx > bank_->settings_.maxSeconds) {
                finishing = true;
                why = "max";
            }
        }
        // Gap marks before the ring and the file are of no use.
        const uint64_t keepFrom = rec ? fileStart : total - fill_;
        while (segments.size() > 1 && segments[1].first <= keepFrom) { segments.erase(segments.begin()); }
    }

    // The ring, oldest first (caller holds m).
    void ringInto(std::vector<uint8_t>& out) const {
        out.clear();
        out.reserve(fill_ * bytes_);
        const size_t first = (head_ + capacity_ - fill_) % capacity_;
        for (size_t k = 0; k < fill_; ++k) {
            const uint8_t* r = &ring_[((first + k) % capacity_) * bytes_];
            out.insert(out.end(), r, r + bytes_);
        }
    }
    size_t fill() const { return fill_; }
    size_t bytes() const { return bytes_; }

    IqBank* bank_;
    uint32_t frequencyHz;
    mutable std::mutex m;
    uint64_t total = 0;
    float scale = 0.0f;
    std::vector<std::pair<uint64_t, double>> segments;
    double lastRxEnd = -1.0;

    // Recording (under m).
    bool rec = false;
    bool finishing = false;
    std::FILE* file = nullptr;
    std::string path, reason, why;
    double until = 0.0, startRx = 0.0;
    uint64_t fileStart = 0, written = 0;
    double preSeconds = 0.0;
    std::vector<uint8_t> pending;

private:
    size_t bytes_;
    size_t capacity_;
    std::vector<uint8_t> ring_;
    size_t head_ = 0;
    size_t fill_ = 0;
};

IqBank::IqBank(IqSettings settings, double inputRate, std::string device, EventSink sink)
    : settings_(std::move(settings)),
      rate_(settings_.wide ? Channel::wideRateFor(inputRate) : Channel::channelRateFor(inputRate)),
      device_(std::move(device)),
      sink_(std::move(sink)) {
    if (enabled()) { writer_ = std::thread([this] { writer(); }); }
}

IqBank::~IqBank() {
    finishAll("end");
    {
        std::lock_guard<std::mutex> lock(wakeLock_);
        quit_ = true;
    }
    wake_.notify_all();
    if (writer_.joinable()) { writer_.join(); }
}

std::shared_ptr<IqTap> IqBank::attach(uint32_t frequencyHz) {
    if (!enabled()) { return nullptr; }
    std::lock_guard<std::mutex> lock(mutex_);
    auto& tap = taps_[frequencyHz];
    if (!tap) { tap = std::make_shared<Tap>(this, frequencyHz); }
    return tap;
}

void IqBank::detach(uint32_t frequencyHz, const char* why) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = taps_.find(frequencyHz);
    if (it == taps_.end()) { return; }
    {
        std::lock_guard<std::mutex> t(it->second->m);
        if (it->second->rec) {
            if (!it->second->finishing) {
                it->second->finishing = true;
                it->second->why = why;
            }
            closing_.push_back(it->second);
        }
    }
    taps_.erase(it);
}

void IqBank::rekey(uint32_t from, uint32_t to) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = taps_.find(from);
    if (it == taps_.end() || taps_.count(to)) { return; }
    taps_[to] = it->second;
    taps_.erase(it);
}

std::shared_ptr<IqBank::Tap> IqBank::nearest(uint32_t frequencyHz) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::shared_ptr<Tap> best;
    int64_t bestOff = NEAR_HZ + 1;
    for (const auto& [f, tap] : taps_) {
        const int64_t off = std::llabs(static_cast<int64_t>(f) - static_cast<int64_t>(frequencyHz));
        if (off <= NEAR_HZ && off < bestOff) {
            best = tap;
            bestOff = off;
        }
    }
    return best;
}

bool IqBank::record(uint32_t frequencyHz, double seconds, const std::string& reason) {
    if (!enabled()) { return false; }
    std::shared_ptr<Tap> tap = nearest(frequencyHz);
    if (!tap) { return false; }
    const double rx = rxNow_.load();
    IqEvent ev;
    {
        std::lock_guard<std::mutex> lock(tap->m);
        if (tap->rec && !tap->finishing) {
            // Extend: open-ended wins, otherwise the later end.
            if (seconds <= 0.0) {
                tap->until = 0.0;
            } else if (tap->until > 0.0) {
                tap->until = std::max(tap->until, rx + seconds);
            }
            return true;
        }
        if (tap->rec) { return false; }   // still being finished by the writer
        if (tap->scale <= 0.0f) {
            // No sample seen yet (a command right after the channel opened):
            // assume a -26 dBFS channel.
            tap->scale = static_cast<float>((settings_.ci16 ? 32767.0 : 127.0) * 0.25 / 0.05);
        }
        const double wall = unixNow_.load() > 0.0 ? unixNow_.load() : wallNow();
        tap->path = settings_.dir + "/" + device_ + "_" + utcStamp(wall) + "_" + std::to_string(tap->frequencyHz) +
                    ".sigmf-data";
        tap->file = std::fopen(tap->path.c_str(), "wb");
        if (!tap->file) {
            ev.event = "error";
            ev.frequencyHz = tap->frequencyHz;
            ev.file = tap->path;
            ev.message = "cannot create the IQ file";
        } else {
            tap->ringInto(tap->pending);
            tap->fileStart = tap->total - tap->fill();
            tap->preSeconds = static_cast<double>(tap->fill()) / rate_;
            tap->written = 0;
            tap->rec = true;
            tap->finishing = false;
            tap->why.clear();
            tap->reason = reason;
            tap->startRx = rx;
            tap->until = seconds > 0.0 ? rx + seconds : 0.0;
            ev.event = "started";
            ev.frequencyHz = tap->frequencyHz;
            ev.file = tap->path;
            ev.reason = reason;
            ev.format = settings_.ci16 ? "ci16_le" : "ci8";
            ev.rate = rate_;
            ev.scale = tap->scale;
            ev.preSeconds = tap->preSeconds;
        }
    }
    if (sink_) { sink_(ev); }
    {
        std::lock_guard<std::mutex> lock(wakeLock_);
    }
    wake_.notify_all();
    return ev.event == "started";
}

bool IqBank::stop(uint32_t frequencyHz, const char* why) {
    std::shared_ptr<Tap> tap = nearest(frequencyHz);
    if (!tap) { return false; }
    std::lock_guard<std::mutex> lock(tap->m);
    if (!tap->rec || tap->finishing) { return false; }
    tap->finishing = true;
    tap->why = why;
    return true;
}

void IqBank::limit(uint32_t frequencyHz, double seconds) {
    std::shared_ptr<Tap> tap = nearest(frequencyHz);
    if (!tap) { return; }
    const double end = rxNow_.load() + seconds;
    std::lock_guard<std::mutex> lock(tap->m);
    if (tap->rec && !tap->finishing && (tap->until <= 0.0 || tap->until > end)) { tap->until = end; }
}

bool IqBank::recording(uint32_t frequencyHz) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = taps_.find(frequencyHz);
    if (it == taps_.end()) { return false; }
    std::lock_guard<std::mutex> t(it->second->m);
    return it->second->rec && !it->second->finishing;
}

std::string IqBank::reason(uint32_t frequencyHz) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = taps_.find(frequencyHz);
    if (it == taps_.end()) { return ""; }
    std::lock_guard<std::mutex> t(it->second->m);
    return it->second->rec ? it->second->reason : "";
}

void IqBank::setClock(double rxSeconds, double wallSeconds) {
    rxNow_.store(rxSeconds);
    unixNow_.store(wallSeconds);
}

// Writes what has come in; closes finished recordings and reports them.
void IqBank::finish(const std::shared_ptr<Tap>& tap) {
    std::vector<uint8_t> data;
    bool done = false;
    IqEvent ev;
    {
        std::lock_guard<std::mutex> lock(tap->m);
        if (!tap->rec) { return; }
        data.swap(tap->pending);
        done = tap->finishing;
    }
    std::FILE* f = tap->file;
    if (f && !data.empty()) { std::fwrite(data.data(), 1, data.size(), f); }
    std::lock_guard<std::mutex> lock(tap->m);
    tap->written += data.size() / tap->bytes();
    if (!done) {
        if (f) { std::fflush(f); }
        return;
    }
    if (f) { std::fclose(f); }
    ev.event = "stopped";
    ev.frequencyHz = tap->frequencyHz;
    ev.file = tap->path;
    ev.reason = tap->reason;
    ev.why = tap->why;
    ev.format = settings_.ci16 ? "ci16_le" : "ci8";
    ev.rate = rate_;
    ev.scale = tap->scale;
    ev.preSeconds = tap->preSeconds;
    ev.samples = tap->written;
    // Wall-clock time of the file's first sample, then of each gap's end.
    double wall0 = 0.0;
    for (const auto& [idx, wall] : tap->segments) {
        if (idx <= tap->fileStart) { wall0 = wall + static_cast<double>(tap->fileStart - idx) / rate_; }
    }
    ev.segments.emplace_back(0, wall0);
    for (const auto& [idx, wall] : tap->segments) {
        if (idx > tap->fileStart && idx - tap->fileStart < tap->written) {
            ev.segments.emplace_back(idx - tap->fileStart, wall);
        }
    }
    tap->rec = false;
    tap->finishing = false;
    tap->file = nullptr;
    tap->pending.clear();
    tap->pending.shrink_to_fit();
    if (sink_) { sink_(ev); }
}

void IqBank::writer() {
    while (true) {
        {
            std::unique_lock<std::mutex> lock(wakeLock_);
            wake_.wait_for(lock, std::chrono::milliseconds(250), [this] { return quit_; });
            if (quit_) { return; }
        }
        std::vector<std::shared_ptr<Tap>> taps;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& [f, t] : taps_) { taps.push_back(t); }
            taps.insert(taps.end(), closing_.begin(), closing_.end());
        }
        for (const auto& t : taps) { finish(t); }
        std::lock_guard<std::mutex> lock(mutex_);
        closing_.erase(std::remove_if(closing_.begin(), closing_.end(), [](const std::shared_ptr<Tap>& t) {
                           std::lock_guard<std::mutex> l(t->m);
                           return !t->rec;
                       }),
                       closing_.end());
    }
}

void IqBank::finishAll(const char* why) {
    if (!enabled()) { return; }
    std::vector<std::shared_ptr<Tap>> taps;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [f, t] : taps_) { taps.push_back(t); }
        taps.insert(taps.end(), closing_.begin(), closing_.end());
    }
    for (const auto& t : taps) {
        std::lock_guard<std::mutex> lock(t->m);
        if (t->rec && !t->finishing) {
            t->finishing = true;
            t->why = why;
        }
    }
    // Wait for the writer (at most a few passes).
    for (int i = 0; i < 40; ++i) {
        bool busy = false;
        for (const auto& t : taps) {
            std::lock_guard<std::mutex> lock(t->m);
            busy = busy || t->rec;
        }
        if (!busy) { break; }
        wake_.notify_all();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

}  // namespace owx
