#include "dfm_decoder.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

namespace {

// Extended Hamming(8,4) parity-check matrix and the 1-bit error syndromes,
// as published with the DFM decoder in rs1729/RS.
const uint8_t PARITY[4][8] = {
    {0, 1, 1, 1, 1, 0, 0, 0},
    {1, 0, 1, 1, 0, 1, 0, 0},
    {1, 1, 0, 1, 0, 0, 1, 0},
    {1, 1, 1, 0, 0, 0, 0, 1}
};

const uint8_t SYNDROMES[8] = {0x7, 0xB, 0xD, 0xE, 0x8, 0x4, 0x2, 0x1};

// Cumulative days at the start of each month, index 1..12.
const uint16_t MONTH_DAYS[13] = {
    0, 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334
};

// Bits of State::validPos, matching the OpenWXTTGO meanings so the port can
// be compared against the original line by line.
constexpr uint8_t POS_LAT   = 0x01;
constexpr uint8_t POS_LON   = 0x02;
constexpr uint8_t POS_ALT   = 0x04;
constexpr uint8_t POS_VS    = 0x08;
constexpr uint8_t POS_HS    = 0x10;
constexpr uint8_t POS_DIR   = 0x20;
constexpr uint8_t POS_SATS  = 0x40;

// A position that jumps this far in one frame is a different sonde, not a
// balloon; the original uses the same quarter of a degree.
constexpr double POSITION_JUMP_DEGREES = 0.25;

}

const char* dfmSubtypeName(uint8_t subtype) {
    switch (subtype) {
        case DFM_06:
        case DFM_06P:
            return "DFM-06";
        case DFM_PS15:
            return "PS-15";
        case DFM_09:
        case DFM_09P:
            return "DFM-09";
        case DFM_17:
        case DFM_17P:
            return "DFM-17";
        default:
            return "DFM";
    }
}

/* ---------------------------------------------------------------- bits */

// The DFM bitstream is Manchester coded: every data bit is transmitted as a
// pair, and the first of the pair carries the value. The radio captured both
// halves, so the frame is the even-numbered bits of the capture.
void DfmDecoder::manchesterToBytes(const uint8_t* captured, uint8_t* frame) {
    for (size_t bit = 0; bit < FRAME_LENGTH * 8; ++bit) {
        const size_t rawBit = bit * 2;
        const uint8_t value =
            (captured[rawBit >> 3] >> (7 - (rawBit & 7))) & 0x01;

        frame[bit >> 3] = static_cast<uint8_t>((frame[bit >> 3] << 1) | value);
    }
}

void DfmDecoder::deinterleave(const uint8_t* source, int blocks, uint8_t* bits) {
    for (int j = 0; j < 8; ++j) {
        for (int i = 0; i < blocks; ++i) {
            const int index = blocks * j + i;
            const uint8_t bit =
                (source[index / 8] >> (7 - (index & 7))) & 0x01;

            bits[8 * i + j] = bit ? 0 : 1;
        }
    }
}

uint32_t DfmDecoder::bitsToValue(const uint8_t* bits, int length) {
    uint32_t value = 0;

    for (int i = 0; i < length; ++i) {
        value |= static_cast<uint32_t>(bits[i]) << (length - 1 - i);
    }

    return value;
}

void DfmDecoder::bitsToBytes(const uint8_t* bits, uint8_t* bytes, int blocks) {
    int i = 0;

    for (; i < blocks * 4; ++i) {
        bytes[i / 8] = static_cast<uint8_t>((bytes[i / 8] << 1) | (bits[i] ? 1 : 0));
    }

    // The last block contributes only a nibble.
    bytes[(i - 1) / 8] &= 0x0F;
}

// Returns 0 when the block was already correct, the corrected bit position
// (1-based) when one bit was fixed, and -1 when the block is beyond repair.
int DfmDecoder::checkBlock(uint8_t* code) {
    uint8_t syndrome[4];

    for (int i = 0; i < 4; ++i) {
        syndrome[i] = 0;

        for (int j = 0; j < 8; ++j) {
            syndrome[i] ^= PARITY[i][j] & code[j];
        }
    }

    const uint32_t value = bitsToValue(syndrome, 4);

    if (value == 0) {
        return 0;
    }

    int result = -1;

    for (int j = 0; j < 8; ++j) {
        if (value == SYNDROMES[j]) {
            result = j + 1;
            break;
        }
    }

    if (result > 0) {
        code[result - 1] ^= 0x01;
    }

    return result;
}

