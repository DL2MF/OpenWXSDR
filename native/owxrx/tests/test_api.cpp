// libowxcore C API test (owx_api.h): options, errors, two sessions in one
// process on the same recording, commands before the run, stop.
//
//   owx_api_test [recording.cu8 centreHz]
//
// Without a recording only the option checks run. A recording comes from
//   owx_receiver_test --write-cu8 scan.cu8        (centre 403250000)

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../include/owx_api.h"

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) { ++failures; }
}

struct Collect {
    std::mutex lock;
    std::vector<std::string> lines;
    std::atomic<int> concurrent{0};
    std::atomic<bool> overlapped{false};
};

void collect(void* user, const char* line, size_t length) {
    auto* c = static_cast<Collect*>(user);
    if (c->concurrent.fetch_add(1) != 0) { c->overlapped = true; }
    {
        std::lock_guard<std::mutex> g(c->lock);
        c->lines.emplace_back(line, length);
    }
    c->concurrent.fetch_sub(1);
}

std::string field(const std::string& line, const std::string& key) {
    const std::string k = "\"" + key + "\":\"";
    const size_t a = line.find(k);
    if (a == std::string::npos) { return ""; }
    const size_t b = line.find('"', a + k.size());
    return line.substr(a + k.size(), b - a - k.size());
}

std::map<std::string, int> frames(const Collect& c) {
    std::map<std::string, int> out;
    for (const std::string& l : c.lines) {
        if (l.find("\"type\":\"frame\"") != std::string::npos) { ++out[field(l, "serial")]; }
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("owx_api_test, libowxcore %s, API %d\n", owx_version(), owx_api_version());
    check(owx_api_version() == OWX_API_VERSION, "API version");
    check(std::strstr(owx_usage(), "--fd") != nullptr && std::strstr(owx_usage(), "--iq-dir") != nullptr,
          "usage lists --fd and --iq-dir");

    {
        Collect c;
        int code = -1;
        const char* bad[] = {"owxrx", "--freq", "403000000", "--bogus"};
        owx_session* s = owx_session_create(4, bad, collect, &c, &code);
        check(s == nullptr && code == 2, "unknown option: no session, code 2");
        check(c.lines.size() == 1 && c.lines[0].find("\"type\":\"error\"") != std::string::npos &&
                  c.lines[0].find("--bogus") != std::string::npos,
              "unknown option: one error line naming it");
    }
    {
        Collect c;
        int code = -1;
        const char* nofreq[] = {"owxrx", "--gain", "30"};
        check(owx_session_create(3, nofreq, collect, &c, &code) == nullptr && code == 2, "--freq required");
        const char* rate[] = {"owxrx", "--freq", "403000000", "--rate", "100"};
        check(owx_session_create(5, rate, collect, &c, &code) == nullptr && code == 2, "unsupported rate refused");
    }
    check(owx_session_command(nullptr, "pin 403000000") == -1, "command on NULL session");

    if (argc < 3) {
        std::printf("  skip  sessions on a recording (no file given)\n");
        std::printf(failures ? "FAILED (%d)\n" : "PASSED\n", failures);
        return failures ? 1 : 0;
    }
    const std::string file = argv[1];
    const std::string centre = argv[2];

    // Two sessions at once on the same recording: same frames, lines never
    // overlapping within a session.
    Collect a, b;
    const char* args[] = {"owxrx", "--input", file.c_str(), "--freq", centre.c_str(), "--threads", "1",
                          "--name", "A"};
    int code = -1;
    owx_session* sa = owx_session_create(9, args, collect, &a, &code);
    args[8] = "B";
    owx_session* sb = owx_session_create(9, args, collect, &b, &code);
    check(sa && sb, "two sessions created");
    // A command before the run waits for the receiver (like a pipe).
    check(owx_session_command(sa, "scan on") == 0, "command before run accepted");
    int ra = -1, rb = -1;
    std::thread ta([&] { ra = owx_session_run(sa); });
    std::thread tb([&] { rb = owx_session_run(sb); });
    ta.join();
    tb.join();
    check(ra == 0 && rb == 0, "both runs end with 0 at end of input");
    const auto fa = frames(a), fb = frames(b);
    check(!fa.empty(), "frames decoded (" + std::to_string(fa.size()) + " sonde(s))");
    check(fa == fb, "both sessions decode the same frames");
    check(!a.overlapped && !b.overlapped, "line callbacks serialised per session");
    bool names = true;
    for (const std::string& l : a.lines) {
        if (l.find("\"type\":\"frame\"") != std::string::npos && l.find("\"device\":\"A\"") == std::string::npos) { names = false; }
    }
    check(names, "--name per session");
    check(owx_session_run(sa) == 2, "a session runs once");
    owx_session_destroy(sa);
    owx_session_destroy(sb);

    // Stop: a session ends soon after owx_session_stop.
    Collect c;
    const char* slow[] = {"owxrx", "--input", "/dev/zero", "--freq", centre.c_str(), "--threads", "1"};
    owx_session* sc = owx_session_create(7, slow, collect, &c, &code);
    int rc = -1;
    const auto t0 = std::chrono::steady_clock::now();
    std::thread tc([&] { rc = owx_session_run(sc); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    owx_session_command(sc, "quit");
    tc.join();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    check(rc == 0 && s < 3.0, "quit ends the run (" + std::to_string(s).substr(0, 4) + " s)");
    owx_session_destroy(sc);

    std::printf(failures ? "FAILED (%d)\n" : "PASSED\n", failures);
    return failures ? 1 : 0;
}
