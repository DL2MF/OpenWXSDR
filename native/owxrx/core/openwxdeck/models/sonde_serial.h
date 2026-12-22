#pragma once

#include <stddef.h>

// A sonde's serial as it may be stored and compared: A-Z, a-z, 0-9 and
// - = # + only. A decoder that passes on a stray byte at the end of a serial
// ("V1220864" and "V1220864\x7f") would otherwise make one sonde two - two
// entries in lastsondes.txt, two cards in the hunter's list.
inline bool sondeSerialChar(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '=' || c == '#' || c == '+';
}

// Copies only the accepted characters; `out` may be `in` itself.
inline void cleanSondeSerial(const char* in, char* out, size_t length) {
    if (out == nullptr || length == 0) {
        return;
    }

    size_t written = 0;

    if (in != nullptr) {
        for (const char* p = in; *p != '\0' && written + 1 < length; ++p) {
            if (sondeSerialChar(*p)) {
                out[written++] = *p;
            }
        }
    }

    out[written] = '\0';
}