int DfmDecoder::hamming(uint8_t* coded, int blocks, uint8_t* decoded) {
    int corrected = 0;

    for (int i = 0; i < blocks; ++i) {
        const int result = checkBlock(coded + 8 * i);

        if (result < 0) {
            corrected = -1;
        } else if (corrected >= 0 && result > 0) {
            ++corrected;
        }

        // Systematic code: the first four bits of each block are the data.
        for (int j = 0; j < 4; ++j) {
            decoded[4 * i + j] = coded[8 * i + j];
        }
    }

    return corrected;
}

/* ------------------------------------------------------------- identity */

void DfmDecoder::forgetSonde() {
    memset(&state_, 0, sizeof(state_));
    state_.latitude = NAN;
    state_.longitude = NAN;
    state_.altitude = NAN;
    state_.horizontalSpeed = NAN;
    state_.verticalSpeed = NAN;
    state_.heading = NAN;
    state_.batteryVoltage = NAN;
    state_.temperatureC = NAN;
}

// A DFM serial is spread over consecutive CFG blocks and is only believable
// once the same value has arrived from the same channel often enough. This
// follows oe5dxl's finddfname() in dxlAPRS sondeudp.c, by way of OpenWXTTGO.
void DfmDecoder::findSerial(const uint8_t* cfg) {
    const uint8_t start = cfg[0];                     // CFG channel number
    const uint8_t half = cfg[3];                      // which half of the serial
    const uint16_t data = static_cast<uint16_t>((cfg[1] << 8) | cfg[2]);

    // Highest channel number carrying a single-frame serial. A two-frame
    // serial resolves through the same path.
    if (state_.idCount0 < ID_THRESHOLD && state_.idCount1 < ID_THRESHOLD) {
        const uint32_t candidate =
            (static_cast<uint32_t>(start) << 20) |
            (static_cast<uint32_t>(data) << 4) | half;

        if (start > (state_.lastFrameId >> 20)) {
            state_.lastFrameId = candidate;
            state_.lastFrameCount = 0;
        } else if (start == (state_.lastFrameId >> 20)) {
            if (candidate == state_.lastFrameId) {
                ++state_.lastFrameCount;

                uint32_t threshold = ID_THRESHOLD * 2;

                // A two-frame serial and anything that is not a DFM-06 get a
                // higher safety level before the serial is accepted.
                if (half <= 1) { threshold *= 2; }
                if ((start >> 4) != 6) { threshold *= 2; }

                if (static_cast<uint32_t>(state_.lastFrameCount) == threshold) {
                    const uint32_t id =
                        (static_cast<uint32_t>(start & 0x0F) << 20) |
                        (static_cast<uint32_t>(data) << 4) | half;

                    // Only accept a serial whose nibbles are all decimal:
                    // that is what makes it a real DFM serial rather than a
                    // stable piece of calibration data.
                    uint32_t check = id;
                    int digit = 0;

                    for (; digit < 6; ++digit) {
                        if ((check & 0x0F) > 9) { break; }
                        check >>= 4;
                    }

                    if (digit == 6) {
                        // Plain serial, no dxlAPRS "D" prefix: OpenWXSDR
                        // reports it that way, and a differing id made the
                        // same sonde appear twice on the map.
                        snprintf(state_.serial, sizeof(state_.serial), "%x", id);
                        state_.validId = true;
                        state_.subtype = DFM_UNDEF;
                        state_.ptuChannel = (start >> 4) & 0x0F;
                        state_.serialPair = 0;
                        return;
                    }

                    state_.lastFrameCount = 0;
                }
            } else {
                state_.lastFrameId = candidate;
                state_.lastFrameCount = 0;
            }
        }
    }

    // Two-frame serials: remember each channel's two halves until both have
    // been seen the same way often enough.
    uint8_t slot = 0;
    while (slot < state_.slotTop && state_.slotStart[slot] != start) { ++slot; }

    if (slot < state_.slotTop) {
        if (half <= 1 &&
            (state_.slotCount[2 * slot + half] == 0 ||
             state_.slotData[2 * slot + half] == data)) {

            state_.slotData[2 * slot + half] = data;

            if (state_.slotCount[2 * slot + half] < 255) {
                ++state_.slotCount[2 * slot + half];
            }

            const bool bothHalvesStable =
                state_.slotCount[2 * slot] > ID_THRESHOLD &&
                state_.slotCount[2 * slot + 1] > ID_THRESHOLD;

            const bool highChannelShortcut =
                state_.slotCount[2 * slot] > 0 &&
                state_.slotCount[2 * slot + 1] > 0 &&
                start == (state_.lastFrameId >> 20) &&
                (start >> 4) > 6;

            if ((bothHalvesStable || highChannelShortcut) && state_.idCount0 <= 1) {
                state_.idCount0 = state_.slotCount[2 * slot];
                state_.idCount1 = state_.slotCount[2 * slot + 1];
                state_.slotOk = slot;

                const uint32_t id =
                    ((static_cast<uint32_t>(state_.slotData[2 * slot]) << 16) |
                     state_.slotData[2 * slot + 1]) % 100000000UL;

                snprintf(state_.serial, sizeof(state_.serial), "%lu",
                         static_cast<unsigned long>(id));

                state_.validId = true;
                state_.subtype = DFM_UNDEF;
                state_.ptuChannel = (start >> 4) & 0x0F;
                state_.serialPair = 1;
            }
        } else {
            // The data changed, so this channel was not carrying a serial.
            state_.slotCount[2 * slot] = 0;
            state_.slotCount[2 * slot + 1] = 0;

            if (state_.slotOk == slot) {
                state_.idCount0 = 0;
                state_.idCount1 = 0;
            }
        }
    } else if (half <= 1 && state_.slotTop < ID_SLOTS) {
        state_.slotStart[state_.slotTop] = start;
        state_.slotCount[2 * state_.slotTop] = 0;
        state_.slotCount[2 * state_.slotTop + 1] = 0;
        state_.slotCount[2 * state_.slotTop + half] = 1;
        state_.slotData[2 * state_.slotTop + half] = data;

        if (state_.slotTop < ID_SLOTS - 1) { ++state_.slotTop; }
    }
}

