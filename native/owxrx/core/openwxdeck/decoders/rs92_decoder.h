#pragma once

#include <stddef.h>
#include <stdint.h>

#include "../models/sonde_telemetry.h"
#include "../models/sonde_type.h"
#include "sonde_decoder.h"

// Vaisala RS92-SGP, ported from OpenWXTTGO (rdzTTGOsonde's RS92.cpp and
// rs92gps.cpp, themselves from rs1729/RS and dxlAPRS).
//
// RS92 is the one family that does not broadcast its position: it relays the
// raw GPS pseudoranges it measures, and the receiver has to solve them
// against broadcast ephemeris. So a fix needs two things - four satellites in
// the frame, and a current RINEX navigation file in the flash filesystem,
// which Ephemeris::fetch() downloads. Without the file the frames still give
// the serial, the frame number and the time.
//
// On air the frame is Manchester coded and each byte is framed 8N1, so the
// radio hands over twenty bits for every one of the 234 bytes that follow the
// header. Those are unpacked here, corrected with the same Reed-Solomon
// decoder the RS41-GO path uses, and parsed by rs92_frame.cpp.
class Rs92Decoder : public SondeDecoder {
public:
    SondeType type() const override {
        return SondeType::RS92;
    }

    DecodeResult decode(
        const uint8_t* capturedPayload,
        size_t capturedLength,
        int8_t rssiDbm
    ) override;

private:
    static constexpr size_t FRAME_LENGTH = 240;

    // Unpacks the captured bit stream into frame_. Returns how many frame
    // bytes were recovered.
    size_t unpack(const uint8_t* payload, size_t length);

    uint8_t frame_[FRAME_LENGTH] = {};

    // 2.0.16.016 serial confirmation: a serial is reported only after
    // ID_CONFIRM_FRAMES frames in a row with a CRC-good CFG block carried
    // it (and it has the RS92 form letter + 7 digits). Frames whose CFG
    // block fails are reported under the confirmed serial, never their own.
    static constexpr int ID_CONFIRM_FRAMES = 2;
    char confirmedId_[9] = {};
    char candidateId_[9] = {};
    int candidateCount_ = 0;
    int lastFrameNumber_ = -1;

    // PTU calibration: 32 subframes of 16 bytes (one per frame, counter at
    // 0x17), collected per serial; then 66 coefficients (index + float).
    uint8_t calBytes_[32 * 16] = {};
    bool calSeen_[32] = {};
    int calCount_ = 0;
    bool calReady_ = false;
    float cal_[256] = {};

    bool acceptSerial(const char* id);
    void resetCalibration();
    void collectCalibration();
    void measurePtu(SondeTelemetry& telemetry) const;
};

// RS92 serials are one capital letter and seven digits (e.g. K4433216).
bool rs92SerialValid(const char* id);
