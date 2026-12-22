#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../models/sonde_type.h"
#include "dfm_decoder.h"
#include "imet4_decoder.h"
#include "m10m20_decoder.h"
#include "rs41go_decoder.h"
#include "rs92_decoder.h"
#include "sonde_decoder.h"

// Maps a sonde family to its decoder.
//
// The application asks the receiver which RadioProfile produced a frame and
// hands the family to decode(); it never names a concrete decoder. Adding a
// family means adding a member here and one line in decoderFor().
class DecoderManager {
public:
    SondeDecoder* decoderFor(SondeType type);

    bool supports(SondeType type);

    // profileVariant identifies which of a family's radio profiles caught
    // the frame; only DFM currently cares, and only to know the polarity.
    DecodeResult decode(
        SondeType type,
        const uint8_t* capturedPayload,
        size_t capturedLength,
        int8_t rssiDbm,
        uint8_t profileVariant = 0
    );

    // A DFM sonde is only identified over several frames, and M10/M20 frame
    // repair learns from earlier frames, so those decoders carry state between them and has to be told when the channel changed.
    void resetStatefulDecoders();

private:
    Rs41GoDecoder rs41_;
    Rs92Decoder rs92_;
    DfmDecoder dfm_;
    M10M20Decoder m10m20_;
    Imet4Decoder imet4_;
};
