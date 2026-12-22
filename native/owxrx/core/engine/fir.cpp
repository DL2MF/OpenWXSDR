#include "fir.h"

#include <cmath>

#ifndef M_PI
#define M_PI 3.14159265358979323846   // not in <cmath> under MSVC
#endif

namespace owx {

std::vector<float> designLowPass(size_t taps, double cutoffHz, double sampleRate) {
    std::vector<float> h(taps);
    const double fc = cutoffHz / sampleRate;
    const double mid = (static_cast<double>(taps) - 1.0) / 2.0;
    double sum = 0.0;

    for (size_t n = 0; n < taps; ++n) {
        const double x = static_cast<double>(n) - mid;
        const double sinc = x == 0.0 ? 2.0 * fc : std::sin(2.0 * M_PI * fc * x) / (M_PI * x);
        const double w = 0.42
            - 0.5 * std::cos(2.0 * M_PI * n / (taps - 1))
            + 0.08 * std::cos(4.0 * M_PI * n / (taps - 1));
        h[n] = static_cast<float>(sinc * w);
        sum += h[n];
    }

    for (float& v : h) {
        v = static_cast<float>(v / sum);
    }

    return h;
}

DecimatingFir::DecimatingFir(std::vector<float> taps, unsigned decimation)
    : taps_(taps.rbegin(), taps.rend()),     // stored reversed: the inner loop runs forward
      history_(taps_.size() - 1, cf32(0.0f, 0.0f)),
      decimation_(decimation) {}

void DecimatingFir::process(const cf32* in, size_t count, std::vector<cf32>& out) {
    const size_t keep = taps_.size() - 1;
    history_.insert(history_.end(), in, in + count);

    // history_[i .. i+taps) is the window whose newest sample is input i+keep.
    size_t i = phase_;
    const size_t available = history_.size() - keep;

    for (; i < available; i += decimation_) {
        // Interleaved re/im floats against the reversed taps: a plain dot
        // product the compiler vectorises.
        const float* x = reinterpret_cast<const float*>(history_.data() + i);
        const float* t = taps_.data();
        const size_t n = taps_.size();
        float re = 0.0f;
        float im = 0.0f;

        for (size_t k = 0; k < n; ++k) {
            re += x[2 * k] * t[k];
            im += x[2 * k + 1] * t[k];
        }

        out.emplace_back(re, im);
    }

    phase_ = static_cast<unsigned>(i - available);
    history_.erase(history_.begin(), history_.end() - static_cast<std::ptrdiff_t>(keep));
}

}  // namespace owx
