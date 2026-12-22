#include "sonde_decoder.h"

const char* decodeStatusText(DecodeStatus status) {
    switch (status) {
        case DecodeStatus::Valid:
            return "valid";
        case DecodeStatus::ValidNoGpsFix:
            return "valid frame, no current GPS fix";
        case DecodeStatus::NoDecoder:
            return "no decoder for this sonde type";
        case DecodeStatus::SerialNotResolved:
            return "frame good, serial not established yet";
        case DecodeStatus::WrongLength:
            return "wrong frame length";
        case DecodeStatus::BadFrameType:
            return "not a standard frame for this sonde type";
        case DecodeStatus::FecFailed:
            return "forward error correction failed";
        case DecodeStatus::StatusMissing:
            return "STATUS block missing";
        case DecodeStatus::StatusCrcFailed:
            return "STATUS/serial decode failed";
        case DecodeStatus::PositionMissingOrInvalid:
            return "GPS position missing or invalid";
        default:
            return "unknown decoder result";
    }
}