// The CFG channel number alone cannot tell 0xA (DFM-09 or DFM-17) or 0xC
// (DFM-09P or DFM-17) apart. Frame polarity breaks the first tie and
// calibration channel 6 the second.
void DfmDecoder::resolveSubtype() {
    switch (state_.ptuChannel) {
        case 0x6:
            state_.subtype = DFM_06;
            break;
        case 0x7:
        case 0x8:
            // rs1729: a two-frame serial on 0x7/0x8 is the PS-15 dropsonde
            // (no PTU output), a DFM-06 style serial the DFM-06P.
            if (state_.serialPair) {
                state_.subtype = DFM_PS15;
                state_.hasPressureSensor = 0;
            } else {
                state_.subtype = DFM_06P;
                state_.hasPressureSensor = 1;
            }
            break;
        case 0xA:
            state_.subtype = state_.inverted ? DFM_17 : DFM_09;
            break;
        case 0xB:
            state_.subtype = DFM_17;
            break;
        case 0xC:
            if (state_.meas[6] < 220e3f) {
                state_.subtype = DFM_09P;
                state_.hasPressureSensor = 1;
            } else {
                state_.subtype = DFM_17;
            }
            break;
        case 0xD:
            state_.subtype = DFM_17P;
            state_.hasPressureSensor = 1;
            break;
        default:
            state_.subtype = DFM_UNKNOWN;
            break;
    }
}

// NTC thermistor, the same fit radiosonde_auto_rx uses.
float DfmDecoder::temperature() const {
    if (state_.subtype == DFM_UNDEF || state_.subtype == DFM_PS15) {
        return NAN;
    }

    float f = state_.meas[0];
    float f1 = state_.meas[3];
    float f2 = state_.meas[4];

    if (state_.hasPressureSensor) {
        f = state_.meas[1];
        f1 = state_.meas[5];
        f2 = state_.meas[6];
    }

    constexpr float BETA = 3260.0f;          // B/Kelvin, fit -55..+40 C
    constexpr float T0 = 25.0f + 273.15f;
    constexpr float R0 = 5.0e3f;
    constexpr float RF = 220e3f;

    if (f * f1 * f2 == 0.0f) {
        return NAN;
    }

    const float g = f2 / RF;
    const float r = (f - f1) / g;

    if (r <= 0.0f) {
        return NAN;
    }

    const float kelvin = 1.0f / (1.0f / T0 + logf(r / R0) / BETA);
    const float celsius = kelvin - 273.15f;

    if (celsius < -100.0f || celsius > 50.0f) {
        return NAN;
    }

    return celsius;
}

