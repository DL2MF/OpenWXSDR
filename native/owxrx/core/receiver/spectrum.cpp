#include "spectrum.h"

#include <algorithm>
#include <cmath>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace owx {

Spectrum::Spectrum(double sampleRate, size_t size, unsigned averages, double intervalSeconds)
    : sampleRate_(sampleRate),
      size_(size),
      averages_(std::max(1u, averages)),
      hop_(std::max(size, static_cast<size_t>(sampleRate * intervalSeconds / std::max(1u, averages)))),
      window_(size),
      block_(size),
      work_(size),
      sum_(size, 0.0f),
      db_(size, -120.0f) {
    // Hann, scaled so a full-scale tone reads 0 dB.
    double gain = 0.0;
    for (size_t i = 0; i < size_; ++i) {
        window_[i] = static_cast<float>(0.5 - 0.5 * std::cos(2.0 * M_PI * i / size_));
        gain += window_[i];
    }
    for (float& w : window_) { w = static_cast<float>(w / gain); }
}

bool Spectrum::process(const cf32* iq, size_t count) {
    bool ready = false;

    while (count > 0) {
        if (skip_ > 0) {
            const size_t n = std::min(skip_, count);
            skip_ -= n;
            iq += n;
            count -= n;
            continue;
        }

        const size_t n = std::min(size_ - filled_, count);
        std::copy(iq, iq + n, block_.begin() + static_cast<std::ptrdiff_t>(filled_));
        filled_ += n;
        iq += n;
        count -= n;

        if (filled_ < size_) { break; }

        transform();
        filled_ = 0;
        skip_ = hop_ - size_;

        if (++blocks_ == averages_) {
            for (size_t i = 0; i < size_; ++i) {
                // FFT-shift: negative frequencies first.
                const float p = sum_[(i + size_ / 2) % size_] / static_cast<float>(averages_);
                db_[i] = 10.0f * std::log10(p + 1e-14f);
            }
            std::fill(sum_.begin(), sum_.end(), 0.0f);
            blocks_ = 0;
            ready = true;
        }
    }

    return ready;
}

// In-place iterative radix-2 FFT over work_.
void Spectrum::transform() {
    for (size_t i = 0; i < size_; ++i) { work_[i] = block_[i] * window_[i]; }

    for (size_t i = 1, j = 0; i < size_; ++i) {
        size_t bit = size_ >> 1;
        for (; j & bit; bit >>= 1) { j ^= bit; }
        j ^= bit;
        if (i < j) { std::swap(work_[i], work_[j]); }
    }

    for (size_t length = 2; length <= size_; length <<= 1) {
        const double angle = -2.0 * M_PI / static_cast<double>(length);
        const cf32 step(static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle)));
        for (size_t start = 0; start < size_; start += length) {
            cf32 w(1.0f, 0.0f);
            for (size_t k = 0; k < length / 2; ++k) {
                const cf32 a = work_[start + k];
                const cf32 b = work_[start + k + length / 2] * w;
                work_[start + k] = a + b;
                work_[start + k + length / 2] = a - b;
                w *= step;
            }
        }
    }

    for (size_t i = 0; i < size_; ++i) { sum_[i] += std::norm(work_[i]); }
}

std::vector<Peak> findPeaks(const std::vector<float>& db, double sampleRate, uint32_t centerHz,
                            float thresholdDb, uint32_t gridHz) {
    std::vector<Peak> peaks;
    const size_t n = db.size();
    if (n < 16) { return peaks; }

    std::vector<float> sorted(db);
    std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n / 2), sorted.end());
    const float floor = sorted[n / 2];
    const float level = floor + thresholdDb;

    const double binHz = sampleRate / static_cast<double>(n);
    const double edgeHz = sampleRate * 0.45;
    const double dcHz = 8000.0;

    auto offsetOf = [&](double bin) { return (bin - static_cast<double>(n / 2)) * binHz; };

    size_t i = 0;
    while (i < n) {
        if (db[i] < level) { ++i; continue; }

        // One run of bins above the level is one carrier.
        double weighted = 0.0, total = 0.0;
        float top = db[i];
        size_t j = i;
        for (; j < n && db[j] >= level; ++j) {
            const double p = std::pow(10.0, db[j] / 10.0);
            weighted += p * static_cast<double>(j);
            total += p;
            top = std::max(top, db[j]);
        }

        const double offset = offsetOf(weighted / total);
        i = j;

        if (std::fabs(offset) > edgeHz || std::fabs(offset) < dcHz) { continue; }

        const double absolute = static_cast<double>(centerHz) + offset;
        const double snapped = std::round(absolute / gridHz) * gridHz;
        peaks.push_back({static_cast<uint32_t>(snapped), top - floor});
    }

    return peaks;
}

}  // namespace owx
