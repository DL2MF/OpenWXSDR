#!/usr/bin/env python3
"""
OpenWXSDR for Windows 64-bit - launcher.

  OpenWXSDR.exe               desktop app: gateway process + AppUI window + tray icon
  OpenWXSDR.exe --gateway     the gateway alone (what the launcher starts; also for a service)
  OpenWXSDR.exe --list        connected SDRs (owxrx.exe --list)
  OpenWXSDR.exe --no-window   tray only (autostart with Windows)

The gateway is the unchanged OpenWXSDR application (openwxsdr.py main) with
its Flask web UI. The launcher shows that UI in a WebView2 window (pywebview)
on http://127.0.0.1:<webui.port>, keeps the gateway running when the window is
closed (tray), restarts it when the web UI asks for a service restart (exit
code 75), keeps it stopped after 'stop' (76) and restarts it after a crash.

Data (config.yaml, data\\, logs\\) lives in %ProgramData%\\OpenWXSDR, the
program in C:\\Program Files\\OpenWXSDR.
"""

import os
import re
import shutil
import subprocess
import sys
import threading
import time
import urllib.request
import webbrowser

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

from src import __version__                                   # noqa: E402
from src import host_os                                       # noqa: E402

APP_NAME = 'OpenWXSDR'
VERSION_LABEL = f"{__version__}-win"


# ---------------------------------------------------------------------------
# Data folder and first start
# ---------------------------------------------------------------------------

def data_home() -> str:
    home = os.environ.get('OPENWXSDR_HOME') or host_os.windows_data_home()
    os.makedirs(home, exist_ok=True)
    for sub in ('data', 'logs'):
        os.makedirs(os.path.join(home, sub), exist_ok=True)
    return home


def first_start_config(home: str) -> str:
    """config.yaml in the data folder; created from config.yaml.example on the
    first start with the web UI bound to this PC only (127.0.0.1)."""
    cfg = os.path.join(home, 'config.yaml')
    if os.path.exists(cfg):
        return cfg
    src = host_os.source_root()
    for name in ('config.yaml.example', 'campaigns.yaml.example'):
        p = os.path.join(src, name)
        if os.path.exists(p) and not os.path.exists(os.path.join(home, name)):
            shutil.copyfile(p, os.path.join(home, name))
    example = os.path.join(src, 'config.yaml.example')
    with open(example, 'r', encoding='utf-8') as f:
        text = f.read()
    text = local_only_webui(text)
    with open(cfg, 'w', encoding='utf-8') as f:
        f.write(text)
    return cfg


def local_only_webui(text: str) -> str:
    """webui.host '0.0.0.0' -> '127.0.0.1' (phase 1: AppUI only, no LAN access)."""
    m = re.search(r'^webui:\s*$', text, re.M)
    if not m:
        return text
    head, tail = text[:m.end()], text[m.end():]
    tail = re.sub(r"^(\s+host:\s*)'0\.0\.0\.0'(.*)$",
                  r"\1'127.0.0.1'\2  # Windows: this PC only; '0.0.0.0' = LAN web service",
                  tail, count=1, flags=re.M)
    return head + tail


def webui_port(cfg_path: str) -> int:
    try:
        import yaml
        with open(cfg_path, 'r', encoding='utf-8') as f:
            cfg = yaml.safe_load(f) or {}
        return int((cfg.get('webui') or {}).get('port', 5000))
    except Exception:
        return 5000


# ---------------------------------------------------------------------------
# Gateway process
# ---------------------------------------------------------------------------

def run_gateway() -> None:
    """The OpenWXSDR application itself (this process)."""
    home = data_home()
    os.environ['OPENWXSDR_HOME'] = home
    cfg = first_start_config(home)
    os.chdir(home)                      # relative paths (data/, logs/, config.yaml) as on the Pi
    sys.argv = [sys.argv[0], '-c', cfg]
    import openwxsdr
    openwxsdr.main()


