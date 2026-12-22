"""
OpenWXSDR - owxrx in-process transport (libowxcore through ctypes).

Since 2.0.17.008 the owxrx receiver is also a shared library (libowxcore,
native/owxrx/include/owx_api.h). OwxInProcess runs one receiver session in
this process and looks to owx_engine.OwxDongle like the subprocess.Popen of
owxrx it replaces: same options, `stdin.write()` commands, `stdout` lines,
`poll()`, `wait()`, `kill()`. So the engine (claim/yield, pins, sweep lock,
SNR calibration, IQ, uploads) is the same code for both transports.

Used on Android (no child processes, USB only as a file descriptor of the
app) and on Linux with decoding.owxrx_mode: library (for testing).
"""

import ctypes
import logging
import os
import queue
import subprocess
import threading
from typing import Dict, List, Optional

logger = logging.getLogger('owx_inprocess')

LINE_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t)

_libraries: Dict[str, ctypes.CDLL] = {}
_libraries_lock = threading.Lock()


def load_library(path: str) -> ctypes.CDLL:
    """libowxcore at `path` (a file, or a bare name the loader finds), once."""
    with _libraries_lock:
        lib = _libraries.get(path)
        if lib is not None:
            return lib
        lib = ctypes.CDLL(path)
        lib.owx_version.restype = ctypes.c_char_p
        lib.owx_version.argtypes = []
        lib.owx_api_version.restype = ctypes.c_int
        lib.owx_api_version.argtypes = []
        lib.owx_usage.restype = ctypes.c_char_p
        lib.owx_usage.argtypes = []
        lib.owx_list_devices.restype = ctypes.c_int
        lib.owx_list_devices.argtypes = [LINE_FN, ctypes.c_void_p]
        lib.owx_session_create.restype = ctypes.c_void_p
        lib.owx_session_create.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p), LINE_FN,
                                           ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)]
        lib.owx_session_run.restype = ctypes.c_int
        lib.owx_session_run.argtypes = [ctypes.c_void_p]
        lib.owx_session_command.restype = ctypes.c_int
        lib.owx_session_command.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        lib.owx_session_stop.restype = None
        lib.owx_session_stop.argtypes = [ctypes.c_void_p]
        lib.owx_session_destroy.restype = None
        lib.owx_session_destroy.argtypes = [ctypes.c_void_p]
        if lib.owx_api_version() != 1:
            raise OSError(f'{path}: owx API {lib.owx_api_version()}, expected 1')
        _libraries[path] = lib
        return lib


def library_version(path: str) -> str:
    return load_library(path).owx_version().decode('utf-8', 'replace')


def library_usage(path: str) -> str:
    """owxrx --help of the library (the engine checks it for options)."""
    return load_library(path).owx_usage().decode('utf-8', 'replace')


def list_devices(path: str) -> List[str]:
    """owxrx --list as JSON lines (on Android: nothing, the app lists USB)."""
    lines: List[str] = []

    def on_line(_user, line, length):
        lines.append(ctypes.string_at(line, length).decode('utf-8', 'replace'))

    callback = LINE_FN(on_line)
    load_library(path).owx_list_devices(callback, None)
    return lines


class _Stdin:
    """Text 'pipe' to the session: complete lines become commands."""

    def __init__(self, owner: 'OwxInProcess'):
        self._owner = owner
        self._buffer = ''

    def write(self, text: str) -> int:
        self._buffer += text
        while '\n' in self._buffer:
            line, self._buffer = self._buffer.split('\n', 1)
            self._owner._command(line)
        return len(text)

    def flush(self):
        pass

    def close(self):
        if self._buffer:
            self._owner._command(self._buffer)
            self._buffer = ''


class _Lines:
    """Iterable of output lines (with '\\n', like a text pipe) until the run ends."""

    def __init__(self):
        self._queue: 'queue.Queue[Optional[str]]' = queue.Queue()

    def put(self, line: Optional[str]):
        self._queue.put(line)

    def __iter__(self):
        while True:
            line = self._queue.get()
            if line is None:
                return
            yield line

    def close(self):
        pass


class OwxInProcess:
    """One owxrx session in this process, with the Popen interface the engine uses."""

    def __init__(self, args: List[str], library: str):
        self.args = list(args)
        self.returncode: Optional[int] = None
        self.pid = os.getpid()
        self._lib = load_library(library)
        self.stdin = _Stdin(self)
        self.stdout = _Lines()
        self.stderr = _Lines()
        self._lock = threading.Lock()      # session handle vs. destroy
        self._done = threading.Event()

        # Keep the callback alive as long as the session (ctypes would free it).
        self._callback = LINE_FN(self._on_line)
        argv = (ctypes.c_char_p * len(self.args))(*[a.encode('utf-8') for a in self.args])
        code = ctypes.c_int(0)
        self._errors: List[str] = []
        session = self._lib.owx_session_create(len(self.args), argv, self._callback, None, ctypes.byref(code))
        if not session:
            # Like owxrx exiting with 2 at once: the error line is in stdout.
            self._session = None
            self.returncode = code.value or 2
            for line in self._errors:
                self.stdout.put(line)
            self.stdout.put(None)
            self.stderr.put(None)
            self._done.set()
            return
        self._session = ctypes.c_void_p(session)
        self._thread = threading.Thread(target=self._run, daemon=True,
                                        name=f'owxcore-{self._name()}')
        self._thread.start()

    def _name(self) -> str:
        try:
            return self.args[self.args.index('--name') + 1]
        except (ValueError, IndexError):
            return 'session'

    # -- library callbacks / thread ---------------------------------------

    def _on_line(self, _user, line, length):
        # Called from the session's own threads (ctypes takes the GIL).
        text = ctypes.string_at(line, length).decode('utf-8', 'replace') + '\n'
        if self._done.is_set():
            return
        if getattr(self, '_session', None) is None:
            self._errors.append(text)       # during create: error lines
        else:
            self.stdout.put(text)

    def _run(self):
        code = 1
        try:
            code = self._lib.owx_session_run(self._session)   # GIL released by ctypes
        except Exception as e:      # pragma: no cover - a ctypes failure
            logger.error(f'owxcore session failed: {e}')
        finally:
            with self._lock:
                session, self._session = self._session, None
                self.returncode = code
                self._done.set()
                if session is not None:
                    self._lib.owx_session_destroy(session)
            self.stdout.put(None)
            self.stderr.put(None)

    def _command(self, line: str):
        with self._lock:
            if self._session is not None and not self._done.is_set():
                self._lib.owx_session_command(self._session, line.encode('utf-8'))

    # -- Popen interface ----------------------------------------------------

    def poll(self) -> Optional[int]:
        return self.returncode if self._done.is_set() else None

    def wait(self, timeout: Optional[float] = None) -> int:
        if not self._done.wait(timeout):
            raise subprocess.TimeoutExpired(self.args, timeout)
        return self.returncode

    def kill(self):
        with self._lock:
            if self._session is not None and not self._done.is_set():
                self._lib.owx_session_stop(self._session)

    terminate = kill
