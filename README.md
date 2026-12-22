About
===============

Development of OpenWXSDR started in April 2026 on base of the rs1729 decoders. With V2.0 we switched to codebase from OpenWXTTGO, based on rdzTTGO from Hans Reiser, DL9RDZ - [https://github.com/DL9RDZ/](https://github.com/dl9rdz/rdz_ttgo_sonde)

Since V1.0.42 this software is being developed with AI assistence, test and validation is done with beta testers running gateways in the field on different platforms with real radiosondes. 

The webflasher and download for all OpenWX tools is available here: https://flash.openwx.de/

<img width="1210" height="843" alt="grafik" src="https://github.com/user-attachments/assets/ba734af5-35f8-4242-a665-1411566d5a1c" />



# OpenWX <img src="https://cdn.jsdelivr.net/npm/bootstrap-icons/icons/radar.svg" width="24"> SDR - Streamlined Radiosonde Decoder

A lightweight, efficient radiosonde decoder for Raspberry Pi and X86_64 gateways, designed to work with RTL-SDR, Airspy and KA9Q radio receivers. 

OpenWXSDR receives and decodes weather radiosondes with RTL-SDR and Airspy
receivers and uploads the telemetry to OpenWX.de and SondeHub. It runs on
Raspberry Pi and x86_64 Linux gateways, on Windows 64-bit and on Android.

<img width="192" height="108" alt="grafik" src="https://github.com/user-attachments/assets/c264d849-a838-4218-a29f-e4f94d73395d" />

<img width="86" height="108" alt="grafik" src="https://github.com/user-attachments/assets/fbf1104a-8cb1-4d4b-98e9-8495f46a527d" />

<img width="100" height="100" alt="grafik" src="https://github.com/user-attachments/assets/0c84f1c1-93c1-40d9-ab40-84ad738e023a" />

<img width="97" height="112" alt="grafik" src="https://github.com/user-attachments/assets/3bce39f6-1ba7-423f-baf2-74f1eca3f827" />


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
