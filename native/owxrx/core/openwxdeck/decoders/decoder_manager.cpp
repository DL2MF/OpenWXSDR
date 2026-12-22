#include "decoder_manager.h"

#include "../models/sonde_serial.h"

SondeDecoder* DecoderManager::decoderFor(SondeType type) {
    switch (type) {
        case SondeType::RS41:
            return &rs41_;
        case SondeType::RS92:
            return &rs92_;
        case SondeType::DFM:
            return &dfm_;
        // One decoder for both: the frame says which model it came from.
        case SondeType::M10:
        case SondeType::M20:
            return &m10m20_;
        case SondeType::IMET4:
            return &imet4_;
        default:
            return nullptr;
    }
}

void DecoderManager::resetStatefulDecoders() {
    dfm_.reset();
    m10m20_.reset();
    imet4_.reset();
}

bool DecoderManager::supports(SondeType type) {
    return decoderFor(type) != nullptr;
}

DecodeResult DecoderManager::decode(
    SondeType type,
    const uint8_t* capturedPayload,
    size_t capturedLength,
    int8_t rssiDbm,
    uint8_t profileVariant
) {
    SondeDecoder* decoder = decoderFor(type);

    if (decoder == nullptr) {
        DecodeResult result;
        result.status = DecodeStatus::NoDecoder;
        result.telemetry.type = type;
        result.telemetry.rssiDbm = rssiDbm;
        return result;
    }

    decoder->setProfileVariant(profileVariant);

    DecodeResult result = decoder->decode(
        capturedPayload,
        capturedLength,
        rssiDbm
    );

    // A decoder serving several models (M10/M20) names the one it decoded.
    if (result.telemetry.type == SondeType::Unknown) {
        result.telemetry.type = decoder->type();
    }

    // Only the characters a serial is made of go further: everything that
    // stores or compares serials downstream sees one spelling per sonde.
    cleanSondeSerial(result.telemetry.serial, result.telemetry.serial,
                     sizeof(result.telemetry.serial));

    return result;
}
