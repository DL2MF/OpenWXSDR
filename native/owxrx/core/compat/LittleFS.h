#pragma once

// LittleFS on top of stdio. The RS92 decoder reads its RINEX ephemeris file
// through this; on a phone the path is an absolute one in the app's storage.

#include <stdio.h>

#include <memory>

#include "Arduino.h"

class File {
public:
    File() = default;
    explicit File(FILE* file) : file_(file, [](FILE* f) { fclose(f); }) {}

    explicit operator bool() const { return file_ != nullptr; }

    // One byte, or -1 at the end.
    int read();
    size_t read(uint8_t* buffer, size_t length);

    // Non-zero while there is something left to read.
    int available();

    String readStringUntil(char terminator);

    void close() { file_.reset(); }

private:
    std::shared_ptr<FILE> file_;
};

class LittleFSFS {
public:
    File open(const char* path, const char* mode = "r");
    bool exists(const char* path);
};

extern LittleFSFS LittleFS;
