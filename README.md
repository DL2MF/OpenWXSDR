# OpenWX SDR - Radiosonde Gateway

OpenWXSDR receives and decodes weather radiosondes with RTL-SDR and Airspy
receivers and uploads the telemetry to OpenWX.de and SondeHub. It runs on
Raspberry Pi and x86_64 Linux gateways, on Windows 64-bit and on Android.

**Current version: 2.0.18.009 (December 5, 2026)**

Version 2.x is a new code base and replaces the 1.0.x series completely.
The last 1.0.x release (V1.0.62) is kept in the branch
[`V1_0`](../../tree/V1_0).

## What is new in 2.x

- **Native receiver engine `owxrx`** (C++, `native/owxrx`): one process per
  SDR handles the band sweep, signal detection and decoding. The decoders
  come from the OpenWX ESP32 projects (OpenWXDeck / OpenWXTTGO): RS41, RS92,
  DFM, M10/M20 and iMet-4.
- Band sweep with automatic channel handling, landing pin for sondes
  descending near the station, SNR and spectrum history, band waterfall.
- Plausibility filter for serials, positions and times before anything is
  uploaded.
- Signal analysis: flight analysis, IQ recordings of undecoded carriers,
  SIGINT reports.
- Platforms: Linux (Raspberry Pi, x86_64), Windows 64-bit (`windows/`),
  Android app with USB SDR support (`android/`).
- KA9Q-radio and the rs1729 decoders are still supported on Linux as an
  alternative receiver path.

See [CHANGELOG.md](CHANGELOG.md) for all changes.

## Folders

| Folder       | Content                                               |
|--------------|-------------------------------------------------------|
| `src/`       | Python gateway: receivers, outputs, analysis, web UI  |
| `native/`    | `owxrx` receiver engine and decoders (C++, CMake)     |
| `templates/`, `static/`, `assets/` | Web UI                          |
| `scripts/`   | Installer helpers, service setup, configuration tool  |
| `windows/`   | Windows build (PyInstaller, Inno Setup, prebuilt `owxrx.exe` and DLLs) |
| `android/`   | Android app (Gradle, Chaquopy)                        |

## Installation (Raspberry Pi / Linux)

```bash
git clone https://github.com/DL2MF/OpenWXSDR.git
cd OpenWXSDR
./install.sh            # interactive; ./install.sh -h for the options
```

The installer sets up the system packages, builds `owxrx`, creates a Python
environment and `config.yaml` from `config.yaml.example`.

Windows: see [windows/README-windows.txt](windows/README-windows.txt).

## Configuration

Copy one of the sample files to `config.yaml` and set at least the callsign,
the station position and your SDR devices:

- `config.yaml.example` - all settings with comments
- `config_light.yaml.example` - a short version with the usual settings
- `campaigns.yaml.example` - optional launch campaigns

Most settings can also be changed in the configuration page of the web UI,
or with `scripts/openwxsdr_config.sh`. `config.yaml` holds your station
identity and upload credentials: never commit it.

## Run

```bash
python3 openwxsdr.py
```

or as a service with `scripts/install_service.sh`. The web UI runs on port
5000 by default.

## Uploads

- OpenWX.de via MQTT or HTTP (`openwx` section)
- SondeHub (`sondehub` section)
- UDP JSON output for local tools

## License

See [LICENSE](LICENSE).

## Contact

Mike, DL2MF - DL2MF@darc.de - https://www.openwx.de