void DfmDecoder::decodeCfg(const uint8_t* cfg) {
    findSerial(cfg);

    const uint8_t channel = static_cast<uint8_t>(cfg[0] >> 4);

    if (channel <= 8) {
        const uint32_t value =
            (static_cast<uint32_t>(cfg[1]) << 12) |
            (static_cast<uint32_t>(cfg[2]) << 4) | cfg[3];
        const uint8_t exponent = cfg[0] & 0x0F;

        state_.meas[channel] = value / static_cast<float>(1UL << exponent);
        state_.measOk |= static_cast<uint16_t>(1U << channel);
    }

    // A PS-15 needs no calibration data to be named: its two-frame serial on
    // channel 0x7/0x8 is enough.
    const bool ps15Serial = state_.serialPair &&
        (state_.ptuChannel == 0x7 || state_.ptuChannel == 0x8);

    if (state_.validId && state_.subtype == DFM_UNDEF &&
        ((state_.measOk & (1U << 6)) != 0 || ps15Serial)) {
        resolveSubtype();
    }

    // Battery voltage lives on a different calibration channel depending on
    // whether the sonde carries a pressure sensor.
    if (state_.validId && state_.ptuChannel >= 0x0A && state_.subtype != DFM_UNDEF) {
        const uint8_t batteryChannel = state_.hasPressureSensor ? 0x7 : 0x5;

        if (channel == batteryChannel) {
            const uint16_t value =
                static_cast<uint16_t>((cfg[1] << 8) | cfg[2]);

            state_.batteryVoltage = value / 1000.0f;
        }
    }
}

/* ------------------------------------------------------------ telemetry */

