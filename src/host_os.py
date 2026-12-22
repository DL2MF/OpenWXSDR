"""
OpenWXSDR - host operating system layer (Linux / Raspberry Pi, Windows, Android).

Everything that differs between the Pi/Linux gateway and the Windows 64-bit
build lives here, so the rest of the code base stays common:

  * where the data lives (APP_ROOT: config.yaml, data/, logs)
  * the SDR device list (owxrx --list, Linux fallback rtl_test -t)
  * service control (systemd on Linux; on Windows the gateway process exits
    with RESTART_EXIT_CODE / STOP_EXIT_CODE and the launcher acts on it)
  * uptime, RAM, hardware description, process priority, subprocess flags

On Linux every function behaves exactly as the code did before 2.0.17-win.

Android (2.0.17-android): the receiver runs in-process (libowxcore, see
owxrx_mode()), the app hands over each USB device as a file descriptor
(register_usb_fd), data lives under OPENWXSDR_HOME (the app's files dir).
"""

import json
import logging
import os
import platform as _platform
import shutil
import subprocess
import sys
import threading
import time
from typing import Callable, Dict, List, Optional, Set

IS_WINDOWS = os.name == 'nt'
# Chaquopy / Python 3.13+ on Android: sys.platform 'android' (3.13+) or the
# Android runtime's environment.
IS_ANDROID = sys.platform == 'android' or ('ANDROID_ROOT' in os.environ and 'ANDROID_DATA' in os.environ)
PLATFORM_NAME = 'windows' if IS_WINDOWS else ('android' if IS_ANDROID else 'linux')

# Exit codes the Windows launcher (openwxsdr_win.py) understands.
RESTART_EXIT_CODE = 75
STOP_EXIT_CODE = 76

logger = logging.getLogger('host_os')

_requested_exit_code = 0

# Android: the app restarts / stops the gateway inside its own process
# (openwxsdr_android.py registers the handler); there is no systemd.
_service_handler: Optional[Callable[[str], None]] = None


# ---------------------------------------------------------------------------
# Paths
# ---------------------------------------------------------------------------

def source_root() -> str:
    """Folder with templates/, static/, assets/, native/ (program files)."""
    if getattr(sys, 'frozen', False):
        # PyInstaller one-folder build: data files sit next to the bundle.
        return getattr(sys, '_MEIPASS', os.path.dirname(sys.executable))
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def windows_data_home() -> str:
    """%ProgramData%\\OpenWXSDR (config.yaml, data\\, logs\\)."""
    base = os.environ.get('PROGRAMDATA') or os.path.expanduser('~')
    return os.path.join(base, 'OpenWXSDR')


def app_root() -> str:
    """Base of the relative data paths (data/..., config.yaml).

    OPENWXSDR_HOME wins (set by the Windows launcher); otherwise the source
    tree as on the Pi."""
    home = os.environ.get('OPENWXSDR_HOME')
    if home:
        return os.path.abspath(home)
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def exe_name(name: str) -> str:
    return name + '.exe' if IS_WINDOWS else name


# ---------------------------------------------------------------------------
# System information
# ---------------------------------------------------------------------------

def uptime_seconds() -> float:
    try:
        import psutil
        return time.time() - psutil.boot_time()
    except Exception:
        pass
    if not IS_WINDOWS:
        try:
            with open('/proc/uptime', 'r') as f:
                return float(f.readline().split()[0])
        except Exception:
            pass
    else:
        try:
            import ctypes
            return ctypes.windll.kernel32.GetTickCount64() / 1000.0
        except Exception:
            pass
    return 0.0


def memory_total_bytes() -> Optional[int]:
    try:
        import psutil
        return int(psutil.virtual_memory().total)
    except Exception:
        pass
    if not IS_WINDOWS:
        try:
            with open('/proc/meminfo') as fh:
                for line in fh:
                    if line.startswith('MemTotal:'):
                        return int(line.split()[1]) * 1024
        except Exception:
            pass
    return None


def memory_available_bytes() -> Optional[int]:
    try:
        import psutil
        return int(psutil.virtual_memory().available)
    except Exception:
        pass
    if not IS_WINDOWS:
        try:
            with open('/proc/meminfo') as fh:
                for line in fh:
                    if line.startswith('MemAvailable:'):
                        return int(line.split()[1]) * 1024
        except Exception:
            pass
    return None


