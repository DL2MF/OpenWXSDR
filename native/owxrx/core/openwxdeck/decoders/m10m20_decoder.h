#pragma once

#include <stddef.h>
#include <stdint.h>

#include "sonde_decoder.h"

// Meteomodem M10 and M20.
//
// Ported from OpenWXTTGO's M10M20.cpp (rdzTTGOsonde, GPL-2.0+), whose frame
// repair follows OE5DXL's sondeudp. One decoder serves both models: they
// share bit rate and frame header, and the first frame bytes say which one
// transmitted (64 9F 20 = M10, 45 20 = M20).
//
// The decoder keeps state between frames: bytes that stayed the same over
// many good frames are used to repair a frame whose CRC fails. That state
// belongs to one sonde, so reset() must be called when the channel changes.
class M10M20Decoder : public SondeDecoder {
public:
    SondeType type() const override { return SondeType::M10; }

    DecodeResult decode(
        const uint8_t* capturedPayload,
        size_t capturedLength,
        int8_t rssiDbm
    ) override;

    void reset();

    // 2.0.17.001 serial confirmation (field report: M10 gateways uploaded
    // several invalid serials to OpenWX and SondeHub). A serial is reported
    // only after ID_CONFIRM_FRAMES CRC-good frames in a row carried it with
    // its serial bytes received, not filled in by the frame repair, and in
    // the printed form (year digit 0-9, month 01-12, digit, 5 digits).
    // Until then frames come out as SerialNotResolved (the channel stays
    // open, nothing is uploaded). A frame with another serial never comes
    // out under its own serial until that one is confirmed the same way.
    static constexpr int ID_CONFIRM_FRAMES = 2;
    const char* confirmedSerial() const { return confirmedId_; }

private:
    static constexpr size_t FRAME_LENGTH = 101;

    bool decodeM10(uint8_t* data, DecodeResult& result);
    bool decodeM20(uint8_t* data, DecodeResult& result);

    // Last value and how many good frames in a row it held, per byte.
    uint8_t fixBytes_[FRAME_LENGTH] = {};
    uint8_t fixCount_[FRAME_LENGTH] = {};

    bool acceptSerial(const char* serial, bool serialRepaired, bool timeKnown, uint32_t gpsSeconds);

    char confirmedId_[12] = {};
    char candidateId_[12] = {};
    int candidateCount_ = 0;
    uint32_t candidateSeconds_ = 0;
    bool candidateTimeKnown_ = false;
};

// M10/M20 serials as printed on the sonde: AAB-C-DDDDD, A = year digit 0-9,
// AB.. month 01-12 (e.g. 506-2-14816, 901-2-04660).
bool m10SerialValid(const char* serial);
