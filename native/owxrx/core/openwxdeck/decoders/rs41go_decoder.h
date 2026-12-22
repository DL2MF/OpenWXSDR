#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../models/sonde_telemetry.h"
#include "../models/sonde_type.h"
#include "sonde_decoder.h"

// The RS41 decoder, from OpenWXTTGO (rdzTTGOsonde's RS41.cpp), ported to this
// firmware's frame and telemetry types. It is the only RS41 decoder here;
// decoders.rs41 in config.yaml switches the family on and off.
//
// What it does, and how it differs from a plain frame reader:
// - Reed-Solomon with dxlAPRS/Karn's decoder, each of the two codewords
//   written back on its own when it could be corrected;
// - the frame is read block by block (type, length, CRC), and every block
//   whose own CRC is good is used, whatever happened to the others;
// - the new X-series position (0x82) and satellite (0x83) blocks;
// - temperature, humidity and pressure from the calibration subframes;
// - identity, time and satellites carried over from earlier frames, as the
//   OpenWXTTGO receiver keeps them, for a frame whose status block was lost.
class Rs41GoDecoder : public SondeDecoder {
public:
    SondeType type() const override {
        return SondeType::RS41;
    }

    DecodeResult decode(
        const uint8_t* capturedPayload,
        size_t capturedLength,
        int8_t rssiDbm
    ) override;

private:
    static constexpr size_t FRAME_LENGTH = 320;

    // The 51 calibration rows of 16 bytes, as the sonde sends them one per
    // frame, and which of them have arrived.
    struct Calibration {
        uint64_t valid = 0;
        uint8_t raw[51 * 16] = {};
    };

    void processSubframe(const uint8_t* bytes, int row);
    void readMeasurements(const uint8_t* block, SondeTelemetry& telemetry);
    float calFloat(size_t offset) const;

    Calibration calibration_;

    // What the last good status block said, for a frame without one.
    char lastSerial_[9] = "";
    uint32_t lastFrame_ = 0;
    uint32_t lastStatusMs_ = 0;
    float lastBattery_ = NAN;
    uint32_t lastUtc_ = 0;
    uint32_t lastUtcMs_ = 0;
    uint32_t lastUtcFrame_ = 0;
    uint16_t lastUtcMillis_ = 0;
    uint8_t lastUtcRef_ = 0;
    uint8_t lastSats_ = 0;

    // The sonde of lastSerial_ sent an encrypted (0x80) block: RS41-SGM.
    bool lastEncrypted_ = false;

    // Burst/kill timer countdown from calibration row 0x32 (once per 51
    // frames) and the frame it came with; -1 = none or not active (0xFFFF).
    int32_t countdownS_ = -1;
    uint32_t countdownFrame_ = 0;
};