class Gateway:
    """Starts and watches the gateway process."""

    def __init__(self, home: str):
        self.home = home
        self.proc = None
        self.wanted = True
        self.state = 'starting'
        self._lock = threading.Lock()
        self._thread = threading.Thread(target=self._loop, daemon=True, name='gateway')

    def command(self):
        if getattr(sys, 'frozen', False):
            return [sys.executable, '--gateway']
        return [sys.executable, os.path.abspath(__file__), '--gateway']

    def start(self):
        self.wanted = True
        if not self._thread.is_alive():
            self._thread.start()

    def _spawn(self):
        env = dict(os.environ)
        env['OPENWXSDR_HOME'] = self.home
        env['PYTHONIOENCODING'] = 'utf-8'
        env['PYTHONUTF8'] = '1'        # open() defaults to UTF-8 as on the Pi
        env['OPENWXSDR_RUN_MODE'] = 'desktop app'
        log = open(os.path.join(self.home, 'logs', 'gateway-console.log'), 'a', encoding='utf-8')
        self.proc = subprocess.Popen(self.command(), cwd=self.home, env=env, stdin=subprocess.DEVNULL,
                                     stdout=log, stderr=subprocess.STDOUT, **host_os.popen_kwargs())
        host_os.kill_with_parent(self.proc)
        log.close()

    def _loop(self):
        backoff = 5
        while True:
            if not self.wanted:
                self.state = 'stopped'
                time.sleep(0.5)
                continue
            with self._lock:
                self.state = 'running'
                self._spawn()
            keep_awake(True)
            code = self.proc.wait()
            keep_awake(False)
            if code == host_os.RESTART_EXIT_CODE:
                self.state = 'restarting'
                backoff = 5
                time.sleep(1)
                continue
            if code == host_os.STOP_EXIT_CODE or not self.wanted:
                self.wanted = False
                continue
            # crash or unexpected exit: restart, slower each time (max 60 s)
            self.state = f'restarting after exit code {code}'
            time.sleep(backoff)
            backoff = min(60, backoff * 2)

    def _ask(self, action: str, url: str) -> bool:
        """Clean stop/restart through the web UI's own service control (the
        gateway publishes its MQTT offline status and saves its state)."""
        try:
            import json
            req = urllib.request.Request(url + '/api/service_control', method='POST',
                                         data=json.dumps({'action': action}).encode(),
                                         headers={'Content-Type': 'application/json'})
            with urllib.request.urlopen(req, timeout=3) as r:
                reply = json.loads(r.read().decode('utf-8', 'replace') or '{}')
            # HTTP 200 alone is not enough: the route reports errors as success false
            return bool(isinstance(reply, dict) and reply.get('success') is True)
        except Exception:
            return False

    def _terminate_later(self, p, wait_s: float = 20.0):
        def run():
            try:
                p.wait(wait_s)
            except Exception:
                try:
                    p.terminate()
                except Exception:
                    pass
        threading.Thread(target=run, daemon=True).start()

    def stop(self, url: str = ''):
        self.wanted = False
        p = self.proc
        if p and p.poll() is None:
            if not (url and self._ask('stop', url)):
                p.terminate()
            else:
                self._terminate_later(p)

    def restart(self, url: str = ''):
        self.wanted = True
        p = self.proc
        if p and p.poll() is None:
            if not (url and self._ask('restart', url)):
                p.terminate()
            else:
                self._terminate_later(p)


def keep_awake(on: bool) -> None:
    """Keep Windows from sleeping while the gateway receives (no USB/network loss)."""
    if os.name != 'nt':
        return
    try:
        import ctypes
        ES_CONTINUOUS, ES_SYSTEM_REQUIRED = 0x80000000, 0x00000001
        ctypes.windll.kernel32.SetThreadExecutionState(ES_CONTINUOUS | (ES_SYSTEM_REQUIRED if on else 0))
    except Exception:
        pass


def wait_for_ui(url: str, timeout: float = 60.0) -> bool:
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            with urllib.request.urlopen(url, timeout=2) as r:
                if r.status < 500:
                    return True
        except Exception:
            time.sleep(0.5)
    return False


def already_running(url: str) -> bool:
    try:
        with urllib.request.urlopen(url + '/api/status', timeout=1.5):
            return True
    except Exception:
        return False


# ---------------------------------------------------------------------------
# Tray icon and AppUI window
# ---------------------------------------------------------------------------

