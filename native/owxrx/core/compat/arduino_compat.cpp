#include "Arduino.h"
#include "LittleFS.h"

#include <stdarg.h>

#include <chrono>

#ifdef __ANDROID__
#include <android/log.h>
#endif

OwxSerial Serial;
LittleFSFS LittleFS;

uint32_t millis() {
    static const auto start = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}

int OwxSerial::printf(const char* format, ...) {
    va_list args;
    va_start(args, format);
#ifdef __ANDROID__
    const int written = __android_log_vprint(ANDROID_LOG_INFO, "owxdeck", format, args);
#else
    const int written = vfprintf(stderr, format, args);
#endif
    va_end(args);
    return written;
}

int File::read() {
    return file_ ? fgetc(file_.get()) : -1;
}

size_t File::read(uint8_t* buffer, size_t length) {
    return file_ ? fread(buffer, 1, length, file_.get()) : 0;
}

int File::available() {
    if (!file_) { return 0; }
    const int c = fgetc(file_.get());
    if (c == EOF) { return 0; }
    ungetc(c, file_.get());
    return 1;
}

String File::readStringUntil(char terminator) {
    std::string line;
    for (int c = read(); c != -1 && c != terminator; c = read()) {
        line.push_back(static_cast<char>(c));
    }
    return String(std::move(line));
}

File LittleFSFS::open(const char* path, const char* mode) {
    FILE* file = fopen(path, mode);
    return file != nullptr ? File(file) : File();
}

bool LittleFSFS::exists(const char* path) {
    FILE* file = fopen(path, "r");
    if (file == nullptr) { return false; }
    fclose(file);
    return true;
}
