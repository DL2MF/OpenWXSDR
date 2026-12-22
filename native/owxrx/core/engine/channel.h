#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "afsk_sync.h"
#include "fir.h"
#include "frame_sync.h"
#include "iq_tap.h"

namespace owx {

// One virtual receiver: a frequency inside the SDR's passband, mixed to zero,
// decimated to the channel rate, FM-demodulated and handed to one FrameSync
// per enabled family. Many channels share one dongle - an RTL-SDR at 2.4 Msps
// covers 2.4 MHz of the 400-406 MHz band at once, so every sonde in that
// window decodes in parallel rather than one after another as on the SX1262.
class Channel {
public:
    // The nominal channel rate. An input rate that is not a whole multiple
    // of it (Airspy: 2.5, 3, 6, 10 Msps) gets the nearest rate above it that
    // is: 6 Msps / 62 = 96.77 kHz. FrameSync and the filters take the actual
    // rate, the bit clock loop copes with a fractional samples-per-bit.
    static constexpr double CHANNEL_RATE = 96000.0;

    // Taps of each narrow filter at the channel rate.
    static constexpr size_t NARROW_TAPS = 64;

    // The furthest the AFC follows a carrier from the channel frequency.
    static constexpr float MAX_AFC_HZ = 6000.0f;

    Channel(double inputRate, double offsetHz, uint32_t frequencyHz,
            const std::vector<Profile>& profiles, FrameSync::Sink sink);

    void process(const cf32* iq, size_t count);

    uint32_t frequencyHz() const { return frequencyHz_; }
    float powerDb() const { return powerDb_; }

    // Where the carrier sits relative to the channel frequency, Hz (the wide
    // path's slow mean, not limited to the AFC range).
    float carrierOffsetHz() const { return dc_; }

    // Input rates that decimate to a channel rate of 96-120 kHz in two
    // integer stages.
    static bool supportsInputRate(double inputRate);

    // The channel rate used for an input rate, 0 if there is none.
    static double channelRateFor(double inputRate);

    double channelRate() const { return rate_; }

    // The rate a wide IQ tap gets: the first decimation stage's output,
    // halved while above 220 kHz (RTL-SDR 2.4 Msps: 240 kHz, +-96 kHz).
    static double wideRateFor(double inputRate);

    // IQ preservation: the baseband goes to this tap too (nullptr = none).
    // Only from the thread that runs process() or while it does not run.
    void setTap(std::shared_ptr<IqTap> tap);

private:
    uint32_t frequencyHz_;
    double rate_;

    // Mixer: a unit phasor advanced by multiplication, renormalised now and
    // then so rounding cannot let it grow or shrink.
    cf32 phasor_{1.0f, 0.0f};
    cf32 step_;
    unsigned renormalise_ = 0;

    std::unique_ptr<DecimatingFir> stage1_;   // none for a channel-rate input (IQ replay)
    std::unique_ptr<DecimatingFir> stage2_;
    double midRate_ = 0.0;

    std::shared_ptr<IqTap> tap_;
    std::unique_ptr<DecimatingFir> wideFir_;
    std::vector<cf32> wide_;

    // Wide path: the whole 48 kHz channel, FM-demodulated only to follow
    // the carrier. Its slow mean is how far the sonde sits off the channel
    // frequency (sondes drift, the band scan rounds to 5 kHz).
    cf32 previous_{0.0f, 0.0f};
    float dc_ = 0.0f;
    float dcAlpha_;
    float powerLinear_ = 1e-12f;
    float powerDb_ = -120.0f;

    // The carrier offset is mixed out before the narrow filters.
    static constexpr unsigned AFC_UPDATE = 64;
    cf32 afcPhasor_{1.0f, 0.0f};
    cf32 afcStep_{1.0f, 0.0f};
    unsigned afcCount_ = 0;

    // One narrow path per filter width the families need: a low-pass just
    // wide enough for the signal, so the FM discriminator sees the sonde and
    // not 48 kHz of noise. At the edge of reception that is the difference
    // between an FM discriminator above and below its threshold.
    struct Path {
        float cutoffHz = 0.0f;
        std::unique_ptr<DecimatingFir> filter;
        std::vector<cf32> out;
        cf32 previous{0.0f, 0.0f};
        float dc = 0.0f;
        std::vector<float> disc;
        std::vector<FrameSync*> syncs;
        std::vector<AfskSync*> afsk;      // iMet: Bell-202 tones behind the discriminator
    };
    std::vector<Path> paths_;

    std::vector<cf32> mixed_;
    std::vector<cf32> mid_;
    std::vector<cf32> base_;
    std::vector<cf32> tuned_;

    std::vector<std::unique_ptr<FrameSync>> syncs_;
    std::vector<std::unique_ptr<AfskSync>> afsk_;
};

}  // namespace owx