def disk_root() -> str:
    """Filesystem to report in System Health: the data drive on Windows, the
    app's data partition on Android."""
    if IS_WINDOWS:
        return os.path.splitdrive(app_root())[0] + '\\' or 'C:\\'
    if IS_ANDROID:
        return os.environ.get('OPENWXSDR_HOME') or os.getcwd()
    return '/'


def pi_model() -> Optional[str]:
    """Raspberry Pi / device-tree model, None elsewhere (Windows, x86)."""
    if IS_WINDOWS:
        return None
    for path in ('/sys/firmware/devicetree/base/model', '/proc/device-tree/model'):
        try:
            if os.path.exists(path):
                with open(path, 'r', encoding='utf-8', errors='ignore') as handle:
                    model = handle.read().strip('\x00\n\r ')
                    if model:
                        return model
        except Exception:
            pass
    try:
        with open('/proc/cpuinfo', 'r') as f:
            for line in f:
                if line.startswith('Model'):
                    return line.split(':', 1)[1].strip()
    except Exception:
        pass
    return None


def windows_version() -> str:
    """'Windows 11 (10.0.26100)' - platform.release() says 10 on Windows 11."""
    try:
        ver = sys.getwindowsversion()
        name = '11' if ver.build >= 22000 else _platform.release()
        return f"Windows {name} ({ver.major}.{ver.minor}.{ver.build})"
    except Exception:
        return f"{_platform.system()} {_platform.release()}"


def cpu_name() -> str:
    if IS_WINDOWS:
        try:
            import winreg
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                                r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
                return str(winreg.QueryValueEx(key, 'ProcessorNameString')[0]).strip()
        except Exception:
            pass
    return _platform.processor().strip()


def hardware_description() -> str:
    """Generic hardware line, never hostname or address."""
    model = pi_model()
    if model:
        return model
    machine = _platform.machine().strip()
    if IS_WINDOWS:
        cpu = cpu_name()
        details = ' '.join(p for p in [cpu, machine] if p) or 'PC'
        return f"{details} ({windows_version()})"
    processor = _platform.processor().strip()
    system_name = _platform.system().strip()
    release = _platform.release().strip()
    details = ' '.join(part for part in [processor, machine] if part)
    if not details:
        details = machine or system_name or 'Unknown hardware'
    if system_name or release:
        details = f"{details} ({system_name} {release})".strip()
    return details


# ---------------------------------------------------------------------------
# Android (Chaquopy): device, app and process figures
# ---------------------------------------------------------------------------

_gateway_started: Optional[float] = None
_cpu_sample: Optional[tuple] = None        # (wall time, process cpu seconds)


def mark_gateway_started() -> None:
    """Android: the gateway (re)started now (Service Status 'Active since')."""
    global _gateway_started
    _gateway_started = time.time()


def android_device() -> Dict[str, str]:
    """Manufacturer, model, Android release / SDK and primary ABI, through
    Chaquopy's Java bridge. Empty outside the app."""
    try:
        from java import jclass
        build = jclass('android.os.Build')
        version = jclass('android.os.Build$VERSION')
        abis = list(build.SUPPORTED_ABIS or [])
        return {
            'manufacturer': str(build.MANUFACTURER or ''),
            'model': str(build.MODEL or ''),
            'release': str(version.RELEASE or ''),
            'sdk': str(version.SDK_INT),
            'abi': str(abis[0]) if abis else _platform.machine(),
        }
    except Exception:
        return {}


def android_app() -> Dict[str, str]:
    """Package, versionName and APK path of the app (Chaquopy)."""
    try:
        from com.chaquo.python import Python
        ctx = Python.getPlatform().getApplication()
        name = str(ctx.getPackageName())
        info = ctx.getPackageManager().getPackageInfo(name, 0)
        return {'package': name, 'version': str(info.versionName),
                'apk': str(ctx.getApplicationInfo().sourceDir)}
    except Exception:
        return {}


def android_device_name() -> str:
    """The device name set in Android's settings ('Galaxy Tab S6 Lite'), else
    the model; the hostname is 'localhost' on Android."""
    try:
        from java import jclass
        from com.chaquo.python import Python
        ctx = Python.getPlatform().getApplication()
        name = jclass('android.provider.Settings$Global').getString(ctx.getContentResolver(), 'device_name')
        if name:
            return str(name)
    except Exception:
        pass
    return android_device().get('model', '') or 'android'


