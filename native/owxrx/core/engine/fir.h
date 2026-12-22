#pragma once

#include <complex>
#include <cstddef>
#include <vector>

namespace owx {

using cf32 = std::complex<float>;

// Windowed-sinc (Blackman) low-pass taps, unity DC gain.
std::vector<float> designLowPass(size_t taps, double cutoffHz, double sampleRate);

// A complex FIR that only computes the outputs it keeps: cost per output is
// one pass over the taps, so a decimate-by-N stage costs 1/N of a full filter.
class DecimatingFir {
public:
    DecimatingFir(std::vector<float> taps, unsigned decimation);

    // Appends the decimated output of `count` input samples to `out`.
    void process(const cf32* in, size_t count, std::vector<cf32>& out);

    unsigned decimation() const { return decimation_; }

private:
    std::vector<float> taps_;
    std::vector<cf32> history_;      // last taps-1 inputs, then the new block
    unsigned decimation_;
    unsigned phase_ = 0;             // inputs to skip before the next output
};

}  // namespace owx
