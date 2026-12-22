/*
 * owx_api.h - the owxrx receiver as a library (libowxcore).
 *
 * One API for every platform: the owxrx / owxrx.exe executable is a thin
 * main() around it (stdin commands, stdout lines), Android and the Python
 * in-process transport (src/sdr/owx_inprocess.py) load libowxcore and call
 * it directly. Input and output are exactly owxrx's:
 *
 *   - a session is created from owxrx's command line options
 *     (argv[0] is ignored, e.g. {"owxrx", "--freq", "403000000", ...});
 *   - every output line ({"type":"frame"|"status"|"info"|"error"|"warning"
 *     |"iq"|"raw"|"device"|"devices", ...}) goes to the line callback,
 *     one complete JSON object per call, without the newline. Calls are
 *     serialised per session; they come from the session's own threads;
 *   - commands are owxrx's stdin lines (pin, yield, lock, gain, scan,
 *     record, record_stop, quit), given to owx_session_command().
 *
 * Several sessions may run in one process (one per SDR). Android opens the
 * USB device itself and passes its file descriptor with --fd N (libowxcore
 * built with OWX_USB_ADOPT / libairspy with airspy_open_fd).
 */
#ifndef OWX_API_H
#define OWX_API_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(OWX_API_BUILD_DLL)
#define OWX_API __declspec(dllexport)
#elif defined(__GNUC__)
#define OWX_API __attribute__((visibility("default")))
#else
#define OWX_API
#endif

#define OWX_API_VERSION 1

typedef struct owx_session owx_session;

/* One output line (JSON, no newline, NUL-terminated, valid during the call). */
typedef void (*owx_line_fn)(void* user, const char* line, size_t length);

/* "2.0.18.009" plus a platform suffix ("-win", "-android"). */
OWX_API const char* owx_version(void);

/* The API version this library implements (OWX_API_VERSION). */
OWX_API int owx_api_version(void);

/* owxrx --help text (what the Python side checks for option support). */
OWX_API const char* owx_usage(void);

/* owxrx --list: one {"type":"device",...} line per SDR, then
 * {"type":"devices",...}. On Android nothing can be enumerated without a
 * file descriptor: the app lists the USB devices itself. Returns 0. */
OWX_API int owx_list_devices(owx_line_fn fn, void* user);

/* A session from owxrx's options. NULL on a bad option or value; then
 * *exit_code (if given) is 2 and an {"type":"error"} line went to fn.
 * Nothing is opened yet. */
OWX_API owx_session* owx_session_create(int argc, const char* const* argv, owx_line_fn fn, void* user,
                                        int* exit_code);

/* Opens the SDR (or the input file) and receives until stopped, the SDR
 * fails or the input ends. Blocks; call it from a thread of your own.
 * Returns owxrx's exit code (0 = stopped / end of input, 3 = SDR could not
 * be opened or stopped streaming, 4 = not built with that SDR). A session
 * runs once. */
OWX_API int owx_session_run(owx_session* session);

/* One command line as owxrx reads it on stdin. Commands sent before the
 * receiver is up are kept and applied when it starts (like a pipe would).
 * "quit" stops the session. Returns 0, or -1 for a NULL session. */
OWX_API int owx_session_command(owx_session* session, const char* line);

/* Asks owx_session_run() to return (within about 0.2 s). Only sets a flag:
 * safe from a signal handler and from any thread. */
OWX_API void owx_session_stop(owx_session* session);

/* Frees the session. Stop it and let owx_session_run() return first. */
OWX_API void owx_session_destroy(owx_session* session);

#ifdef __cplusplus
}
#endif

#endif /* OWX_API_H */
