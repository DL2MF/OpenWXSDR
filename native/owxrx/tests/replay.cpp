// Replays a .cu8 recording from the app through the full receiver and lists
// every frame the sync stage caught with what the decoder made of it:
//
//   owx_replay owx_20261008-074930_404250000Hz_2400000sps.cu8 [--pin 404500000] [--quiet]
//
// The centre frequency and sample rate come from the file name, as the app
// writes it. Without --pin the band scan finds the sondes by itself.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <regex>
#include <string>
#include <vector>

#include "../core/receiver/receiver.h"

using namespace owx;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s file.cu8 [--pin Hz]... [--quiet]\n", argv[0]);
        return 2;
    }
    const std::string path = argv[1];
    Receiver::Settings settings;
    bool quiet = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--pin") == 0 && i + 1 < argc) {
            settings.pinned.push_back(static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10)));
        } else if (std::strcmp(argv[i], "--quiet") == 0) {
            quiet = true;
        }
    }
    std::smatch m;
    static const std::regex name(R"(_(\d+)Hz_(\d+)sps)");
    if (!std::regex_search(path, m, name)) {
        std::fprintf(stderr, "no _<centre>Hz_<rate>sps in the file name\n");
        return 2;
    }
    settings.centerHz = static_cast<uint32_t>(std::stoul(m[1]));
    settings.sampleRate = std::stod(m[2]);

    FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) { std::perror(path.c_str()); return 1; }

    std::map<std::string, int> statusCount;
    int frames = 0, valid = 0;
    Receiver* rx = nullptr;
    Receiver receiver(
        settings,
        [&](const CapturedFrame& frame, const DecodeResult& r) {
            ++frames;
            valid += decodeStatusIsValid(r.status);
            ++statusCount[std::string(familyName(frame.family)) + " " + decodeStatusText(r.status)];
            if (!quiet) {
                const SondeTelemetry& t = r.telemetry;
                std::printf("%7.2f s  %.3f MHz  %-6s v%u  q %.2f  %5.1f dBFS  %-26s %s fr %u  err %u",
                            rx ? rx->seconds() : 0.0, frame.frequencyHz / 1e6, familyName(frame.family), frame.variant,
                            frame.syncQuality, frame.rssiDb, decodeStatusText(r.status), t.serial, t.frameNumber,
                            t.correctedErrors);
                if (decodeStatusIsValid(r.status)) std::printf("  %.5f %.5f %.0f m", t.latitude, t.longitude, t.altitudeMetres);
                std::printf("\n");
            }
        },
        [](const std::vector<float>&, const std::vector<ChannelStatus>&) {});
    rx = &receiver;

    std::vector<uint8_t> buffer(262144);
    size_t n;
    while ((n = std::fread(buffer.data(), 1, buffer.size(), f)) > 0) receiver.pushU8(buffer.data(), n);
    std::fclose(f);

    std::printf("\n%.1f s of I/Q, %d frames caught, %d decoded\n", receiver.seconds(), frames, valid);
    for (const auto& [k, v] : statusCount) std::printf("  %4d  %s\n", v, k.c_str());
    for (const ChannelStatus& c : receiver.channels()) {
        std::printf("  channel %.3f MHz %s %.1f dBFS, %u/%u, %s\n", c.frequencyHz / 1e6, c.pinned ? "pinned" : "scan",
                    c.powerDb, c.decoded, c.frames, c.serial.c_str());
    }
    return 0;
}
