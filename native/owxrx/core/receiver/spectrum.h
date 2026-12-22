#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "../engine/fir.h"

namespace owx {

// The power spectrum of the whole SDR passband, for the band scan and for
// the Receiver tab. A Hann-windowed FFT of a block taken now and then from
// the stream, averaged over a few blocks: the scan needs to see a sonde's
// carrier stand out of the noise, not every sample.
class Spectrum {
public:
    // `size` must be a power of two. A new average is ready every
    // `intervalSeconds`, made of `averages` blocks spread over that time.
    Spectrum(double sampleRate, size_t size = 1024, unsigned averages = 8, double intervalSeconds = 0.5);

    // True when this call completed a new average.
    bool process(const cf32* iq, size_t count);

    // dB full scale per bin, lowest frequency first: bin size()/2 is the
    // centre frequency.
    const std::vector<float>& db() const { return db_; }

    size_t size() const { return size_; }
    double binHz() const { return sampleRate_ / static_cast<double>(size_); }

private:
    void transform();

    double sampleRate_;
    size_t size_;
    unsigned averages_;
    size_t hop_;                     // samples from one block's start to the next

    std::vector<float> window_;
    std::vector<cf32> block_;
    std::vector<cf32> work_;
    std::vector<float> sum_;
    std::vector<float> db_;

    size_t filled_ = 0;              // samples in block_
    size_t skip_ = 0;                // samples to pass over before the next block
    unsigned blocks_ = 0;            // blocks in sum_
};

// A carrier the scan found: where, and how far above the noise floor.
struct Peak {
    uint32_t frequencyHz;
    float snrDb;
};

// Carriers standing at least `thresholdDb` above the median of the spectrum,
// away from the DC spike and the band edges. Frequencies are rounded to
// `gridHz`, the sonde channel raster.
std::vector<Peak> findPeaks(const std::vector<float>& db, double sampleRate, uint32_t centerHz,
                            float thresholdDb, uint32_t gridHz = 5000);

}  // namespace owx
