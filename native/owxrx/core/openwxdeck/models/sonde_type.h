#pragma once

#include <Arduino.h>
#include <string.h>

// Radiosonde families OpenWXDeck knows about.
//
// A value here means "this family has an identity in the code", not
// necessarily "a decoder exists". DecoderManager decides what can actually
// be decoded; RadioProfiles decides what the radio can currently be tuned for.
enum class SondeType : uint8_t {
    Unknown = 0,
    RS41,
    RS92,
    DFM,
    M10,
    M20,
    IMET4       // Intermet iMet-4 / iMet-1-RS (OpenWXSDR2 owxrx only)
};

inline const char* sondeTypeName(SondeType type) {
    switch (type) {
        case SondeType::RS41:
            return "RS41";
        case SondeType::RS92:
            return "RS92";
        case SondeType::DFM:
            return "DFM";
        case SondeType::M10:
            return "M10";
        case SondeType::M20:
            return "M20";
        case SondeType::IMET4:
            return "IMET";
        case SondeType::Unknown:
        default:
            return "--";
    }
}

// "RS41", "dfm", "M20" ... to a family. An empty or unrecognised name is
// Unknown, which every caller reads as "no particular family".
inline SondeType sondeTypeFromName(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return SondeType::Unknown;
    }

    struct Entry { const char* name; SondeType type; };

    static const Entry TABLE[] = {
        {"RS41", SondeType::RS41},
        {"RS92", SondeType::RS92},
        {"DFM",  SondeType::DFM},
        {"M10",  SondeType::M10},
        {"M20",  SondeType::M20},
        {"IMET", SondeType::IMET4},
        {"IMET4", SondeType::IMET4}
    };

    for (const Entry& entry : TABLE) {
        if (strcasecmp(entry.name, name) == 0) {
            return entry.type;
        }
    }

    return SondeType::Unknown;
}
