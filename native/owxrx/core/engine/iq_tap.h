#pragma once

#include <cstddef>

#include "fir.h"

namespace owx {

// Unidentified sonde detection (IQ preservation): a channel hands its
// baseband to a tap after the decimation - the channel rate (~96 kHz,
// +-24 kHz) or, for a wide tap, the first stage's output (~200-300 kHz).
// Called on the DSP thread that runs the channel.
class IqTap {
public:
    virtual ~IqTap() = default;
    virtual bool wide() const = 0;
    virtual void push(const cf32* iq, size_t count) = 0;
};

}  // namespace owx