def android_hardware() -> str:
    """'samsung SM-T636B (Android 15, SDK 35, arm64-v8a)'."""
    d = android_device()
    if not d:
        return f"{_platform.machine()} (Android)"
    maker = d['manufacturer']
    model = d['model']
    name = model if model.lower().startswith(maker.lower()) else f"{maker} {model}".strip()
    return f"{name} (Android {d['release']}, SDK {d['sdk']}, {d['abi']})"


def memory_percent() -> Optional[float]:
    """Used RAM in percent (/proc/meminfo; readable by apps on Android)."""
    total, avail = memory_total_bytes(), memory_available_bytes()
    if not total or avail is None:
        return None
    return round(100.0 * (total - avail) / total, 1)


def process_cpu_percent() -> float:
    """CPU use of this process since the previous call, in percent of all
    cores (Android has no /proc/stat for apps, so no system-wide figure)."""
    global _cpu_sample
    t = os.times()
    now, used = time.time(), t.user + t.system
    last, _cpu_sample = _cpu_sample, (now, used)
    if last is None or now - last[0] <= 0:
        return 0.0
    cores = os.cpu_count() or 1
    return round(max(0.0, min(100.0, 100.0 * (used - last[1]) / (now - last[0]) / cores)), 1)


def _process_threads() -> int:
    try:
        with open('/proc/self/status') as f:
            for line in f:
                if line.startswith('Threads:'):
                    return int(line.split()[1])
    except Exception:
        pass
    return threading.active_count()


def gateway_log_file() -> Optional[str]:
    """The file the root logger writes to (logging.file), if any."""
    for h in logging.getLogger().handlers:
        path = getattr(h, 'baseFilename', None)
        if path and os.path.isfile(path):
            return path
    return None


def _tail(path: Optional[str], lines: int) -> List[str]:
    if not path:
        return []
    try:
        with open(path, 'rb') as f:
            f.seek(0, os.SEEK_END)
            f.seek(max(0, f.tell() - 256 * 1024))
            text = f.read().decode('utf-8', errors='replace')
        return [ln.rstrip() for ln in text.splitlines()[-lines:]]
    except Exception:
        return []


def _android_service_status(lines: int) -> Dict[str, str]:
    app = android_app()
    pid = os.getpid()
    started = _gateway_started
    t = os.times()
    summary = 'OpenWXSDR gateway (Android app, in-process)'
    loaded_line = (f"Loaded: {app.get('apk', '?')} ({app.get('package', 'app')} {app.get('version', '')})".rstrip()
                   if app else f"Loaded: {sys.executable}")
    active_line = ('Active: active (running) since '
                   + time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(started))) if started else 'Active: active (running)'
    log_file = gateway_log_file()
    console = _tail(log_file, lines)
    header = [summary, loaded_line, active_line, f"Main PID: {pid}"]
    if log_file:
        header.append(f"Log: {log_file}")
    return {
        'unit': 'OpenWXSDR (Android app)',
        'active': 'active',
        'enabled': 'app',
        'summary': summary,
        'loaded_line': loaded_line,
        'active_line': active_line,
        'main_pid_line': f"Main PID: {pid}",
        'tasks_line': f"Threads: {_process_threads()}",
        'cpu_line': f"CPU: {t.user + t.system:.1f}s",
        'console_status': '\n'.join(header + [''] + console),
    }


# ---------------------------------------------------------------------------
# Subprocesses
# ---------------------------------------------------------------------------

def popen_kwargs(low_priority: bool = False) -> Dict:
    """Extra Popen arguments: no console window on Windows."""
    kw: Dict = {}
    if IS_WINDOWS:
        flags = getattr(subprocess, 'CREATE_NO_WINDOW', 0x08000000)
        if low_priority:
            flags |= getattr(subprocess, 'BELOW_NORMAL_PRIORITY_CLASS', 0x00004000)
        kw['creationflags'] = flags
    return kw


def low_priority_prefix() -> List[str]:
    """['nice', '-n', '10'] where nice exists (Linux); [] on Windows."""
    if IS_WINDOWS:
        return []
    return ['nice', '-n', '10'] if shutil.which('nice') else []


# ---------------------------------------------------------------------------
# SDR devices
# ---------------------------------------------------------------------------

