"""
OpenWXSDR on Android: starts the shared gateway (openwxsdr.py, src/) inside
the app. Called from GatewayService.kt through Chaquopy.

  start(owx_dir, home, native_dir, devices_json) -> web UI port
  update_usb(devices_json)     new/removed SDRs: new descriptors, receivers restart
  stop()

The web UI's restart / stop (Settings save, Service menu) arrive through
host_os.service_control(), which calls _service() here: 'restart' stops the
running OpenWXSDR (receivers, outputs, web server), reads config.yaml again
and starts a new one in the same process; 'stop' stops the receivers only,
so the web UI (the app window) keeps working.

owx_dir   the unpacked program files (src/, templates/, static/, ...)
home      OPENWXSDR_HOME: config.yaml, data/, logs (the app's files dir)
devices   [{"driver": "rtlsdr"|"airspy", "serial": "...", "fd": N, "name": "..."}]
"""

import json
import logging
import os
import re
import shutil
import sys
import threading
import traceback

_app = None
_thread = None
_config_path = None
_service_lock = threading.Lock()
_log = logging.getLogger('android')


def _register(devices_json: str):
    from src import host_os
    devices = json.loads(devices_json or '[]')
    with host_os._usb_lock:
        host_os._usb_fds.clear()
    for d in devices:
        host_os.register_usb_fd(d.get('serial') or '', int(d['fd']), d.get('driver', 'rtlsdr'))
    return devices


def _first_config(home: str, owx_dir: str, devices: list) -> str:
    """config.yaml on the first start: the example, with the attached SDR."""
    path = os.path.join(home, 'config.yaml')
    if os.path.isfile(path):
        return path
    text = open(os.path.join(owx_dir, 'config.yaml.example'), encoding='utf-8').read()
    rtl = [d for d in devices if d.get('driver') == 'rtlsdr']
    airspy = [d for d in devices if d.get('driver') == 'airspy']
    if airspy and not rtl:
        text = re.sub(r"(?m)^(\s*type:\s*)'rtlsdr'", r"\1'airspy'", text, count=1)
        text = re.sub(r"(?m)^(\s*airspy_support:\s*)false", r"\1true", text, count=1)
    serial = rtl[0]['serial'] if rtl else ''
    text = text.replace('- serial: "NESDR001"', f'- serial: "{serial}"', 1)
    with open(path, 'w', encoding='utf-8') as f:
        f.write(text)
    return path


def start(owx_dir: str, home: str, native_dir: str, devices_json: str) -> int:
    global _app, _thread
    if _thread is not None and _thread.is_alive():
        return _port()
    os.environ['OPENWXSDR_HOME'] = home
    os.environ['OWXSDR_NATIVE_LIB_DIR'] = native_dir
    os.makedirs(home, exist_ok=True)
    os.chdir(home)
    if owx_dir not in sys.path:
        sys.path.insert(0, owx_dir)

    devices = _register(devices_json)
    config_path = _first_config(home, owx_dir, devices)

    import openwxsdr                      # the same entry point as on the Pi
    from src.openwxsdr_app import OpenWXSDR

    global _config_path
    _config_path = config_path
    config = openwxsdr.load_config(config_path)
    openwxsdr.setup_logging(config)
    _log.info(f'OpenWXSDR on Android, home {home}, SDRs: '
              + (', '.join(f"{d['driver']} {d.get('serial') or '?'} (fd {d['fd']})" for d in devices) or 'none'))

    from src import host_os
    host_os.set_service_handler(_service)
    _launch(config)
    _config_port[0] = int((config.get('webui', {}) or {}).get('port', 5000))
    return _config_port[0]


def _launch(config: dict):
    """A new OpenWXSDR on its own thread (start() blocks until stop())."""
    global _thread
    from src.openwxsdr_app import OpenWXSDR

    def run():
        global _app
        try:
            _app = OpenWXSDR(config)
            from src import host_os
            host_os.mark_gateway_started()
            if not _app.initialize():
                _log.error('OpenWXSDR initialize failed')
                return
            _app.start()                  # blocks until stop()
        except BaseException:
            _log.error('OpenWXSDR stopped: ' + traceback.format_exc())

    _thread = threading.Thread(target=run, name='openwxsdr', daemon=True)
    _thread.start()


def _reset_singletons(config: dict):
    """Module-level instances that captured the old config. The event log keeps
    its file and watcher thread and only takes the new settings."""
    from src.analysis.service import reset_analysis
    from src.analysis.plausibility import reset_filter
    from src.event_log import get_event_log
    reset_analysis()
    reset_filter()
    get_event_log(config).reconfigure(config)


def _service(action: str):
    """host_os.service_control() on Android (its own thread)."""
    with _service_lock:
        if action == 'stop':
            _log.info('Service stop: receivers stopped, web UI keeps running')
            for name in ('device_manager', 'airspy_receiver'):
                part = getattr(_app, name, None)
                if part is not None:
                    part.stop()
            ka9q = getattr(_app, 'ka9q_receiver', None)
            if ka9q is not None:
                ka9q.stop_receiving()
            return
        _log.info('Service restart: reloading ' + str(_config_path))
        import openwxsdr
        try:
            config = openwxsdr.load_config(_config_path)
        except BaseException:
            # A broken config.yaml: keep the running gateway.
            _log.error('Restart cancelled, config.yaml not loaded: ' + traceback.format_exc())
            return
        old, old_thread = _app, _thread
        if old is not None:
            old.stop()
        if old_thread is not None:
            old_thread.join(timeout=20)
            if old_thread.is_alive():
                _log.warning('Restart: old OpenWXSDR thread still running')
        _reset_singletons(config)
        _launch(config)
        _config_port[0] = int((config.get('webui', {}) or {}).get('port', 5000))


_config_port = [5000]


def _port() -> int:
    return _config_port[0]


def update_usb(devices_json: str):
    devices = _register(devices_json)
    _log.info('USB changed: ' + (', '.join(f"{d['driver']} {d.get('serial') or '?'}" for d in devices) or 'no SDR'))
    manager = getattr(_app, 'device_manager', None)
    for w in getattr(manager, '_workers', []) or []:
        w.restart()


def stop():
    if _app is not None:
        try:
            _app.stop()
        except Exception:
            _log.warning('stop: ' + traceback.format_exc())
