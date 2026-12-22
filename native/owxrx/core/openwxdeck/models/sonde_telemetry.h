#pragma once

#include <Arduino.h>

#include "sonde_type.h"

struct SondeTelemetry {
    SondeType type = SondeType::Unknown;

    bool valid = false;
    bool headerValid = false;
    bool fecValid = false;
    bool statusValid = false;
    bool gpsInfoValid = false;
    bool positionValid = false;

    bool gps1BlockSeen = false;
    bool gps3BlockSeen = false;
    bool gps1CrcValid = false;
    bool gps3CrcValid = false;

    // Longest is an M10/M20 serial, "012-2-01234".
    char serial[12] = {};

    // Model as the sonde itself reported it, when the family has models the
    // decoder can tell apart: "DFM-09", "RS41-SGP". Empty means the family
    // name from sondeTypeName() is all that is known.
    char typeLabel[10] = {};

    // RS41-SGM (military): position and PTU travel in an encrypted block
    // (0x80); only the status block (serial, frame, battery, calibration
    // rows) can be read. Set while this sonde was seen with that block.
    bool encrypted = false;

    // 32 bits: M10/M20 number their frames in GPS seconds.
    uint32_t frameNumber = 0;

    // Frames received from this sonde, counted by the receiver: shown in
    // place of frameNumber for DFM and M10/M20, whose own numbers are long
    // (GPS seconds, or large counters). RS41 shows its own frame number.
    uint32_t receivedFrames = 0;
    float batteryVoltage = NAN;
    float temperatureC = NAN;
    float humidityPercent = NAN;
    float pressureHpa = NAN;

    // Burst/kill timer countdown in seconds (RS41 calibration row 0x32),
    // aged to this frame; -1 when unknown or the timer is not active.
    int32_t burstTimerS = -1;

    // Seconds since the Unix epoch of the time the sonde broadcasts, AS-IS
    // (2.0.18.007): RS41/RS92/M10/M20 send GPS time, which is NOT converted
    // to UTC (no 18 leap seconds taken off) - SondeHub wants the sonde's own
    // time. utcMillis carries the milliseconds the sonde sends (0..999).
    // timeRef says what the clock is: TIME_REF_GPS, TIME_REF_UTC or
    // TIME_REF_SONDE (sonde clock, reference not stated).
    uint32_t utcSeconds = 0;
    uint16_t utcMillis = 0;
    uint8_t timeRef = 0;
    static constexpr uint8_t TIME_REF_SONDE = 0;
    static constexpr uint8_t TIME_REF_GPS = 1;
    static constexpr uint8_t TIME_REF_UTC = 2;

    // iMet: the sonde sends no serial. Its power-on time (GPS time less the
    // frame counter, Unix seconds) is what radiosonde_auto_rx hashes with the
    // frequency into the "IMET-xxxxxxxx" id every receiver agrees on.
    uint32_t powerOnUtc = 0;

    uint16_t gpsWeek = 0;
    uint32_t gpsTowMs = 0;

    double latitude = NAN;
    double longitude = NAN;
    double altitudeMetres = NAN;

    double horizontalSpeedMps = NAN;
    double verticalSpeedMps = NAN;
    double headingDegrees = NAN;

    uint8_t satellites = 0;
    float speedAccuracyMps = NAN;
    float positionDop = NAN;

    int8_t rssiDbm = -127;
    uint8_t correctedErrors = 0;

    bool statusCrcValid = false;
    bool gpsInfoCrcValid = false;
    bool gpsPositionCrcValid = false;

    int32_t rawEcefXcm = 0;
    int32_t rawEcefYcm = 0;
    int32_t rawEcefZcm = 0;

    int16_t rawEcefVxCms = 0;
    int16_t rawEcefVyCms = 0;
    int16_t rawEcefVzCms = 0;

    uint8_t gps3Raw[25] = {};
    uint8_t gps3RawLength = 0;
};

// What to call this sonde: the model when the decoder resolved one, the
// family name otherwise. Every layer that shows a type should go through
// here, so "DFM-09" reaches the panel instead of a bare "DFM".
inline const char* sondeTelemetryTypeName(const SondeTelemetry& telemetry) {
    return telemetry.typeLabel[0] != '\0'
        ? telemetry.typeLabel
        : sondeTypeName(telemetry.type);
}
