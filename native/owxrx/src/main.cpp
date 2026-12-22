// owxrx - the OpenWXSDR receiver as a process (Linux, Windows).
//
// Since 2.0.17.008 the receiver itself is libowxcore (owx_session.cpp, C API
// in include/owx_api.h); this is only its front-end, with the same
// behaviour as before: options on the command line, commands on stdin (one
// per line, stdin closed or 'quit' = stop), one JSON object per line on
// stdout. See owx_session.cpp for the lines, the commands and the options.
//
// Usage:
//   owxrx --serial 00000001 --freq 403500000 [--gain 40.2] [--ppm 0]
//   owxrx --serial 00000001 --freq 403000000 --sweep 400-406
//   owxrx --airspy [--serial 0x...] --freq 403000000 --rate 6000000 --airspy-gains 14,12,10
//   owxrx --stdin --freq 403500000 [--rate 2400000] < recording.cu8
//   owxrx --list

#ifdef _WIN32
// Windows (owxrx.exe): binary stdin for --stdin recordings, console control
// events instead of SIGTERM/SIGPIPE.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#endif

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

#include "../include/owx_api.h"

namespace {

std::atomic<owx_session*> active{nullptr};

void toStdout(void*, const char* line, size_t length) {
    // Lines arrive serialised per session (one session here).
    std::fwrite(line, 1, length, stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void onSignal(int) {
    if (owx_session* s = active.load()) { owx_session_stop(s); }
}

}  // namespace

int main(int argc, char** argv) {
    bool fromStdin = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            std::fputs(owx_usage(), stderr);
            return 0;
        }
        if (a == "--list") { return owx_list_devices(toStdout, nullptr); }
        if (a == "--stdin" || a == "--input") { fromStdin = true; }
    }

    int code = 0;
    owx_session* session = owx_session_create(argc, argv, toStdout, nullptr, &code);
    if (!session) {
        std::fputs(owx_usage(), stderr);
        return code;
    }
    active = session;

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
#ifdef _WIN32
    // Ctrl+C / Ctrl+Break / console close / logoff / shutdown: stop cleanly
    // (closes the dongle). OpenWXSDR normally sends 'quit' on stdin.
    SetConsoleCtrlHandler([](DWORD) -> BOOL { onSignal(0); return TRUE; }, TRUE);
    if (fromStdin) { _setmode(_fileno(stdin), _O_BINARY); }   // .cu8 / SigMF: no CRLF translation
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif

    if (!fromStdin) {
        // Commands on stdin; stdin closed (parent gone) = quit. The thread may
        // still sit in getline when main returns: the process ends anyway.
        std::thread([session] {
            std::string line;
            while (std::getline(std::cin, line)) {
                owx_session_command(session, line.c_str());
                if (line.rfind("quit", 0) == 0) { return; }
            }
            owx_session_command(session, "quit");
        }).detach();
    }

    code = owx_session_run(session);
    std::fflush(stdout);
    // The stdin thread may still use the session: leave it to the process exit.
    return code;
}