def tray_image():
    from PIL import Image, ImageDraw
    src = host_os.source_root()
    for name in ('assets/img/openwxsdr.ico', 'assets/img/favicon.ico', 'static/favicon.ico'):
        p = os.path.join(src, name)
        if os.path.exists(p):
            try:
                return Image.open(p)
            except Exception:
                pass
    img = Image.new('RGBA', (64, 64), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    d.ellipse((4, 4, 60, 60), fill=(30, 110, 200, 255))
    d.ellipse((22, 18, 42, 38), fill=(255, 255, 255, 255))
    d.line((32, 38, 32, 56), fill=(255, 255, 255, 255), width=4)
    return img


class Desktop:
    def __init__(self, gateway: Gateway, url: str, cfg_path: str, show_window: bool):
        self.gateway = gateway
        self.url = url
        self.cfg_path = cfg_path
        self.show_window = show_window
        self.window = None
        self.icon = None
        self.quitting = False

    # tray actions
    def open_window(self, *_):
        if self.window is not None:
            try:
                self.window.show()
                self.window.restore()
                return
            except Exception:
                pass
        webbrowser.open(self.url)

    def open_browser(self, *_):
        webbrowser.open(self.url)

    def toggle_receiver(self, *_):
        if self.gateway.wanted:
            self.gateway.stop(self.url)
        else:
            self.gateway.start()
        self._refresh()

    def restart_receiver(self, *_):
        self.gateway.restart(self.url)

    def edit_config(self, *_):
        os.startfile(self.cfg_path) if hasattr(os, 'startfile') else None

    def open_folder(self, *_):
        os.startfile(self.gateway.home) if hasattr(os, 'startfile') else None

    def quit(self, *_):
        # Failsafe: whatever blocks below (window.destroy() from the tray
        # thread waits on the GUI thread), the process ends within 20 s.
        failsafe = threading.Timer(20.0, lambda: os._exit(0))
        failsafe.daemon = True
        failsafe.start()
        self.quitting = True
        self.gateway.stop(self.url)
        p = self.gateway.proc
        if p is not None:
            try:
                p.wait(10)
            except Exception:
                try:
                    p.terminate()
                except Exception:
                    pass
        for step in (self.icon.stop if self.icon is not None else None,
                     self.window.destroy if self.window is not None else None):
            if step is None:
                continue
            t = threading.Thread(target=self._quietly, args=(step,), daemon=True)
            t.start()
            t.join(2.0)      # never wait longer for the tray or the window
        time.sleep(0.5)
        os._exit(0)

    @staticmethod
    def _quietly(fn):
        try:
            fn()
        except Exception:
            pass

    def _refresh(self):
        if self.icon is not None:
            try:
                self.icon.update_menu()
            except Exception:
                pass

    def start_tray(self) -> bool:
        try:
            import pystray
        except Exception:
            return False
        item = pystray.MenuItem
        menu = pystray.Menu(
            item('Open OpenWXSDR', self.open_window, default=True),
            item('Open in browser', self.open_browser),
            pystray.Menu.SEPARATOR,
            item(lambda _: 'Stop receiver' if self.gateway.wanted else 'Start receiver', self.toggle_receiver),
            item('Restart receiver', self.restart_receiver),
            pystray.Menu.SEPARATOR,
            item('Edit configuration', self.edit_config),
            item('Open data folder', self.open_folder),
            pystray.Menu.SEPARATOR,
            item(f'Quit OpenWXSDR {VERSION_LABEL}', self.quit),
        )
        self.icon = pystray.Icon(APP_NAME, tray_image(), f'OpenWXSDR {VERSION_LABEL}', menu)
        self.icon.run_detached()
        return True

    def run(self):
        has_tray = self.start_tray()
        wait_for_ui(self.url)
        try:
            import webview
        except Exception:
            webview = None
        if webview is None:
            # No pywebview / WebView2: the default browser shows the same UI.
            webbrowser.open(self.url)
            while not self.quitting:
                time.sleep(1)
            return
        self.window = webview.create_window(f'OpenWXSDR {VERSION_LABEL}', self.url, width=1400, height=900,
                                            min_size=(900, 600), hidden=not self.show_window)

        def on_closing():
            # Closing the window keeps the gateway running in the tray.
            if has_tray and not self.quitting:
                self.window.hide()
                return False
            self.quit()
            return True
        self.window.events.closing += on_closing
        webview.start(private_mode=False, storage_path=os.path.join(self.gateway.home, 'webview'))
        if not has_tray:
            self.quit()
        while not self.quitting:    # window gone, tray still there
            time.sleep(1)


def main():
    args = sys.argv[1:]
    if '--gateway' in args:
        run_gateway()
        return
    if '--list' in args:
        devices = host_os.list_sdr_devices()
        if devices is None:
            print('owxrx.exe --list failed (bin\\owxrx.exe missing?)')
            sys.exit(1)
        for d in devices:
            print(f"{d.get('driver')} {d.get('index')}: {d.get('name', '')} SN: {d.get('serial', '')}")
        print(f"{len(devices)} device(s)")
        return

    home = data_home()
    cfg = first_start_config(home)
    url = f"http://127.0.0.1:{webui_port(cfg)}"
    if already_running(url):
        webbrowser.open(url)
        return
    gateway = Gateway(home)
    gateway.start()
    Desktop(gateway, url, cfg, show_window='--no-window' not in args).run()


if __name__ == '__main__':
    # PyInstaller: the gateway child re-runs this exe with --gateway.
    import multiprocessing
    multiprocessing.freeze_support()
    main()