def find_owxrx_binary(configured: Optional[str] = None) -> Optional[str]:
    """owxrx(.exe): config decoding.owxrx_path, bin/ next to the program,
    the in-tree build, PATH."""
    src = source_root()
    candidates = [configured] if configured else []
    candidates += [
        os.path.join(src, 'bin', exe_name('owxrx')),
        os.path.join(src, 'native', 'owxrx', 'build', exe_name('owxrx')),
    ]
    if getattr(sys, 'frozen', False):
        candidates.append(os.path.join(os.path.dirname(sys.executable), 'bin', exe_name('owxrx')))
    for c in candidates:
        if c and os.path.isfile(c) and (IS_WINDOWS or os.access(c, os.X_OK)):
            return c
    return shutil.which('owxrx')


def library_name() -> str:
    """File name of the receiver library on this platform."""
    if IS_WINDOWS:
        return 'owxcore.dll'
    if sys.platform == 'darwin':
        return 'libowxcore.dylib'
    return 'libowxcore.so'


def find_owxcore_library(configured: Optional[str] = None) -> Optional[str]:
    """libowxcore: config decoding.owxcore_path, bin/ next to the program,
    the in-tree build. On Android the bare name: the app's native library
    folder is on the loader path."""
    if configured:
        return configured if (os.path.isfile(configured) or IS_ANDROID) else None
    if IS_ANDROID:
        # The app's nativeLibraryDir (set by the app), else the bare name.
        native = os.environ.get('OWXSDR_NATIVE_LIB_DIR')
        if native and os.path.isfile(os.path.join(native, library_name())):
            return os.path.join(native, library_name())
        return library_name()
    src = source_root()
    for c in (os.path.join(src, 'bin', library_name()),
              os.path.join(src, 'native', 'owxrx', 'build', library_name())):
        if os.path.isfile(c):
            return c
    return None


def owxrx_mode(configured: Optional[str] = None) -> str:
    """'process' (owxrx child process, Linux/Windows default) or 'library'
    (libowxcore in this process; always on Android). Config
    decoding.owxrx_mode: process | library | auto."""
    if IS_ANDROID:
        return 'library'
    mode = str(configured or 'auto').strip().lower()
    return 'library' if mode == 'library' else 'process'


# Android: USB devices the app opened (UsbManager.openDevice), by serial.
# The app registers each descriptor before the gateway starts the receiver;
# owx_engine passes it on as owxrx --fd.
_usb_fds: Dict[str, int] = {}
_usb_lock = threading.Lock()


def register_usb_fd(serial: str, fd: int, driver: str = 'rtlsdr') -> None:
    with _usb_lock:
        _usb_fds[f'{driver}:{serial}'] = int(fd)


def unregister_usb_fd(serial: str, driver: str = 'rtlsdr') -> None:
    with _usb_lock:
        _usb_fds.pop(f'{driver}:{serial}', None)


def usb_fd(serial: Optional[str], driver: str = 'rtlsdr') -> Optional[int]:
    """The descriptor the app registered for this SDR. With no serial, or a
    serial no attached SDR has, the only one of that driver (a single dongle
    works whatever config.yaml calls it). None when there is none (not Android)."""
    with _usb_lock:
        if serial and f'{driver}:{serial}' in _usb_fds:
            return _usb_fds[f'{driver}:{serial}']
        mine = [fd for key, fd in _usb_fds.items() if key.startswith(driver + ':')]
        return mine[0] if len(mine) == 1 else None


def list_sdr_devices(owxrx_path: Optional[str] = None, timeout: float = 6.0) -> Optional[List[Dict]]:
    """Connected SDRs from `owxrx --list` as dicts (driver, index, serial, ...).
    None when the list cannot be read."""
    binary = owxrx_path or find_owxrx_binary()
    if not binary:
        return None
    try:
        r = subprocess.run([binary, '--list'], capture_output=True, text=True,
                           timeout=timeout, **popen_kwargs())
    except (OSError, subprocess.TimeoutExpired):
        return None
    devices = []
    seen_summary = False
    for line in r.stdout.splitlines():
        line = line.strip()
        if not line.startswith('{'):
            continue
        try:
            obj = json.loads(line)
        except ValueError:
            continue
        if obj.get('type') == 'device':
            devices.append(obj)
        elif obj.get('type') == 'devices':
            seen_summary = True
    return devices if seen_summary else None


