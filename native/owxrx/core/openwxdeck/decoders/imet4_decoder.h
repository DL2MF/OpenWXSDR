#pragma once

#include <stddef.h>
#include <stdint.h>

#include "sonde_decoder.h"

// Intermet iMet-4 / iMet-1-RS decoder (OpenWXSDR2 2.0.16.012).
//
// Input is one burst from owx::AfskSync: CRC-checked iMet packets back to
// back (SOH 0x01, id, payload, CRC-16 big endian). Packet layouts as in
// rs1729's imet1rs_dft.c, all little endian:
//   0x01 PTU   frame u16, P u24 /100 hPa, T s16 /100 C, U u16 /100 %, Vbat u8 /10
//   0x04 ePTU  as PTU, then Tint, Tpr, Tu s16 /100 C
//   0x02 GPS   lat f32, lon f32, alt u16 - 5000 m, sats u8, hh mm ss
//   0x05 eGPS  as GPS, then vE vN vU f32 m/s before hh mm ss
//   0x03 XDATA N, N bytes (ozone etc., ignored)
//
// The sonde sends no serial number. As radiosonde_auto_rx does, its identity
// is the power-on time: GPS time less the frame counter (one frame a second
// on an iMet-4, two on an iMet-1, told apart from two bursts). owxrx reports
// it as powerOnUtc; OpenWXSDR hashes it with the frequency into the same
// "IMET-xxxxxxxx" id SondeHub already knows from other receivers. The serial
// here, "IM" + power-on time in hex, only keeps sondes apart inside owxrx.
// Without a GPS fix (fewer than 4 satellites) the time is not usable: the
// frame counts as heard, nothing is reported.
class Imet4Decoder : public SondeDecoder {
public:
    SondeType type() const override { return SondeType::IMET4; }

    DecodeResult decode(const uint8_t* capturedPayload, size_t capturedLength, int8_t rssiDbm) override;

    void reset();

    // Tests: the UTC "now" that supplies the date to the sonde's hh:mm:ss
    // (0 = system clock).
    void setNow(int64_t unixSeconds) { now_ = unixSeconds; }

    // Whole-day UTC time for an hh:mm:ss near `now` (auto_rx fix_datetime:
    // around midnight the date follows the sonde's hour).
    static int64_t utcFor(int hour, int minute, int second, int64_t now);

private:
    int64_t now_ = 0;
    bool imet1_ = false;
    int64_t previousUtc_ = 0;
    uint32_t previousFrame_ = 0;
    int64_t latchedPowerOn_ = 0;
};