// One DAT block out of the nine-block cycle. Two field layouts exist: dat[2]
// of block 0 selects between them, and decoding a new-layout sonde with the
// classic offsets yields garbage.
void DfmDecoder::decodeDat(const uint8_t* dat) {
    const uint8_t block = dat[6];

    if (block == 8) {
        const int year = (dat[0] << 4) + (dat[1] >> 4);
        const int month = dat[1] & 0x0F;
        const int day = dat[2] >> 3;
        const int hour = ((dat[2] & 0x07) << 2) + (dat[3] >> 6);
        const int minute = dat[3] & 0x3F;

        state_.satellites = dat[4];
        state_.validPos |= POS_SATS;

        int32_t days = (year - 1970) * 365 + (year - 1969) / 4;

        if (month <= 12) {
            days += MONTH_DAYS[month];
            if ((year % 4) == 0 && month > 2) { ++days; }
        }

        const int32_t seconds =
            (days + day - 1) * (60 * 60 * 24) + hour * 3600 + minute * 60;

        // A clock that jumps is a different sonde on the same channel. The
        // first date block of a session is not a jump, which is why this is
        // guarded rather than compared against a zero baseline.
        if (state_.dateSeconds != 0 &&
            seconds - static_cast<int32_t>(state_.dateSeconds) > MAX_ID_AGE_S) {
            forgetSonde();
        }

        state_.dateSeconds = static_cast<uint32_t>(seconds);
        state_.good |= 0x100;
    } else if (block > 8) {
        return;
    }

    // Fields that must only be published once a cycle is complete, so an
    // export never mixes halves of two different seconds.
    if (block == 8 || block < state_.lastDat) {
        if ((state_.good & 0x102) == 0x102) {
            state_.utcSeconds = state_.dateSeconds + state_.msec / 1000;
            state_.utcMillis = static_cast<uint16_t>(state_.msec % 1000);
        }

        state_.temperatureC = temperature();
        state_.cycleDone = ((state_.good & 0x11F) == 0x11F) ? 1 : 2;
        state_.good = 0;
        state_.lastDat = 0;
    } else {
        state_.lastDat = block;
    }

    state_.good |= static_cast<uint16_t>(1U << block);

    const uint32_t u32 =
        (static_cast<uint32_t>(dat[0]) << 24) |
        (static_cast<uint32_t>(dat[1]) << 16) |
        (static_cast<uint32_t>(dat[2]) << 8) |
        static_cast<uint32_t>(dat[3]);
    const uint16_t u16 = static_cast<uint16_t>((dat[4] << 8) | dat[5]);

    const bool classicLayout = state_.posMode <= 2;

    switch (block) {
        case 0: {
            state_.frame = dat[3];
            state_.posMode = dat[2];

            if (dat[2] <= 1 || dat[2] >= 5) { state_.posMode = 2; }

            if (state_.posMode >= 3) {
                state_.msec = static_cast<uint16_t>((dat[0] << 8) | dat[1]);
                state_.horizontalSpeed = u16 * 0.01;

                if (u16 != 0) { state_.validPos |= POS_HS; }
                else { state_.validPos &= static_cast<uint8_t>(~POS_HS); }
            }
            break;
        }

        case 1: {
            if (classicLayout) {
                state_.msec = u16;
            } else {
                const double latitude = static_cast<int32_t>(u32) * 0.0000001;
                const double heading = u16 * 0.01;

                if (latitude != 0.0 && !isnan(state_.latitude) &&
                    state_.latitude != 0.0 &&
                    fabs(latitude - state_.latitude) > POSITION_JUMP_DEGREES) {
                    forgetSonde();
                }

                state_.latitude = latitude;
                state_.heading = heading;

                if (latitude != 0.0 || heading != 0.0) { state_.validPos |= POS_LAT | POS_DIR; }
                else { state_.validPos &= static_cast<uint8_t>(~(POS_LAT | POS_DIR)); }
            }
            break;
        }

        case 2: {
            if (classicLayout) {
                const double latitude = static_cast<int32_t>(u32) * 0.0000001;

                if (latitude != 0.0 && !isnan(state_.latitude) &&
                    state_.latitude != 0.0 &&
                    fabs(latitude - state_.latitude) > POSITION_JUMP_DEGREES) {
                    forgetSonde();
                }

                state_.latitude = latitude;
                state_.horizontalSpeed = u16 * 0.01;

                if (latitude != 0.0 || u16 != 0) { state_.validPos |= POS_LAT | POS_HS; }
                else { state_.validPos &= static_cast<uint8_t>(~(POS_LAT | POS_HS)); }
            } else {
                const double longitude = static_cast<int32_t>(u32) * 0.0000001;
                const double vertical = static_cast<int16_t>(u16) * 0.01;

                if (longitude != 0.0 && !isnan(state_.longitude) &&
                    state_.longitude != 0.0 &&
                    fabs(longitude - state_.longitude) > POSITION_JUMP_DEGREES) {
                    forgetSonde();
                }

                state_.longitude = longitude;
                state_.verticalSpeed = vertical;

                if (longitude != 0.0 || u16 != 0) { state_.validPos |= POS_LON | POS_VS; }
                else { state_.validPos &= static_cast<uint8_t>(~(POS_LON | POS_VS)); }
            }
            break;
        }

        case 3: {
            if (classicLayout) {
                const double longitude = static_cast<int32_t>(u32) * 0.0000001;
                const double heading = u16 * 0.01;

                if (longitude != 0.0 && !isnan(state_.longitude) &&
                    state_.longitude != 0.0 &&
                    fabs(longitude - state_.longitude) > POSITION_JUMP_DEGREES) {
                    forgetSonde();
                }

                state_.longitude = longitude;
                state_.heading = heading;

                if (longitude != 0.0 || heading != 0.0) { state_.validPos |= POS_LON | POS_DIR; }
                else { state_.validPos &= static_cast<uint8_t>(~(POS_LON | POS_DIR)); }
            } else {
                const double altitude = u32 * 0.01;

                state_.altitude = altitude;

                if (altitude != 0.0) { state_.validPos |= POS_ALT; }
                else { state_.validPos &= static_cast<uint8_t>(~POS_ALT); }
            }
            break;
        }

        case 4: {
            if (classicLayout) {
                const double altitude = u32 * 0.01;
                const double vertical = static_cast<int16_t>(u16) * 0.01;

                state_.altitude = altitude;
                state_.verticalSpeed = vertical;

                if (altitude != 0.0 || u16 != 0) { state_.validPos |= POS_ALT | POS_VS; }
                else { state_.validPos &= static_cast<uint8_t>(~(POS_ALT | POS_VS)); }
            }
            break;
        }

        default:
            break;
    }
}

/* ----------------------------------------------------------------- api */

void DfmDecoder::reset() {
    forgetSonde();
}

