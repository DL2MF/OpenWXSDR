#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Physical-layer profiles, one per sonde family and polarity.
//
// These are the same numbers as OpenWXDeck's src/config.h, on purpose: the
// FrameSync stage below behaves like the SX1262 in the handhelds - it finds
// the sync word in the bit stream and hands over the bytes that follow it,
// assembled MSB first exactly as the chip delivers them. That makes the
// decoders ported from OpenWXDeck usable unchanged, and a frame captured by an
// RTL-SDR byte-identical to one captured by a T-Deck.
namespace owx {

enum class Family : uint8_t {
    Unknown = 0,
    RS41,
    RS92,
    DFM,
    M10M20,
    IMET,       // Intermet iMet-1-RS / iMet-4: 1200 baud Bell-202 AFSK, 8N1 (2.0.16.012)
};

const char* familyName(Family family);

struct Profile {
    Family family;
    uint8_t variant;                 // 0 normal, 1 inverted polarity (DFM, M10/M20)
    uint32_t bitRate;                // air bits per second
    uint32_t deviationHz;            // the sonde's own FM deviation
    uint32_t filterHz;               // channel low-pass before the discriminator, one side
    std::vector<uint8_t> syncWord;   // air bits, MSB first, as given to the SX1262
    size_t capturedLength;           // bytes handed over after the sync word

    // True where OpenWXDeck's decoder takes the polarity as its variant and
    // inverts the frame itself (DFM, M10/M20). Elsewhere FrameSync delivers
    // the bits already turned the right way up.
    bool decoderHandlesPolarity;

    // Audio-subcarrier families (iMet): the FM discriminator carries Bell-202
    // tones, not the data bits. Channel hands such a profile to an AfskSync
    // instead of a FrameSync; syncWord and capturedLength are unused.
    bool afsk = false;
};

// RS41 and RS92 carry one profile each; DFM and M10/M20 have two sync words
// that are each other's complement. The FrameSync correlator tests both
// polarities of every pattern anyway (an RTL-SDR's spectrum may be mirrored),
// and reports which one matched as the variant.
const std::vector<Profile>& defaultProfiles();

}  // namespace owx
