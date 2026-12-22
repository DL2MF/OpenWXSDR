#pragma once

#include <stddef.h>
#include <stdint.h>

#include "sonde_decoder.h"

// Graw DFM-06 / DFM-09 / DFM-17 and PS-15 (dropsonde) frame decoder.
//
// Ported from the DFM decoder in rdz_ttgo_sonde / OpenWXTTGO
// (src/DFM.cpp, Copyright (C) 2019 Hansi Reiser, dl9rdz, SPDX GPL-2.0+),
// itself derived from rs1729's work and oe5dxl's dxlAPRS serial search.
//
// Unlike RS41, a DFM frame carries only a slice of the telemetry: one CFG
// block (identity, calibration, battery) and two DAT blocks out of a
// nine-block cycle. Position, speed and time are therefore accumulated across
// frames, which makes this decoder stateful. reset() drops everything, and
// the decoder also drops its own state when the sonde's clock or position
// jumps, because that means a different sonde is now on the channel.
//
// The radio hands over 66 bytes: the DFM bitstream is Manchester coded, so
// the 33 frame bytes are the even-numbered bits of the capture. Both frame
// polarities are tried, since the two DFM sync patterns are exact
// complements and the SX1262 can only match one of them at a time.
class DfmDecoder : public SondeDecoder {
public:
    // 33 frame bytes, Manchester coded.
    static constexpr size_t CAPTURED_LENGTH = 66;
    static constexpr size_t FRAME_LENGTH = 33;

    SondeType type() const override { return SondeType::DFM; }

    // 1 = the frame bytes arrive inverted (the DFM-17 / DFM-06 sync word).
    void setProfileVariant(uint8_t variant) override { inverted_ = variant != 0; }

    DecodeResult decode(
        const uint8_t* capturedPayload,
        size_t capturedLength,
        int8_t rssiDbm
    ) override;

    void reset();

private:
    // --- bit plumbing ---------------------------------------------------
    static void manchesterToBytes(const uint8_t* captured, uint8_t* frame);
    static void deinterleave(const uint8_t* source, int blocks, uint8_t* bits);
    static uint32_t bitsToValue(const uint8_t* bits, int length);
    static void bitsToBytes(const uint8_t* bits, uint8_t* bytes, int blocks);

    // Extended Hamming(8,4). Returns the number of corrected bits, or -1 when
    // a block could not be corrected.
    static int checkBlock(uint8_t* code);
    static int hamming(uint8_t* coded, int blocks, uint8_t* decoded);

    // --- frame content --------------------------------------------------
    void decodeCfg(const uint8_t* cfg);
    void decodeDat(const uint8_t* dat);
    void findSerial(const uint8_t* cfg);
    void resolveSubtype();
    float temperature() const;
    void forgetSonde();

    // Identity search, after oe5dxl: a DFM serial is only trusted once the
    // same value has arrived from the same CFG channel often enough.
    static constexpr uint8_t ID_THRESHOLD = 2;
    static constexpr uint8_t ID_SLOTS = 50;

    // A UTC jump larger than this means a different sonde is on the channel.
    static constexpr int32_t MAX_ID_AGE_S = 1800;

    struct State {
        // identity search
        int idCount0;
        int idCount1;
        uint32_t lastFrameId;
        int lastFrameCount;
        uint8_t slotStart[ID_SLOTS];
        uint16_t slotData[ID_SLOTS * 2];
        uint8_t slotCount[ID_SLOTS * 2];
        uint8_t slotOk;
        uint8_t slotTop;

        // frame assembly
        uint16_t good;          // bitmask of DAT blocks seen this cycle
        uint32_t dateSeconds;   // UTC midnight-based seconds from DAT 8
        uint8_t frame;          // packet counter from DAT 0
        uint16_t msec;
        uint8_t lastDat;
        uint8_t cycleDone;      // 0 = running, 1 = complete, 2 = with gaps

        // DAT field layout: <= 2 classic, >= 3 the newer assignment
        uint8_t posMode;

        // frame polarity: 1 = DFM-17 or DFM-06, 0 = DFM-09
        uint8_t inverted;

        // calibration channels
        float meas[9];
        uint16_t measOk;
        uint8_t ptuChannel;
        uint8_t hasPressureSensor;
        // 1 = serial came from a two-frame (decimal) channel, 0 = DFM-06
        // style single frame. Splits channel 0x7/0x8 into PS-15 / DFM-06P.
        uint8_t serialPair;

        // resolved telemetry
        bool validId;
        char serial[10];
        uint8_t subtype;        // DfmSubtype
        double latitude;
        double longitude;
        double altitude;
        double horizontalSpeed;
        double verticalSpeed;
        double heading;
        uint8_t satellites;
        float batteryVoltage;
        float temperatureC;
        uint32_t utcSeconds;
        uint16_t utcMillis;
        uint8_t validPos;       // same bit meanings as OpenWXTTGO
    };

    State state_ = {};
    bool inverted_ = false;
};

// Resolved DFM model. Channels 0xA and 0xC are each shared by two models, so
// the CFG channel alone is not enough; polarity and calibration channel 6
// break the tie. Channel 0x7/0x8 is a DFM-06P with a single-frame serial and
// a Graw PS-15 dropsonde with a two-frame serial (rs1729 dfm09mod).
enum DfmSubtype : uint8_t {
    DFM_UNDEF = 0,
    DFM_UNKNOWN,
    DFM_06,
    DFM_06P,
    DFM_PS15,
    DFM_09,
    DFM_09P,
    DFM_17,
    DFM_17P
};

// "DFM-06", "DFM-09", "DFM-17" ... as OpenWXSDR and SondeHub spell them.
const char* dfmSubtypeName(uint8_t subtype);
