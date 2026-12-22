#pragma once

// The part of the Arduino core OpenWXDeck's decoders use, for building them
// unchanged on Android and on a PC. The decoders under openwxdeck/ are copies
// of the firmware's; they reach the platform only through millis(),
// Serial.printf(), String and (RS92) LittleFS, and this header plus
// LittleFS.h are what stands in for those.

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <string>

#ifndef PI
#define PI 3.1415926535897932384626433832795
#endif

// Milliseconds since the process started, like the firmware's since boot.
uint32_t millis();

// Serial.printf goes to logcat on a phone and to stderr on a PC.
struct OwxSerial {
    int printf(const char* format, ...) __attribute__((format(printf, 2, 3)));
};

extern OwxSerial Serial;

// Arduino's String, as far as the decoders use it.
class String {
public:
    String() = default;
    String(const char* text) : text_(text != nullptr ? text : "") {}
    String(std::string text) : text_(std::move(text)) {}

    const char* c_str() const { return text_.c_str(); }
    size_t length() const { return text_.size(); }

private:
    std::string text_;
};
