#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../models/sonde_telemetry.h"
#include "../models/sonde_type.h"

// Outcome of a decode attempt. Shared by every sonde family so the
// application layer never switches on the family to interpret a result.
enum class DecodeStatus {
    Valid,                     // frame good, position usable
    ValidNoGpsFix,             // frame good, no usable position yet
    NoDecoder,                 // no decoder registered for this family
    SerialNotResolved,         // frame good, identity not established yet
    WrongLength,
    BadFrameType,
    FecFailed,
    StatusMissing,
    StatusCrcFailed,
    PositionMissingOrInvalid
};

struct DecodeResult {
    DecodeStatus status = DecodeStatus::WrongLength;
    SondeTelemetry telemetry;
};

inline bool decodeStatusIsValid(DecodeStatus status) {
    return status == DecodeStatus::Valid ||
           status == DecodeStatus::ValidNoGpsFix;
}

const char* decodeStatusText(DecodeStatus status);

// One radiosonde family's frame decoder.
//
// Implementations receive the bytes the radio captured after the sync word,
// exactly as the family's RadioProfile described them, and are responsible for
// every family-specific step: descrambling, FEC, CRC, framing and geodesy.
class SondeDecoder {
public:
    virtual ~SondeDecoder() = default;

    virtual SondeType type() const = 0;

    // Which RadioProfile variant captured the frame that is about to be
    // handed over. A family whose profiles differ only in framing needs this:
    // DFM's two sync words select the frame polarity, and nothing in the
    // frame itself can tell them apart - complementing an extended
    // Hamming(8,4) codeword yields another valid codeword. Families with one
    // profile ignore it.
    virtual void setProfileVariant(uint8_t variant) { (void)variant; }

    virtual DecodeResult decode(
        const uint8_t* capturedPayload,
        size_t capturedLength,
        int8_t rssiDbm
    ) = 0;
};
