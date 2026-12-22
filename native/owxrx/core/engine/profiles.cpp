#include "profiles.h"

namespace owx {

const char* familyName(Family family) {
    switch (family) {
        case Family::RS41: return "RS41";
        case Family::RS92: return "RS92";
        case Family::DFM: return "DFM";
        case Family::M10M20: return "M10/M20";
        case Family::IMET: return "IMET";
        case Family::Unknown:
        default: return "--";
    }
}

const std::vector<Profile>& defaultProfiles() {
    // Inverted-polarity sync words are not listed: FrameSync searches for the
    // complement of each pattern itself. For DFM the listed pattern is the
    // DFM-09 one (OpenWXDeck SYNC_WORD_INVERSE, VARIANT_NORMAL); a match on
    // its complement 0x6566A5AA (DFM-06/17) is variant 1, so the decoder
    // inverts the frame as OpenWXTTGO does. Listing 0x6566A5AA here (<= 2.0.3)
    // handed every DFM frame over upside down: wrong serials, no position.
    //
    // Deviations are OpenWXDeck's except the RS41's: its 6300 Hz is what the
    // SX1262 is set to, while an RS41 swings +-2.4 kHz (measured on a real
    // recording). The filter is the signal's own width - deviation plus half
    // the bit rate - with a little room; the AFC in Channel keeps the sonde
    // in the middle of it.
    static const std::vector<Profile> profiles = {
        {Family::RS41, 0, 4800, 2400, 5000,
         {0x08, 0x6D, 0x53, 0x88, 0x44, 0x69, 0x48, 0x1F}, 312, false},
        {Family::RS92, 0, 4800, 2400, 5000,
         {0x66, 0x9A, 0xA9, 0xA9}, (240 - 6) * 20 / 8, false},
        {Family::DFM, 0, 2500, 2500, 4500,
         {0x9A, 0x99, 0x5A, 0x55}, 66, true},
        {Family::M10M20, 0, 9600, 4800, 9600,
         {0xCC, 0xCC, 0xA6, 0x4C}, 101 * 2, true},
        // iMet-4 (and iMet-1-RS): FM carrier with 1200 baud Bell-202 AFSK
        // (mark 1200 Hz = 1, space 2200 Hz = 0), asynchronous 8N1. rs1729's
        // imet4iq uses a 16 kHz wide IF; 9600 Hz each side shares the M10/M20
        // narrow path, so iMet costs no extra channel filter.
        {Family::IMET, 0, 1200, 4800, 9600, {}, 0, false, true},
    };

    return profiles;
}

}  // namespace owx