def connected_rtlsdr_serials(owxrx_path: Optional[str] = None) -> Optional[Set[str]]:
    """Serials of the connected RTL-SDRs; None when unknown (show all)."""
    devices = list_sdr_devices(owxrx_path)
    if devices is not None:
        rtl = [d for d in devices if d.get('driver') == 'rtlsdr']
        if any(not d.get('usable', True) or not d.get('serial') for d in rtl):
            # Windows/WinUSB: a dongle that an owxrx.exe already holds cannot be
            # opened to read its serial - unknown, show all configured devices.
            return None
        return {d['serial'] for d in rtl}
    if IS_WINDOWS:
        return None
    try:
        result = subprocess.run(['rtl_test', '-t'], capture_output=True, text=True, timeout=4)
    except Exception:
        return None
    serials: Set[str] = set()
    for line in (result.stdout + result.stderr).splitlines():
        # Format: "  0:  RTLSDR3, DL2MF_SDR3 0.0ppm, SN: MF20003"
        if 'SN:' in line:
            sn = line.split('SN:')[-1].strip()
            if sn:
                serials.add(sn)
    return serials


# ---------------------------------------------------------------------------
# Service control
# ---------------------------------------------------------------------------

SERVICE_UNIT = 'openwxsdr.service'


def requested_exit_code() -> int:
    return _requested_exit_code


def _exit_gateway(code: int, delay: float) -> None:
    """Windows: stop the gateway cleanly, exit with `code` for the launcher."""
    global _requested_exit_code
    _requested_exit_code = code

    def later():
        time.sleep(delay)
        import _thread
        _thread.interrupt_main()   # runs the app's SIGINT handler: stop(), sys.exit(code)
    threading.Thread(target=later, daemon=True, name='host-os-exit').start()


def set_service_handler(handler: Optional[Callable[[str], None]]) -> None:
    """Android: handler(action) restarts ('restart') or stops ('stop') the
    gateway in-process. It is called on its own thread after the delay."""
    global _service_handler
    _service_handler = handler


def service_control(action: str, delay: float = 1.0) -> bool:
    """restart / stop the gateway. Linux: sudo systemctl <action> openwxsdr.
    Windows: the launcher restarts the gateway process (or keeps it stopped).
    Android: the handler the app registered (set_service_handler)."""
    action = action.strip().lower()
    if action not in ('restart', 'stop'):
        return False
    if IS_ANDROID:
        handler = _service_handler
        if handler is None:
            logger.warning(f'service_control({action}): no Android service handler registered')
            return False

        def run_handler():
            time.sleep(delay)
            try:
                handler(action)
            except Exception as e:
                logger.error(f'service_control({action}): {e}', exc_info=True)
        # Always on its own thread: the handler stops the web server, which
        # must not happen on the request thread that asked for it.
        threading.Thread(target=run_handler, daemon=True, name='host-os-service').start()
        return True
    if IS_WINDOWS:
        _exit_gateway(RESTART_EXIT_CODE if action == 'restart' else STOP_EXIT_CODE, delay)
        return True

    def run():
        time.sleep(delay)
        try:
            subprocess.run(['sudo', 'systemctl', action, SERVICE_UNIT], check=False)
        except Exception:
            pass
    if delay > 0:
        threading.Thread(target=run, daemon=True).start()
    else:
        run()
    return True


