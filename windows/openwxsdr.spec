# PyInstaller spec - OpenWXSDR for Windows 64-bit (one-folder build).
#   cd <repo>; pyinstaller --noconfirm windows/openwxsdr.spec
# Result: dist/OpenWXSDR/OpenWXSDR.exe with _internal/ (Python, templates,
# static, assets, bin/owxrx.exe + DLLs). build_windows.ps1 wraps it in the
# Inno Setup installer.
import os
from PyInstaller.utils.hooks import collect_submodules

ROOT = os.path.abspath(os.path.join(SPECPATH, '..'))
WIN = os.path.join(ROOT, 'windows')

datas = [
    (os.path.join(ROOT, 'templates'), 'templates'),
    (os.path.join(ROOT, 'static'), 'static'),
    (os.path.join(ROOT, 'assets'), 'assets'),
    (os.path.join(ROOT, 'config.yaml.example'), '.'),
    (os.path.join(ROOT, 'config_light.yaml.example'), '.'),
    (os.path.join(ROOT, 'campaigns.yaml.example'), '.'),
    (os.path.join(ROOT, 'CHANGELOG.md'), '.'),
    (os.path.join(ROOT, 'LICENSE'), '.'),
]
# owxrx.exe and its DLLs -> _internal/bin (src/host_os.find_owxrx_binary)
binaries = [(os.path.join(WIN, 'bin', f), 'bin') for f in sorted(os.listdir(os.path.join(WIN, 'bin')))]

hiddenimports = (collect_submodules('src') + ['openwxsdr', 'paho.mqtt.client', 'webview', 'pystray._win32',
                                              'PIL.ImageDraw', 'scipy.signal', 'scipy.special'])

a = Analysis(
    [os.path.join(ROOT, 'openwxsdr_win.py')],
    pathex=[ROOT, os.path.join(ROOT, 'src')],
    binaries=binaries,
    datas=datas,
    hiddenimports=hiddenimports,
    excludes=['tkinter', 'matplotlib', 'pytest', 'rtlsdr'],
    noarchive=False,
)
pyz = PYZ(a.pure)
# UTF-8 mode: open() without encoding= reads/writes UTF-8 as on the Pi (not cp1252)
exe = EXE(
    pyz, a.scripts, [('X utf8', None, 'OPTION')],
    exclude_binaries=True,
    name='OpenWXSDR',
    icon=os.path.join(ROOT, 'assets', 'img', 'openwxsdr.ico'),
    console=False,          # windowed: AppUI + tray; the gateway child has no console either
    version=None,
)
# Same program with a console: OpenWXSDR-console.exe --list / --gateway print to the console
exe_console = EXE(
    pyz, a.scripts, [('X utf8', None, 'OPTION')],
    exclude_binaries=True,
    name='OpenWXSDR-console',
    icon=os.path.join(ROOT, 'assets', 'img', 'openwxsdr.ico'),
    console=True,
    version=None,
)
coll = COLLECT(exe, exe_console, a.binaries, a.datas, name='OpenWXSDR')