DecodeResult DfmDecoder::decode(
    const uint8_t* capturedPayload,
    size_t capturedLength,
    int8_t rssiDbm
) {
    DecodeResult result;
    result.telemetry.type = SondeType::DFM;
    result.telemetry.rssiDbm = rssiDbm;

    if (capturedPayload == nullptr || capturedLength < CAPTURED_LENGTH) {
        result.status = DecodeStatus::WrongLength;
        return result;
    }

    uint8_t frame[FRAME_LENGTH] = {};
    manchesterToBytes(capturedPayload, frame);

    // Polarity comes from the sync word the radio matched, never from the
    // frame: complementing an extended Hamming(8,4) codeword yields another
    // valid codeword, so both polarities decode cleanly and only the profile
    // knows which one is real.
    uint8_t working[FRAME_LENGTH];
    for (size_t i = 0; i < FRAME_LENGTH; ++i) {
        working[i] = inverted_ ? static_cast<uint8_t>(~frame[i]) : frame[i];
    }

    uint8_t codedCfg[7 * 8];
    uint8_t codedDat1[13 * 8];
    uint8_t codedDat2[13 * 8];

    deinterleave(working, 7, codedCfg);
    deinterleave(working + 7, 13, codedDat1);
    deinterleave(working + 20, 13, codedDat2);

    uint8_t bitsCfg[7 * 4];
    uint8_t bitsDat1[13 * 4];
    uint8_t bitsDat2[13 * 4];

    const int cfgErrors = hamming(codedCfg, 7, bitsCfg);
    const int dat1Errors = hamming(codedDat1, 13, bitsDat1);
    const int dat2Errors = hamming(codedDat2, 13, bitsDat2);

    if (cfgErrors < 0 || dat1Errors < 0 || dat2Errors < 0) {
        result.status = DecodeStatus::FecFailed;
        return result;
    }

    // Consistent with radiosonde_auto_rx: more than four corrected bits in a
    // DAT block means the block is probably still wrong, so it is not treated
    // as a good frame.
    if (dat1Errors > 4 || dat2Errors > 4) {
        result.status = DecodeStatus::FecFailed;
        return result;
    }

    uint8_t cfg[4] = {};
    uint8_t dat1[7] = {};
    uint8_t dat2[7] = {};

    bitsToBytes(bitsCfg, cfg, 7);
    bitsToBytes(bitsDat1, dat1, 13);
    bitsToBytes(bitsDat2, dat2, 13);

    result.telemetry.correctedErrors =
        static_cast<uint8_t>(cfgErrors + dat1Errors + dat2Errors);

    // Channel 0xA is a DFM-17 in this polarity and a DFM-09 in the other.
    state_.inverted = inverted_ ? 1 : 0;
    result.telemetry.headerValid = true;
    result.telemetry.fecValid = true;

    decodeCfg(cfg);
    decodeDat(dat1);
    decodeDat(dat2);

    if (!state_.validId) {
        // The frame decoded, but a DFM only reveals its serial over several
        // CFG blocks. Reporting it now would put an unnamed sonde on the map.
        result.status = DecodeStatus::SerialNotResolved;
        return result;
    }

    SondeTelemetry& telemetry = result.telemetry;

    strncpy(telemetry.serial, state_.serial, sizeof(telemetry.serial) - 1);
    strncpy(telemetry.typeLabel, dfmSubtypeName(state_.subtype),
            sizeof(telemetry.typeLabel) - 1);

    telemetry.valid = true;
    telemetry.statusValid = true;
    telemetry.statusCrcValid = true;
    telemetry.frameNumber = state_.frame;
    telemetry.batteryVoltage = state_.batteryVoltage;
    telemetry.temperatureC = state_.temperatureC;
    telemetry.utcSeconds = state_.utcSeconds;
    telemetry.utcMillis = state_.utcMillis;   // 2.0.18.007: ms kept, time as sent
    telemetry.timeRef = SondeTelemetry::TIME_REF_UTC;   // DFM sends UTC (rs1729 dfm09mod)
    telemetry.satellites = state_.satellites;

    telemetry.latitude = state_.latitude;
    telemetry.longitude = state_.longitude;
    telemetry.altitudeMetres = state_.altitude;
    telemetry.horizontalSpeedMps = state_.horizontalSpeed;
    telemetry.verticalSpeedMps = state_.verticalSpeed;
    telemetry.headingDegrees = state_.heading;

    const bool positionUsable =
        (state_.validPos & (POS_LAT | POS_LON | POS_ALT)) ==
            (POS_LAT | POS_LON | POS_ALT) &&
        !isnan(state_.latitude) && !isnan(state_.longitude);

    telemetry.gpsInfoValid = true;
    telemetry.positionValid = positionUsable;

    result.status = positionUsable ? DecodeStatus::Valid : DecodeStatus::ValidNoGpsFix;
    return result;
}