def service_status(lines: int = 8) -> Dict[str, str]:
    """Status lines for the Service Status modal."""
    if IS_ANDROID:
        return _android_service_status(lines)
    if IS_WINDOWS:
        pid = os.getpid()
        mode = os.environ.get('OPENWXSDR_RUN_MODE', 'desktop app')
        started = ''
        try:
            import psutil
            p = psutil.Process(pid)
            started = time.strftime('%Y-%m-%d %H:%M:%S', time.localtime(p.create_time()))
            threads = p.num_threads()
            cpu = p.cpu_times()
            cpu_line = f"CPU: {cpu.user + cpu.system:.1f}s"
            tasks_line = f"Threads: {threads}"
        except Exception:
            cpu_line = tasks_line = ''
        log_file = os.path.join(app_root(), 'logs', 'openwxsdr.log')
        console = []
        try:
            with open(log_file, 'r', encoding='utf-8', errors='replace') as f:
                console = [ln.rstrip() for ln in f.readlines()[-lines:]]
        except Exception:
            pass
        summary = f"OpenWXSDR gateway ({mode})"
        loaded_line = f"Loaded: {sys.executable}"
        active_line = f"Active: active (running) since {started}" if started else 'Active: active (running)'
        return {
            'unit': 'OpenWXSDR',
            'active': 'active',
            'enabled': 'autostart' if os.environ.get('OPENWXSDR_AUTOSTART') == '1' else 'manual',
            'summary': summary,
            'loaded_line': loaded_line,
            'active_line': active_line,
            'main_pid_line': f"Main PID: {pid}",
            'tasks_line': tasks_line,
            'cpu_line': cpu_line,
            'console_status': '\n'.join([summary, loaded_line, active_line] + console),
        }

    unit = SERVICE_UNIT
    active = subprocess.run(['systemctl', 'is-active', unit],
                            capture_output=True, text=True, check=False).stdout.strip()
    enabled = subprocess.run(['systemctl', 'is-enabled', unit],
                             capture_output=True, text=True, check=False).stdout.strip()
    status_lines = subprocess.run(['systemctl', 'status', unit, '--no-pager', f'--lines={lines}'],
                                  capture_output=True, text=True, check=False).stdout.strip().splitlines()
    summary = status_lines[0] if status_lines else ''
    loaded_line = active_line = main_pid_line = tasks_line = cpu_line = ''
    console_lines = []
    for line in status_lines:
        stripped = line.rstrip()
        if stripped:
            console_lines.append(stripped)
        text = stripped.strip()
        if text.startswith('Loaded:'):
            loaded_line = text
        elif text.startswith('Active:'):
            active_line = text
        elif text.startswith('Main PID:'):
            main_pid_line = text
        elif text.startswith('Tasks:'):
            tasks_line = text
        elif text.startswith('CPU:'):
            cpu_line = text
    return {
        'unit': unit,
        'active': active or 'unknown',
        'enabled': enabled or 'unknown',
        'summary': summary,
        'loaded_line': loaded_line,
        'active_line': active_line,
        'main_pid_line': main_pid_line,
        'tasks_line': tasks_line,
        'cpu_line': cpu_line,
        'console_status': '\n'.join(console_lines),
    }


# ---------------------------------------------------------------------------
# Windows: child processes die with the gateway
# ---------------------------------------------------------------------------

_job_handle = None


def kill_with_parent(proc) -> None:
    """Windows: put `proc` (owxrx.exe) into a job object that is closed when
    this process ends, so no orphaned owxrx.exe keeps the dongle open after a
    crash or a kill from Task Manager. No-op on Linux (owxrx ends on stdin EOF)."""
    global _job_handle
    if not IS_WINDOWS or proc is None:
        return
    try:
        import ctypes
        from ctypes import wintypes
        k32 = ctypes.WinDLL('kernel32', use_last_error=True)
        if _job_handle is None:
            class IO_COUNTERS(ctypes.Structure):
                _fields_ = [(n, ctypes.c_ulonglong) for n in (
                    'ReadOperationCount', 'WriteOperationCount', 'OtherOperationCount',
                    'ReadTransferCount', 'WriteTransferCount', 'OtherTransferCount')]

            class BASIC(ctypes.Structure):
                _fields_ = [('PerProcessUserTimeLimit', ctypes.c_longlong),
                            ('PerJobUserTimeLimit', ctypes.c_longlong),
                            ('LimitFlags', wintypes.DWORD),
                            ('MinimumWorkingSetSize', ctypes.c_size_t),
                            ('MaximumWorkingSetSize', ctypes.c_size_t),
                            ('ActiveProcessLimit', wintypes.DWORD),
                            ('Affinity', ctypes.c_size_t),
                            ('PriorityClass', wintypes.DWORD),
                            ('SchedulingClass', wintypes.DWORD)]

            class EXTENDED(ctypes.Structure):
                _fields_ = [('BasicLimitInformation', BASIC),
                            ('IoInfo', IO_COUNTERS),
                            ('ProcessMemoryLimit', ctypes.c_size_t),
                            ('JobMemoryLimit', ctypes.c_size_t),
                            ('PeakProcessMemoryUsed', ctypes.c_size_t),
                            ('PeakJobMemoryUsed', ctypes.c_size_t)]

            k32.CreateJobObjectW.restype = wintypes.HANDLE
            job = k32.CreateJobObjectW(None, None)
            info = EXTENDED()
            info.BasicLimitInformation.LimitFlags = 0x2000   # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
            k32.SetInformationJobObject(wintypes.HANDLE(job), 9, ctypes.byref(info), ctypes.sizeof(info))
            _job_handle = job
        k32.AssignProcessToJobObject(wintypes.HANDLE(_job_handle), wintypes.HANDLE(int(proc._handle)))
    except Exception as e:
        logger.debug(f"kill_with_parent: {e}")
