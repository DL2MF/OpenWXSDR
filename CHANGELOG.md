# Changelog

## 2.0.18 (branch android)
- .001 Version 2.0.18.001 (after 2.0.17-android.002): gateway
  src/__init__.py, owxrx / libowxcore VERSION in owx_session.cpp
  (2.0.18.001 plus -win / -android suffix, owx_api.h comment), owx_engine
  OWXRX_VERSION (decoder_version in the telemetry), Android app
  versionName 2.0.18.001 / versionCode 3, windows/openwxsdr.iss example.
  Android: settings saved in the web UI did not take effect (field report:
  the station callsign). /api/save_config_sections and /api/update_config
  wrote config.yaml (app home), but the restart ran sudo systemctl
  restart openwxsdr, which does nothing on Android, so the running
  gateway kept the old config. Now host_os.set_service_handler(fn):
  service_control() on Android calls the handler the app registered
  (always on its own thread, after the delay; False without a handler).
  openwxsdr_android.py registers _service(): 'restart' reads config.yaml
  again (a broken file cancels the restart and keeps the running gateway),
  stops the running OpenWXSDR (receivers, outputs, web server), waits for
  its thread, resets the module singletons that captured the old config
  (analysis service, plausibility filter; the event log keeps its file and
  watcher and takes the new settings via EventLog.reconfigure) and starts
  a new OpenWXSDR in the same process; 'stop' stops the receivers only, so
  the app window keeps working. /api/service_control replies before the
  restart on Android too (0.5 s delay, as on Windows). Web server: the
  werkzeug server app.run() used is now created with make_server(...,
  threaded=True) and kept, WebUI.stop() shuts it down and stops the SIGINT
  report scheduler (sigint_report.reset_report_service(), the next
  get_report_service() takes the new config); OpenWXSDR.stop() calls it
  last, after the receivers and outputs (Linux/Windows: the process exits
  right after, as before). RS92 ephemeris refresh loop stoppable
  (RS92EphemerisManager.stop(), called from OpenWXSDR.stop()) so a restart
  does not start a second loop. The WebView already retries while the
  server is down; the page reloads after the restart as before. The
  telemetry install ping is sent again after each restart (same install
  id). A changed webui.port needs an app restart on Android (the WebView
  keeps the old port).
  New config.yaml editor (all platforms): System menu > Edit config.yaml
  (disabled like Configuration when webui.enable_config is false), a
  monospace editor with Save, Save & Restart (existing
  /api/service_control restart) and Cancel. GET /api/config_raw returns
  the text and path of config.yaml (cwd, as the other config routes);
  POST /api/config_raw {text} checks it with yaml.safe_load (must be a
  mapping; a YAML error returns the message with line and column and the
  editor selects that line; nothing is written), copies the old file to
  config.yaml.bak, writes via config.yaml.tmp + replace (LF line ends).
  Both routes answer 403 when webui.enable_config is false (the existing
  config routes have no server-side check; the file holds MQTT/SondeHub
  credentials). Tested on the tablet (SM-T636B, Android 15): callsign saved
  via /api/save_config_sections + restart shows in /api/config_sections
  after the restart (web UI back after about 2 s), invalid YAML and a
  non-mapping are refused, raw round-trip identical, original config
  restored. RTL-SDR Blog V4 opens through the app's descriptor (R828D) and
  reopens after each restart.
- .002 Android: the status bar (and navigation bar) in the web UI header
  colour #222222 (templates/index.html .navbar) with light icons instead of
  the theme's blue (MainActivity.darkSystemBars): the WebView sits in a
  dark FrameLayout padded by the system-bar / display-cutout insets
  (Android 15 draws apps edge-to-edge with targetSdk 35); Android 9-14 also
  set statusBarColor / navigationBarColor. Web UI unchanged.
  Battery level in the Sondeview sidebar (static/js/sonde-sidebar.js
  battery(), the only voltage-to-percent mapping; Python only passes the
  voltage on): 0 % is now 1.8 V (2 x 0.9 V lithium cells in series, below
  that the transmitter drops out) instead of 2.0 V, 100 % stays 3.0 V.
  Old: pct = (V - 2.0) * 100; new: pct = (V - 1.8) / 1.2 * 100, rounded
  and clamped to 0..100 (2.0 V now 17 %, 2.4 V 50 %). Version 2.0.18.002
  (gateway, owxrx / libowxcore, app versionCode 4).
- .003 Battery: 0 % now at 1.7 V (field report: a long-flying RS41 still
  transmits at 1.8-1.9 V), 100 % stays 3.0 V: pct = (V - 1.7) / 1.3 * 100,
  rounded, clamped 0..100 (1.9 V 15 %, 2.0 V 23 %, 2.4 V 54 %).
  Android Service Status modal was empty: /api/service_status failed with
  'No such file or directory: systemctl'. host_os.service_status() has an
  Android branch (unit 'OpenWXSDR (Android app)'): Loaded = APK path,
  package and versionName (Chaquopy PackageManager), Active since the last
  gateway (re)start (host_os.mark_gateway_started(), set by
  openwxsdr_android.py), Main PID, Threads (/proc/self/status), CPU seconds
  of the process (os.times()); the Console button shows these lines plus
  the tail of the gateway log file (the root logger's file handler).
  Hardware (Service Status, telemetry ping, MQTT gateway status) on
  Android: manufacturer, model, Android release, SDK and ABI
  (host_os.android_hardware(), android.os.Build through Chaquopy), e.g.
  'samsung SM-T636B (Android 15, SDK 35, arm64-v8a)'; Disk on Android is
  the app's data partition (OPENWXSDR_HOME) instead of /; Hostname is the
  device name from Android's settings (the hostname is 'localhost'). System Statistics
  CPU / RAM were 0 % on Android (no psutil): CPU is now this process's use
  in percent of all cores since the previous poll (host_os.
  process_cpu_percent(); apps cannot read /proc/stat), RAM the used share
  from /proc/meminfo (MemTotal - MemAvailable); also in the Kindle
  dashboard system info. Linux and Windows unchanged. Version 2.0.18.003
  (app versionCode 5).
- .004 Android: Reset statistics (round icon next to RX Statistics) did
  nothing. Its handler asks confirm() first; the app's WebView had no
  WebChromeClient, so every JavaScript alert() / confirm() / prompt() was
  dropped and confirm() returned false (also the service restart and
  config editor messages). MainActivity sets a WebChromeClient (the
  WebView's standard dialogs). /api/reset_statistics itself only clears
  the in-memory counters and works unchanged on Android.
  System Statistics header: title, RX Statistics button and reset icon stay
  in one row (narrow panels such as the tablet wrapped the icon to a second
  line): .owx-sh-row nowrap, the title shrinks with an ellipsis, buttons
  keep their size (templates/index.html).
  Late detection on Android (field report: RS41 X2643019 decoded >10 min
  after OpenWXDroid on another tablet at the same antenna) analysed from
  the tablet log: no dropped sample buffers in about 7 h, process CPU about
  5 %, so not the Android USB transport. The sonde was weak (6-9 dB SNR, about 200
  km) on 404.500 MHz, the border between sweep segments 403.755 and
  405.255; first carrier 06:17:07 (SNR 7.7 dB, no frame within the 8 s
  probe), reopened 06:28:28 and 06:31:25, first frame 06:31:27, decoded
  for 58 s until the sweep left the segment after hold_s 60 and did not
  re-acquire it. Causes are configuration / sweep behaviour on all
  platforms (decoding.scan_threshold_db 10 vs 6 in OpenWXDroid, whose
  comment notes 7-9 dB sondes were missed at 10 dB; OpenWXDroid stays on
  one window instead of sweeping 4 segments; failed probes double the
  cooldown); not changed here (sweep work is in progress elsewhere).
  Version 2.0.18.004 (app versionCode 6).
- .005 Band sweep modes (field report: the reception timeline of a
  sweeping RTL-SDR / Airspy shows a gap every minute). New
  detection.band_sweep.mode, only for an SDR that sweeps:
  fixed (default; enabled: true without a mode stays as before): all
  segments in turn. dynamic: dynamic_focus_s (240 s) on the SDR's own
  center_freq, then dynamic_sweep_s (60 s) band sweep, repeated. ai: the
  first ai_learn_hours (24 h) like fixed while learning the busy channels,
  then ai_focus_s (600 s) on up to ai_max_centers (2) learned focus centres
  and ai_sweep_s (300 s) band sweep; the plan is recomputed every
  ai_replan_s (900 s) and owxrx takes it at its next phase change.
  'band_sweep: dynamic' (string) or a device entry's band_sweep: ai |
  dynamic | fixed enable the sweep with that mode. band_min_hz/band_max_hz,
  per-segment gain (the focus centre uses the nearest segment's gain),
  landing pin and multi-SDR yield work as before.
  owxrx: Receiver::Settings focusCenters / focusSeconds /
  focusSweepSeconds, options --focus Hz[,Hz] --focus-time s --focus-sweep s,
  stdin 'focus <focus_s> <sweep_s> [Hz ...]' (empty = fixed), --help line
  'sweep-focus' (OwxEngineManager.owxrx_has_focus; an older owxrx logs a
  warning and sweeps as fixed). A focus centre receives +-0.42 x sample
  rate (+-1.0 MHz at 2.4 Msps, FOCUS_CORE_SHARE), tuned exactly. In the
  focus phase a sonde found by the sweep outside every focus window keeps
  its sweep segment in the rotation while heard (hold time), as do pinned
  and landing-locked frequencies, visited like sweep segments (dwell /
  probe / hold). In the sweep phase of a schedule a busy segment is kept
  only probe_s (the focus phase serves known sondes); each sweep phase
  continues with the segment after the last one. Status line sweep{} gets
  phase focus|sweep and focus_low/focus_high (window core); spectrum_history
  fills only that core; get_spectrum sweep.mode / phase / focus_mhz;
  window label 'sweep dynamic, focus 403.005'; /api/devices sweep_mode.
  Learning (src/sdr/sweep_learner.py, data/sweep_learning.json, ai_file):
  per SDR serial, channels on the 10 kHz raster within the band, weight =
  number of sondes (a serial counts again after 6 h, frames do not add
  weight, so the focus does not reinforce itself), halved every
  ai_half_life_days (14); learning start kept across restarts; saved every
  5 min and on stop. Plan: greedy cover with windows of +-(0.42 x rate -
  20 kHz), centres on the 5 kHz offset, no learned channel within 25 kHz of
  a centre (DC spike), a 2nd window only for >= ai_min_share (15 %) of the
  weight, at least ai_min_sondes (3). GET /api/sweep_learning: mode,
  table, learning time left, plan per SDR.
  Weak sondes (late RS41 on Android, .004 analysis): learned channels are
  sent to owxrx (--focus-channels, stdin 'channels'); a carrier within
  10 kHz of one opens at scan_threshold_db - 3 dB (not below 6 dB) and its
  back-off after a failed probe stays at the cooldown (60 s) instead of
  doubling to 30 min. Focus centres also keep learned channels away from
  segment edges (404.500 sat on the 403.755 / 405.255 border).
  Tests: owx_receiver_test (focus vs fixed with 4:1 timing: one sonde
  105 vs 109 frames in 120 s with an empty band, two sondes 74 vs 47 frames
  for the focus sonde while the other stays decoded; 'focus' at run time;
  weak carrier opens only as learned channel, retried without growing
  back-off), testscripts/test_sweep_modes.py (config, plan, learner,
  owxrx args and commands). Synthetic only, not yet on hardware.
  owxrx.exe rebuilt (MinGW). Version 2.0.18.005 (app versionCode 7).
- .006 Band sweep tuning for weak sondes (Android tablet analysis, 6 h:
  every sonde was seen as a carrier 20 min - 2 h 50 min before its first
  frame and was given ever shorter looks by the doubling back-off).
  Known sondes kept 300 s: a sonde that decoded keeps its decoders (RS41
  calibration, DFM/M10 state), serial and carrier offset for
  sonde_keep_s (detection.band_sweep, default 300, owxrx --sonde-keep,
  passed when owxrx lists it) after its last frame while the sweep or a
  dynamic focus stop is elsewhere; before: idle_timeout_s (--hold, 120 s,
  still the channel's idle time). On the return it reopens on its
  corrected frequency (channel + last carrier offset), not the first peak.
  A sweeping receiver also parks a sonde channel that went quiet in its
  own segment, and a scan channel opened within 12 kHz takes that state.
  Back-off: a carrier that opened without a frame gets 3 full probes
  (probe_s) at the base cooldown (60 s) before the back-off doubles
  (owxrx --probe-tries, default 3; before: doubling from the 2nd strike),
  and the 'known carrier, no probe' rule only applies after those 3. The
  +6 dB bypass and a decode resetting the count are unchanged.
  Learned channels in every sweep mode: a sweeping receiver remembers the
  frequencies it decoded for 6 h; a carrier within 10 kHz of one opens at
  scan_threshold_db - 3 dB and its back-off stays at 60 s (as the ai
  learned channels). The floor of that lower threshold is now 3 dB (was
  6 dB, which left a 7 dB threshold only 1 dB lower). A receiver that
  does not sweep is unchanged apart from the 3 probes.
  Tablet (DL2MF-21) config: band_sweep hold_s 30 (60), probe_s 12 (8);
  frequency_blacklist + 401.03, 401.05, 400.02, 400.58 MHz (the tablet's
  own spurs, 68 / 16 / 10 opens without a frame in 6 h); mode dynamic and
  scan_threshold_db 7 kept.
  Tests: owx_receiver_test (3 probes before doubling: 5 vs 4 opens in
  20 s; a silent sonde kept beyond the hold time and forgotten after
  sondeKeepSeconds), all existing checks pass. Version 2.0.18.006 (app
  versionCode 8). windows/bin/owxrx.exe still 2.0.18.005: needs the MinGW
  rebuild (build_owxrx_win64.sh).
- .007 SondeHub datetime (SondeHub blocked OpenWXSDR uploads 2026-12-04:
  RS41 Y3333455 frame 6524, auto_rx 01:03:10.997Z, OpenWXSDR 2.0.17.006
  01:02:52.000Z). SondeHub rule: upload the time the sonde sends, as-is,
  to the millisecond; convert GPS->UTC only with leap seconds the sonde
  itself sends; never the receiver clock. All 2.0.x owxrx builds broke it:
  RS41 (0x7C) and RS92 took 18 leap seconds off (86382 = 86400 - 18) and
  cut the ms, M10/M20 took a fixed 18 s off, DFM cut the ms. V1.0.62 used
  the rs1729 JSON 'datetime' unchanged (still so in rs1729_decoder.py):
  RS41/RS92/M20 GPS time, M10 UTC from the leap-second byte it sends, DFM
  the sonde's UTC. owxrx now does the same: SondeTelemetry utcSeconds =
  sonde time as sent, + utcMillis, + timeRef (GPS/UTC). RS41 0x7C, RS92,
  M20: GPS time + ms; RS41 X-series 0x82: UTC; M10: GPS - frame byte 0x1F
  (UTC, rs1729 m10mod); DFM: ms kept. RS41 frame without its time block:
  time = last time + frame-number difference (was receiver clock).
  owx_session JSON 'utc' now seconds.mmm + 'time_ref'. owx_engine: float
  utc, ref_datetime from time_ref, ref_position GPS (RS41/RS92/M10/M20),
  sonde_time flag (new SondeTelemetry field); the SondeHub queue never
  uploads a frame without the sonde's own time. Note: map/log times of
  GPS-time sondes are now 18 s ahead of UTC, as in V1 and auto_rx.
  Tests: test_rs41 (frame 6524 = 1796346190.997 GPS, frame-number fill),
  testscripts/test_sondehub_datetime.py (old payload reproduces the
  report, new = auto_rx datetime, ref GPS, no-time frame skipped); all
  owxrx tests pass. Version 2.0.18.007 (app versionCode 9).
- .008 UDP input for telemetry from other receivers (user request: take
  data in from other stations in the auto_rx payload-summary format).
  New src/input/udp_payload_summary.py, config input.udp_payload_summary
  (off by default): listens on host:port (default 0.0.0.0:55673, the
  auto_rx station.cfg payload_summary_port; our output.udp keeps sending
  to 55672) for radiosonde_auto_rx "PAYLOAD_SUMMARY" JSON (autorx/
  ozimux.py: station, callsign, latitude, longitude, altitude, speed km/h,
  heading, time, model, freq "403.500 MHz", temp, frame, datetime, plus
  bt, humidity, pressure, sats, batt, snr, subtype, vel_v, vel_h).
  SO_REUSEADDR/SO_REUSEPORT, so Chasemapper can share the port. Mapping:
  auto_rx id prefixes removed so the serial matches our own decoders
  (DFM-, M10-, M20-, IMET-, LMS6-, MRZ- ...), model iMet -> IMET
  (subtype iMet-4), DFMxx -> DFM; auto_rx 'no value' markers dropped
  (speed/heading -1, temp -273, bt 65535); time = 'datetime' (UTC), else
  'time' HH:MM:SS on the nearest day. Ignored: other packet types, no
  model (Horus payloads, chase car), 0/0 positions, packets with
  software_name (our own output.udp format, so pointing our output at our
  input cannot loop; a warning is logged when both use the same port).
  Filters: allowed_sources (IPs/networks), stations / ignore_stations
  (auto_rx station names), the same serial+frame from a second sender
  within 60 s, and skip_if_local_s (60): while our own SDR decodes a
  sonde, other receivers' frames of it are dropped. Accepted frames go
  through the normal telemetry path (plausibility filter, map, logfiles,
  events, statistics) as SondeTelemetry external=True (new fields
  external, external_source 'station@ip'), receiver 'UDP <station>',
  decoder udp_payload_summary. They are not uploaded again: SondeHub,
  MQTT, HTTP and UDP output only if input.udp_payload_summary.forward
  sets them true (all false by default); not recorded in the frequency
  repository (not our SDRs). Output side unchanged. config.yaml.example:
  new input: section. Test: testscripts/test_udp_payload_summary.py
  (parser, listener on a real socket: duplicates, station filter, bad
  JSON, local skip, allow-list; routing: external frame reaches the web
  UI and only the forwarded outputs). test_sondehub_datetime and
  test_plausibility still pass. Version 2.0.18.008 (gateway, app
  versionCode 10, windows/openwxsdr.iss); owxrx unchanged (2.0.18.007).
- .009 Fractions of a second everywhere (rdz_ttgo_sonde issue #595:
  SondeHub wants the sonde's time to the millisecond, a time cut to the
  whole second skews speeds and ascent rates). Audit of all types after
  .007: RS41 GPS block 0x7C, RS92, M10, DFM/PS-15 already keep the ms.
  RS41 X-series (0x82, ublox NAV-PVT, UTC): the hundredths byte after the
  date was ignored (.000); now used when < 100, as rs1729 rs41mod. M20
  and iMet-1/-4 send whole seconds only (nothing to keep). Python side:
  new models.parse_iso_utc (any fraction length, offsets; Python 3.10
  fromisoformat only takes 3 or 6 digits, so '..10.99Z' failed) and
  iso_ms (always .mmm Z). Used by the UDP payload-summary input (datetime,
  and HH:MM:SS.fff 'time' now keeps its fraction), the KA9Q path and the
  rs1729 decoder JSON; UDP output and SondeTelemetry.to_dict now always
  write .mmm (isoformat gave 6 digits, or none on a whole second). Two
  paths sent the receiver clock as the sonde's time: KA9Q (datetime
  missing or unparsable) and the legacy Airspy rs1729 path (always
  utcnow, the decoded datetime was dropped). Both now use the sonde's
  time, pass ref_datetime/ref_position, and set sonde_time=False without
  one, so SondeHub never gets the receiver clock. Not changed: MQTT
  (mqtt.openwx.de) 'time' stays whole Unix seconds for the broker ingest.
  Tests: test_rs41 (X-series 01:02:52.99 UTC = .990, ref UTC), all owxrx
  tests; test_sondehub_datetime (+5 fraction checks),
  test_udp_payload_summary, test_owx_engine pass. Version 2.0.18.009
  (gateway, owxrx, app versionCode 11, windows/openwxsdr.iss).
  Builds 2026-12-06, no source change: windows/bin/owxrx.exe and DLLs
  rebuilt from this tree with windows/build_owxrx_win64.sh (MinGW-w64 in
  WSL Ubuntu 24.04; was still 2.0.18.005), now reports 2.0.18.009-win;
  Windows setup rebuilt; Android APK 2.0.18.009 (libowxcore
  2.0.18.009-android) installed on the SM-T636B and SM-T575 tablets. The
  Pi package openwxsdr-2.0.18.009-20261206-001157.tar.gz already matched
  the tree. New build/v2.0.18-release/user_quickreference.pdf (English,
  German, French: functions, usage, system requirements per platform).
- .010 (staged, no version bump yet) Satellites and battery in OpenWX data
  (field report: the new OpenWX/SondeHub upload checker found no sats and
  no battery in OpenWX data for any sonde). Trace: owxrx decoders (RS41,
  RS92, M10, M20, DFM, iMet-4) fill satellites + battery, owx_session JSON
  sends "sats"/"batt", owx_engine passes them on, MQTT output publishes
  "sats" and "batt", owx_db_ingest.py forwards both. The gap was on the
  server: up_batch.php stored them only as the newest value per sonde
  (gw01data.sat/volt) and per gateway (gw01stat), never per frame, so
  gw01positions / gw01track and data/meteo_flight.php had none. Fixed in
  mqtt.openwx.de (up_batch.php 1.5.0, owx_track.php 1.1.0,
  owx_track_satbatt.sql) and the map site (lib/owx_track.php 1.1.0,
  data/meteo_flight.php 1.1.0). Gateway: http_output now also sends
  "sats" (MQTT output always had it).

## 2.0.17-android (branch android, base 2.0.17-win.007)
- .001 Android port, phase 0: the owxrx receiver as a library (plan:
  OpenWXSDR Android port plan doc). OpenWXDroid is not touched; its core
  is merged later. native/owxrx/src/owx_session.cpp holds everything
  main.cpp did, per session instead of process globals (output lock,
  spectrum/SNR state, gain, stop flag, onSpectrum averages), so several
  SDRs can run in one process. C API native/owxrx/include/owx_api.h:
  owx_session_create(owxrx options) / run / command (stdin lines) / stop /
  destroy, owx_list_devices, owx_usage, owx_version; output = the same JSON
  lines through a callback. Commands sent before the receiver is up wait
  and are applied when it starts. owxrx(.exe) is now a thin main() around
  it, same options, stdin commands and stdout lines (replay output
  byte-identical to 2.0.17-win.007; a bad option now also prints a JSON
  error line). New libowxcore.so (CMake OWX_LIBRARY, default on except
  Windows; only owx_* exported). New options --input FILE (samples from a
  file, like --stdin) and --fd N (Android: USB descriptor from the app;
  needs OWX_USB_ADOPT / OWX_HAVE_AIRSPY_FD). owxrx VERSION 2.0.17.008
  (-win / -android suffix). Python: src/sdr/owx_inprocess.py runs a
  libowxcore session through ctypes with the Popen interface owx_engine
  uses; OwxEngineManager.spawn() picks it with decoding.owxrx_mode:
  library (default process; always library on Android), library path
  decoding.owxcore_path. host_os: IS_ANDROID, PLATFORM_NAME android,
  find_owxcore_library, owxrx_mode, register_usb_fd/usb_fd (passed as
  --fd). Tests: tests/test_api.cpp (owx_api_test: options, two sessions on
  one recording, quit) and testscripts/test_owx_inprocess.py (Popen
  stand-in, engine in library mode, usb_fd); all owxrx tests and
  test_owx_engine.py pass unchanged. Windows build not yet rebuilt.
- .002 Android port, phase 1: first Android app (android/, Gradle, package
  de.openwx.sdr, versionName 2.0.17-android.002, minSdk 28 / Android 9,
  ABIs arm64-v8a, x86_64 emulator (64-bit only: Chaquopy has no Python
  3.12 for 32-bit ARM; decided, no Nexus 7)). Kotlin shell:
  MainActivity (WebView on 127.0.0.1:<webui port>), GatewayService
  (foreground service connectedDevice, wake lock), UsbSdrs (USB permission,
  RTL-SDR/Airspy ids, opens the descriptors), AssetInstaller (shared
  program files unpacked to filesDir/owx). The gateway is the same Python
  code via Chaquopy (Python 3.12), started by
  app/src/main/python/openwxsdr_android.py (OPENWXSDR_HOME = filesDir/home,
  first config.yaml from config.yaml.example with the attached SDR;
  USB attach/detach re-registers fds and restarts the receivers).
  libowxcore.so built by app/src/main/cpp/CMakeLists.txt (libusb 1.0.27,
  rtl-sdr-blog 1.3.6, airspyone_host, OWX_USB_ADOPT + OWX_HAVE_AIRSPY_FD);
  shared source lists in native/owxrx/sources.cmake. usb_adopt.c/.h copied
  read-only from OpenWXDroid to native/owxrx/src/android/; adopting a USB
  fd is serialised (libusb hook is global). Shared fixes: signal handlers
  only on the main thread (gateway in a thread on Android); host_os finds
  libowxcore in OWXSDR_NATIVE_LIB_DIR; usb_fd falls back to the only SDR
  of a driver. No -android SondeHub suffix (decided: not needed); MQTT
  platform is android. Build: Gradle wrapper generated (8.10.2);
  librtlsdr and USB adopt messages go to logcat (tags owx_rtlsdr,
  owx_usb; librtlsdr.c compiled with fprintf renamed to owx_rtl_fprintf).

## 2.0.17-win (branch windows, base 2.0.17.006)
- .001 Windows 64-bit version, phase 1 (plan: Windows fork plan doc).
  Same code base as the Pi; Windows differences in src/host_os.py.
  owxrx.exe: cross-built with MinGW-w64 (windows/build_owxrx_win64.sh)
  against librtlsdr 2.0.1 (RTL-SDR Blog V4), libairspy 1.0.10 and
  libusb 1.0.27 DLLs, prebuilt in windows/bin. New owxrx --list (all
  RTL-SDR/Airspy devices as JSON, replaces rtl_test -t in the web UI and
  --test-sdr); Windows: Ctrl/close events instead of SIGTERM/SIGPIPE,
  binary stdin for --stdin, gmtime_s, CRLF-safe stdin commands.
  Python: data paths follow OPENWXSDR_HOME (%ProgramData%\OpenWXSDR);
  service restart/stop without systemctl (gateway exits 75/76, launcher
  restarts or keeps it stopped); uptime/RAM/disk/hardware without /proc;
  owxrx.exe without console window, in a job object (dies with the app);
  UTF-8 mode; rotating log 5 x 10 MB. Windows: no SDR = web UI stays up
  (configure, then Restart receiver). KA9Q not supported on Windows.
  MQTT status and spectrum carry "platform": "windows"/"linux"; SondeHub
  software_name stays OpenWXSDR, version 2.0.17.006-win.
  openwxsdr_win.py / OpenWXSDR.exe: gateway process + AppUI window
  (pywebview, Edge WebView2) on http://127.0.0.1:5000 + tray icon (Open,
  Open in browser, Stop/Start/Restart receiver, Edit configuration, Open
  data folder, Quit); closing the window keeps it running; keeps Windows
  awake while receiving. First start: config.yaml from the example with
  webui.host 127.0.0.1 (LAN: set 0.0.0.0). Packaging: windows/openwxsdr.spec
  (PyInstaller one-folder), windows/openwxsdr.iss (Inno Setup, Start menu,
  autostart, Zadig link), windows/build_windows.ps1, README-windows.txt.
  Tests: testscripts/test_host_os.py; owxrx tests pass on Linux; the
  Windows binaries and the window/tray are not yet run on Windows.
- .002 Build fixes after the first Windows build. event_log,
  spectrum_history, snr_calibration, analysis service/iq_store/
  sigint_report: APP_ROOT = OPENWXSDR_HOME or the source tree without
  importing host_os, so the standalone test scripts import again. IQ dir
  through os.path.normpath (no mixed / and \ separators). build_windows.ps1
  test step: pytest only on test_host_os.py (failure stops the build),
  every other testscripts/test_*.py run as a script with PASS/FAIL per file
  and a summary, failures only as warnings (several need Linux binaries or
  .cu8 recordings); test_host_os fakes owxrx with a .cmd wrapper on
  Windows (no #! scripts there). New OpenWXSDR-console.exe in the program folder (same
  program, console=True) so --list / --gateway print to the console.
  owxrx.exe still reports 2.0.17.003-win, fixed with the next owxrx rebuild.
- .003 Tray Quit hang: after Quit the window process stayed alive without
  a window (window.destroy() from the tray thread waits on the GUI thread,
  os._exit was never reached) and kept dist/ locked. Desktop.quit now
  starts a 20 s failsafe os._exit at once, waits at most 10 s for the
  gateway, runs icon.stop() and window.destroy() each in a daemon thread
  (max 2 s) and then exits. Closing the window with X is unchanged.
- .004 Service stop/restart: the /api/service_control route function in
  WebUI._setup_routes shadowed host_os.service_control, so web UI
  Stop/Restart and the restart after an SDR type change failed with
  TypeError 'delay' (would hit the Pi too). web_server imports it as
  host_service_control. Launcher Gateway._ask() counts as done only when
  the reply has success true (before: any HTTP 200, so tray Stop/Restart/
  Quit waited for the kill timeout). test_host_os checks both.
- .005 Map marker images: templates/index.html loads the start, balloon,
  burst, chute and target markers from /static/img/, but the files are
  only in assets/img (no static/img in the repo or the Windows build:
  broken images). New route /static/img/<file> serves static/img when the
  file is there, else assets/img (web_server.static_img_dir), so it works
  on the Pi and on Windows. test_host_os checks the five markers.
- .006 owxrx output and sample drops (Windows field night: far fewer frames
  than the Pis). owx_engine: the stdout reader thread only queues lines, a
  worker thread parses them and handles frames/status, so a slow handler
  no longer blocks owxrx's stdout writes (its DSP thread then dropped
  sample buffers); 64 KB read buffer; a warning when more than 500 lines
  wait. owxrx's 'dropped' counter is logged as a WARNING when it rises
  (delta and total, at most once per 60 s) and shown per receiver in
  /api/receivers ('dropped'). README-windows: NESDR on WinUSB via Zadig,
  not libusbK (libusbK 3.1.0.0 linked to a 0xB8 bluescreen). Tests in
  test_host_os (no frame lost, writer not blocked, warning rate limit).
- .007 owxrx band sweep ignores wandering local spurs. A carrier within
  ±50 kHz of a carrier that already opened without a decode (a wandering
  local spur, e.g. a PC/USB clock at 401.005-401.055 MHz) counts as known:
  it shares that back-off and no longer holds the sweep segment 8 s for a
  probe (it is still decoded if it turns out to be a sonde). While sondes
  of other segments are parked and decoding, a new carrier gets at most
  4 s probe. Synthetic test in test_receiver (sonde 405.3 + spurs 400.655,
  401.005-401.055, 403.2, 240 s): frames 135 -> 164, time on the sonde's
  segment 59 % -> 72 %. owxrx VERSION 2.0.17.007(-win). Shared source:
  affects the Pi build too.

## 2.0.17
- .001 M10/M20 serials (field report: a gateway uploaded several invalid
  M10 serials to OpenWX and SondeHub). owxrx: a CRC-good frame whose
  serial cannot exist (year digit A-F, month 0 or 13-15, digit > 9) is
  dropped and no longer taught to the frame repair; a serial is reported
  only after 2 frames in a row carried it with its serial bytes really
  received (not filled in by the repair) and GPS time 1-30 s apart; a
  single frame with another serial is never reported under it, a new
  sonde on the same frequency is confirmed the same way. Altitude
  outside -1000..60000 m = no position. Python: owx_engine drops M10/M20
  serials not in the printed form AAB-C-DDDDD, the plausibility filter
  also checks it for KA9Q/Airspy (rs1729) frames and holds a new serial
  until a second frame within 60 s, the SondeHub queue accepts only that
  form (before any alphanumeric string). Costs one frame per new sonde.
  Band sweep landing pin (detection.band_sweep.landing_pin): a sonde
  decoded below max_altitude_m (3000) within max_range_km (30) of the
  station and descending gets its frequency pinned and the sweep stays on
  its segment (new owxrx stdin command 'lock') until it has landed
  (altitude steady for landed_after_s 180), was lost (lost_after_s 120)
  or max_pin_s (3600) passed; then the sweep resumes. Logged and shown in
  the events bell. Needs station.lat/lon. owxrx must be rebuilt
  (install.sh), version 2.0.17.001.
- .002 Web UI restyle after OpenWX.de: Sondeview sidebar slides in from
  the left (static/js/sonde-sidebar.js + static/css/sonde-sidebar.css):
  one row per sonde with type label, altitude and flight profile; a click
  centres the map and opens the details (datetime, coordinates, altitude
  + max, rate V/H, type, distance/elevation, frequency, battery, PTU,
  frame, GNSS bars, flight time, burst timer, received via) with Popup,
  Statistics, Predict, External (logfile sondes: Statistics, Close).
  Filter and sort, inactive (logfile) sondes below. Sonde tiles removed
  from the right sidebar. Sonde, first frame, burst and landing popups
  in the OpenWX.de card style (0.8 opaque). /api/sondes adds 'sats' and
  'profile' (max 60 points). New webui.left_sidebar (false = closed at
  start) and webui.right_sidebar (false = only System Statistics as an
  overlay top right); 'Sondeview' button first in the header toggles it.
  Statistics overlay compact (290 px wide, smaller tiles and fonts).
- .003 RS92 time fix: owxrx divided the RS92 GPS time of week by 1000
  twice (rs92_frame.cpp already stores seconds), so every RS92 frame was
  stamped Sunday 00:00-00:10 UTC of the GPS week ("12:0x AM") and sent
  to SondeHub/OpenWX with that time; gpsTowMs was seconds, now ms. Other
  sonde types not affected. Spectrum scan: noise floor and spectrum now
  shown in dBFS/Hz (power density, like V1.0.62's Welch scan) instead of
  dBFS per 2.34 kHz FFT bin: about -99 instead of -63 at 2.4 Msps (offset
  10*log10(bin Hz * 1.5) = 35.5 dB). Display only, same sensitivity; SNR,
  threshold and the band waterfall history are unchanged. /api/spectrum
  adds power_unit. owxrx must be rebuilt (install.sh), version 2.0.17.003.
- .004 Web UI fixes (test client): 'Statistics' of a sonde loaded from a
  logfile (Show on map) opens the statistics window again (before the
  data were only loaded into the closed window); every logfile sonde in
  the Sondeview sidebar has the button, map-only tracks remember their
  logfile. 'Statistics' of a sonde the service no longer holds in memory
  falls back to its newest logfile instead of 'Failed to fetch sonde
  history'; old error boxes are cleared each time the window opens.
  Without right sidebar: Menu > 'System Health' shows System Health and
  SDR devices as a compact 0.8 opaque panel below the statistics
  overlay, with a close X. Web UI only, no owxrx rebuild.
- .005 Map burst marker and track popups. Burst marker (red ring, as
  map.openwx.de) was missing on live and logfile tracks: live tracks only
  looked for it once when the path was created, from fields /api/sondes
  never sent; logfile tracks had none. /api/sondes now sends 'burst'
  (highest positioned frame once a later frame is 300 m below it, same
  rule as map.openwx.de) and the first frame's lat/lon/frame; the map
  adds the ring on the update the burst is detected. Logfile tracks
  (Show on map, Statistics > Show on map, right-click landing path) get
  it from their frames. Start, burst and last position popups of all
  tracks redesigned like map.openwx.de: type badge, serial, Start/Burst
  tag, two-column icon tiles (first altitude/frame/RX, burst altitude,
  ascent time, frequency, position, flight time; last position: altitude,
  climb, speed, PTU, battery, GNSS, frame), LATEST section (last altitude
  with climb, last heard), buttons Track (fit map), GPX, Statistics.
  Web UI only, no owxrx rebuild.
- .006 Menu: 'System Health' (without right sidebar) moved from 'Menu'
  to 'System', first entry above 'System Dashboard' (no divider).
  System Statistics: the sondes tile reads 'Latest Sondes' when none of
  the listed sondes was received within the last 60 s, and 'Active
  Sondes' again as soon as one is received.

## 2.0.16
- Dashboard 24 h band waterfall 400-406 MHz (1 line/min, 10 kHz),
  per UTC day; double height, PNG save + daily autosave.
- Events panel (bell): service, sonde start/end, manual frequency,
  PNG saved; persistent, save/clear.
- .002 cleanup: flux242/channelizer removed, configs, thread fixes,
  SondeHub direct mode PS-15.
- .003 events: 'landed' (< 500 m, silent 3 min) replaces 'ended'.
- .004 Kindle view: no error on frames with empty fields.
- .005-.008 waterfall: 'Expand view', IDs always shown, marker line
  at the signal edge; station + receivers (Airspy0) in title, PNG.
- .009 Kindle view: Pillow now a required package (was commented
  out in requirements.txt, so never installed); install.sh adds
  fonts-dejavu-core; clear 503 hint and error text if Pillow missing.
- .010 Dashboard: sonde list no longer stuck on 'Loading sonde data'
  after a service restart; logs reload once per service start.
- .011 Band sweep gain + waterfall: a sweeping RTL-SDR no longer runs
  tuner AGC (re-settled on every hop near full gain) but a fixed gain,
  band_sweep.max_gain 32.8 dB (higher manual gain capped, 0 = off,
  per device sweep_gain). owxrx overload protection keeps one gain per
  sweep segment, so a strong signal in one segment no longer pulls the
  whole band down and the gain no longer jumps with every hop. Waterfall:
  each segment fills only its own share of the band (no averaged
  overlap blocks); with band sweep it shows dB above the local noise
  floor (spectrum_history.flatten auto/true/false); colour scale starts
  at the noise floor (PNG + dashboard).
- .012 iMet-4 decoding: owxrx had no iMet decoder, so a strong iMet-4
  (e.g. 404.000 MHz) got a channel from the scan, never produced a
  frame and was closed as a dead carrier. New native chain: Bell-202
  AFSK demodulator (1200/2200 Hz, 1200 baud 8N1) on the M10/M20 filter
  path, CRC-checked iMet packets (PTU/ePTU, GPS/eGPS), decoder with
  position, PTU, battery, velocities. iMet-1 told apart by its frame
  rate. ID as radiosonde_auto_rx (power-on time + frequency hash), so
  SondeHub merges the uploads with other stations (type iMet-4,
  manufacturer Intermet Systems). Enabled by 'iMet' in sonde_types;
  owxrx must be rebuilt (install.sh does it). ~10 % more CPU per channel.
- .013 Unidentified sonde detection mode (phase 1 of 3): evidence layer
  around the unchanged live decoders. Every flight is analysed when the
  sonde goes silent, and the whole log history on request (dashboard
  'Re-analyse logs', scripts/reanalyse_tracks.py): first/last time,
  first/max altitude, ascent seen or not, descent rate, horizontal speed
  before the descent, sondes appearing together. Protocol/variant,
  deployment (balloon / descent only / possible dropsonde) and
  confirmation are kept apart; 'possible dropsonde' needs a high first
  reception with descent and no ascent plus aircraft-like motion, level
  flight, a group or a release window from data/campaigns.yaml
  (campaigns.yaml.example). Operator verdict per flight (confirmed /
  rejected + note). owxrx marks RS41 frames with the encrypted block as
  RS41-SGM (status metadata only, rebuild needed). Unexplained signals:
  owxrx channels that never decode (with or without known framing) and
  waterfall carriers without a sonde, kept in data/analysis. Events bell:
  SGM, PS-15, high first frame descending, aircraft speed, possible
  dropsonde, undecoded carriers. New dashboard section; config
  detection.unidentified.
- .014 Triggered IQ preservation (unidentified mode, phase 2 of 3):
  owxrx keeps the last 60 s of every open channel's baseband in RAM
  (~96 kHz ci8, 0.19 MB/s; optional ci16 or ~240 kHz 'wide'; shortened
  automatically to 15 % of the RAM). A trigger writes this pre-trigger
  part plus what follows to data/iq as SigMF (.sigmf-data/.sigmf-meta:
  UTC, frequency, rate, scale, gain, ppm, receiver, station, trigger,
  version, sweep gaps as captures, decoded sondes as annotations) and
  .frames.jsonl (raw hex of every frame caught, decoded or not, plus the
  decoder JSON). Triggers: a carrier without any frame for 10 s (owxrx,
  same carrier at most every 6 h), candidate sondes (SGM, PS-15, first
  heard high and descending, aircraft speed: 10 min), 'Record channel'
  on the dashboard, record_all for testing with known sondes. Ends with
  the time asked, when the channel closes (signal gone + hold time) or
  after 15 min. Disk quota 2000 MB, oldest first, 'Keep' protected.
  Recordings replay through owxrx (--stdin --format ci8 --rate
  --iq-scale; command in the meta file). Needs the owxrx rebuild;
  without it OpenWXSDR runs as before. Config
  detection.unidentified.iq.
- .015 Signal spectrum popup: a click on a frequency under 'Unexplained
  signals' or 'IQ recordings' opens the spectrum of that signal. Live:
  the current owxrx spectrum +-100 kHz (~2.3 kHz bins, every 2 s) while
  an SDR has it in view. Band waterfall: the minutes of the signal (+-20
  min) +-150 kHz with sonde markers, mean and peak level per column. IQ
  recording (if one exists): average spectrum (~94 Hz bins), occupied
  bandwidth, spectrogram and the FM discriminator spectrum with its tones
  (1200/2200 Hz shown as Bell-202 AFSK, iMet); without a recording a
  'Record 15 min now' button. Worked out on demand with numpy, cached as
  <name>.spectrum.json (removed with the recording). No owxrx rebuild.
- .016 Field fixes (testers in France). Band sweep: band_min_hz /
  band_max_hz are now enforced. The first sweep segment's window reaches
  ~0.6 MHz below band_min_hz and owxrx opened channels there (400.485,
  400.525, 400.645 with band_min 400.800); the scan only checked
  400.01-405.99. Now no channel is opened and no 'detected' entry is
  written outside the configured band, a scan channel whose sonde
  decodes outside it is closed; manual (pinned) frequencies are exempt.
  With band_sweep enabled the band also applies to an SDR that covers
  it without sweeping (new owxrx --band). RS92: frames the Reed-Solomon
  decoder could not repair still gave their serial, so one sonde
  (K4433216) produced dozens of garbled IDs (K44332q6, 44#3216 ...),
  each with its own log file. The serial is now only taken from a CFG
  block with a good CRC, must read letter + 7 digits and is confirmed
  after 2 consecutive frames; damaged frames are kept under the
  confirmed serial, the GPS block CRC is checked too. RS92 temperature,
  humidity and pressure were never decoded (T/P/H N/A): now computed
  from the 32 calibration subframes (rs1729 method), shown after ~32 s.
  Needs the owxrx rebuild (install.sh does it).
- .017 Signal Intelligence view: new config key sigint_enable
  (true/false, under webui: or at the top level; default false). With
  true the dashboard menu gets a 'Signal Intelligence' button (between
  Receiver Statistics and View Logfiles) that opens /sigint: the 24 h
  band waterfall plus Unidentified Sondes, Unexplained signals and IQ
  recordings. The waterfall stays on the dashboard either way; the
  detection lists are only shown in that view (false: hidden, the
  analysis keeps running). In the view a click on a sonde label or
  marker in the waterfall jumps to its flight in the list (switches on
  'Show all flights' and a longer period when needed, highlights the
  row). Frequency links in the lists are plain text (no underline, not
  bold). Unexplained signals: 'sync word found, decoder rejected'
  instead of '-- framing'.
- .018 Fix for .017: the frequency links in Unexplained signals and IQ
  recordings looked like plain text; they are links again in the link
  colour of the sonde IDs (not bold, not underlined) and open the
  spectrum popup. Signal Intelligence view: the 'Loading historical data'
  dialog no longer opens there; it could stay over the page and block
  every click. Dashboard: that dialog is closed reliably when there are
  no logs of today (closing it while it faded in left it open).
- .019 SIGINT RX report: new config keys sigint_report (true/false) and
  sigint_report_interval (24 / 48 / 72 / weekly), under webui: like
  sigint_enable or top level. true writes a report after every interval
  (a few minutes after 00:00 UTC; weekly on Monday 00:00 UTC) to
  data/reports as one self-contained HTML file (+ .json figures). The
  report: time range and key figures; number and types of all sondes
  received (from data/logs, flight analysis), sondes per hour/day;
  table of the frequencies used (flights, types, first/last, best SNR,
  flagged, unexplained); the latest 24 h band waterfall (JPEG, PNG
  without Pillow); a written summary of identified, unidentified and
  special candidates (possible dropsondes, descent only, PS-15, SGM,
  undecoded framing) and an outlook with observation settings for the
  next interval (busy hours, frequencies, IQ recording, blacklist,
  antenna/gain hints, campaign windows, expected sonde count). The text
  is composed locally from the measured figures with varying wording,
  order and emphasis (no cloud service), compared with the previous
  report. Signal Intelligence view: 'RX Reports' list (open/download)
  and 'Generate report now' for 24/48/72 h or a week; events bell entry
  'SIGINT RX report ready'. API /api/sigint/reports, /generate,
  /sigint/report/<name>. Test testscripts/test_sigint_report.py.
- .020 Plausibility filter for decoded frames (both test gateways showed
  DFM17 23035563 / 23035495 with max altitudes of 34 906 992 m and
  26 853 610 m in the day view). Every frame is checked per sonde before
  it reaches the sonde log, map, statistics, events, MQTT/UDP/HTTP or
  SondeHub: absolute limits (altitude -500..50 000 m, valid lat/lon, not
  0/0, |vel_h| and |vel_v| <= 200 m/s) and against the last accepted
  frame of the same serial: horizontal jump <= speed * 2 * dt + 500 m,
  altitude change <= ascent * 2 * dt + 150 m (speed/ascent = the larger
  reported value of both frames, at least 10 / 8 m/s; 100 / 60 m/s when
  unknown). Rejected frames are dropped with a warning in the service
  log and never become the reference; if the reference itself was bad,
  3 consecutive frames that agree with each other replace it. Logs
  written before this version are cleaned the same way when read: day
  view / Unidentified Sondes flight list, SIGINT report, log charts,
  restored map track, RX statistics first/last altitude, logfile map
  and GPX/KML export (altitude limits). Stored flights in
  data/analysis/tracks.json with impossible altitudes are re-analysed
  once at start. New optional config section plausibility: (enabled,
  max_alt_m, min_alt_m, max_speed_mps, max_vspeed_mps, factor,
  min_speed_mps, min_ascent_mps, tol_h_m, tol_v_m, reanchor_frames).
  New src/analysis/plausibility.py, test testscripts/test_plausibility.py.
- .021 Full disk on a gateway (Errno 28 'No space left on device' on
  every log line and sonde log write). IQ preservation only knew its
  own size quota (max_disk_mb 2000) and only counted recordings listed
  in data/iq/index.jsonl, so recordings whose index entry was never
  written (disk full, service killed) were never removed. New key
  detection.unidentified.iq.min_free_mb (default 1000): the oldest
  recordings (never 'keep') are removed until that much space is free,
  unindexed .sigmf-data files count for quota and free space, a new
  recording (also owxrx auto 'undecoded') is stopped at once when the
  disk is below the limit, and running recordings are stopped by a
  check every minute. 0 = off. A full disk no longer turns each log
  line into a 'Logging error' traceback.
- .022 Plain carriers: owxrx's automatic 'undecoded' IQ recording is
  stopped at once and its file removed when the frequency (+-15 kHz)
  was already seen as a plain carrier (channel without any sync word,
  or a waterfall carrier without a sonde) within carrier_memory_days
  (detection.unidentified, default 30) and never with sync words, and
  the open channel has none either. The first sighting is still
  recorded. Events bell: only 'Undecoded <family> framing' (sync words
  found, decoder rejected) is notified; plain carriers and unexplained
  waterfall signals are only listed in the Signal Intelligence view.
- .023 Large IQ recordings (47-125 MB, 402.700 MHz): 'first heard
  descending' candidate recordings (candidate_s 600 s, ~0.19 MB/s ci8)
  were triggered again after every service restart for a sonde already
  being tracked (W3961115, normal balloon after burst), because the
  'first frame' memory was not persistent. The candidate now needs a
  real first reception: no log of that serial started more than 2 min
  earlier within flight_gap_s + 12 h.
- .024 SIGINT summaries, plain carriers, replay. New config key
  sigint_report_summary (true/false): a summary report over a longer
  period in data/reports (sigint_summary_*.html) - with the interval
  24/48/72 a weekly summary on Saturday 00:00 UTC (Saturday-Friday;
  .025), with the weekly interval a monthly summary on the
  1st of the next month 00:00 UTC (previous calendar month). Same content
  as a report plus sondes per day and the list of the single reports of
  the period; compared with the previous summary. 'Generate report now'
  also offers a weekly (last 7 days) and monthly (month so far) summary.
  Plain carriers: an automatic 'undecoded' IQ recording without any
  frame or sync word is analysed when it ends (short FFTs over the whole
  recording: share of the power within +-400 Hz of the carrier); an
  unmodulated carrier is removed at once (iq.discard_plain_carriers,
  default true), its signal entry marked 'no modulation' (and remembered,
  so it is not recorded again), and no events bell entry is made - before,
  the first recording of a carrier stayed on disk and raised 'IQ recording
  saved'. Recordings with modulation are kept and notified. Older
  recordings are checked in the background (5 per minute). Unexplained
  carriers themselves raise no event (only 'Undecoded <family> framing').
  Replay in the Signal Intelligence view (IQ recordings): 'Decode' runs
  the recording through owxrx again (--stdin, as fast as the CPU allows)
  and shows the sondes, frames, last position and the channel's sync
  count; 'Listen' plays the FM-demodulated audio (16 kHz WAV, first
  10 min, download possible). API /api/iq/replay/<name>,
  /api/iq/audio/<name>. Tests testscripts/test_iq_replay.py,
  test_sigint_report.py.
- .025 Weekly SIGINT summary on Saturday 00:00 UTC (covers Saturday to
  Friday) instead of Sunday 00:00.
- .026 Stable SNR in band sweep mode, SNR calibration per SDR. Report:
  French gateways showed the same M20 at a steady RSSI (-40 dBFS) but an
  SNR jumping between ~19 and ~5 dB from one sweep visit to the next.
  Cause: owxrx took the SNR as the peak of ONE 0.5 s spectrum within
  +-6 kHz of the channel minus the median of the WHOLE window the SDR was
  tuned to at that moment. That reference moved with every hop (other
  carriers, tuner roll-off and the gain of the segment), a frame decoded
  right after a hop could be measured against the previous segment's
  window (the sonde at its edge), the AFC offset was ignored, and one FSK
  spectrum alone varies by +-3-4 dB. With several SDRs a sonde handed from
  one SDR to another also changes scale, as every dongle has its own
  noise floor. The RSSI (channel power) never had these problems.
  New (owxrx core/receiver/snr_meter.h): the peak is averaged within a
  visit (reset on a hop or gain change, first spectrum after it skipped)
  and searched around channel + AFC offset; the noise floor is the median
  of the window core only (+-0.77 MHz without DC, the part sondes are
  decoded in) and is LEARNED per segment and tuner gain (~2 min average);
  only sondes of the current segment are measured, otherwise the last value
  of the channel is kept. The table is stored per SDR in
  data/snr_calibration.json and handed back to owxrx at every start
  (--snr-floors; a stored row more than 6 dB off the first live value,
  e.g. after an antenna/LNA change, is learned anew). Calibration offsets
  per SDR and per sweep segment (--snr-offset, --snr-segment-offsets).
  Several SDRs: frames of the same sonde on two SDRs within 3 s give their
  SNR difference; after min_pairs frames the other SDRs are aligned to the
  reference SDR (auto_offset, max +-20 dB). Every 10 min the log shows
  'SNR calibration <SDR>: noise floor ...' per segment. New config block
  sdr.snr_calibration (enabled, learn_floor, smoothing, offset_db,
  auto_offset, reference, min_pairs, max_auto_db, devices: {serial:
  {offset_db, segments: {MHz: dB}}}); a device entry may also carry
  snr_offset_db / snr_segment_offsets. enabled: false = SNR as before
  (--snr-legacy). owxrx must be rebuilt (install.sh does it); status lines
  carry snr_floor and, every 20th, the table (snr_cal). Tests:
  owx_receiver_test 'SNR meter across sweep visits',
  testscripts/test_snr_calibration.py.
- .027 RX statistics show the whole history again. Report: a gateway
  with 970 sonde logfiles since 2026-08-01 showed only 2026-11-07..15 in
  the 7/14/30-day ranges. Cause: sondes were counted only from the
  'sonde_first_frame' events of ONE activity log (openwxsdr_<callsign>.log,
  the alphabetically last one); the sonde logfiles were read for the frame
  chart only, and only for serials that log knew. Sondes from before the
  activity log started (or logged under another callsign) were missing.
  New: all openwxsdr_*.log activity logs are merged, and every sonde
  logfile (<serial>-YYYYMMDD-HHMMSS.log) in the range without a first-frame
  event of that serial within 12 h is counted from the logfile itself
  (start time from the file name, type from the header folded to the base
  type, frequency/RSSI/SNR/sats/altitude from the first frame). Nothing is
  imported or rewritten: the per-file scan cache (data/logs/
  .rx_stats_cache.json) is extended and older cache entries are rescanned
  once, so the first statistics call after the update reads the logfiles
  of the range once (progress shown), later calls are cached. Activity
  events are kept 400 days in the cache (was 110). New ranges 6 months
  and 1 year. Result carries statistics.backfilled_sondes. Test:
  testscripts/test_rx_statistics.py.
- .028 Sonde popup + tiles. Sidebar tile (Extended view) shows the
  elevation with 2 decimals. Map popup: Frequency is the first row;
  heading and elevation (look angle from this gateway, 2 decimals) share
  one row 'Heading/Elev:'; PTU rows in the order Pressure, Temperature,
  Humidity (each shown when known); other rows unchanged. New last row
  'Burst timer: h:mm:ss' when the sonde sends one: owxrx RS41 decoder
  reads the burst/kill timer countdown from calibration row 0x32 (once
  per 51 frames, 0xFFFF = not active, as rs1729 'bt'), ages it by the
  frame number and sends 'burst_timer' in the frame JSON (owxrx
  2.0.16.028, rebuild needed); /api/sondes ages the last value by its
  reception time (dropped after 5 min). rs1729 'bt' (KA9Q/Airspy path)
  is shown the same way. M10/M20, DFM, RS92 and iMet send no known burst
  timer, so the row stays hidden for them. Tests: owx_rs41_test,
  testscripts/test_burst_timer.py.
- .029 Sidebar scrolling + sonde order. The System Statistics header with
  the Active/Total sondes and Total/Today's frames tiles stays on top
  when the sidebar scrolls (Frequencies and CPU/Memory scroll away); the
  Active Radiosondes header sticks right below those tiles while its list
  scrolls. When the end of the sonde tiles (active + inactive) is reached
  while scrolling down, the tiles shrink to one row (serial, frequency,
  ascent/descent rate, type), so System Health and SDR Devices come into
  view; scrolling up again (or wheel/swipe up when the sidebar no longer
  scrolls) expands them back to full size (animated). New sort button in
  the Active Radiosondes header: most recently received first (the green,
  actively decoding tiles on top) or the list order as before;
  remembered per browser (localStorage owxSondeSort). Web UI only.
- .030 Web UI keeps the gateway's state across a service restart. Report:
  after updating index.html and restarting openwxsdr.service the active
  sondes, their tracks and the frequencies were gone from the web UI
  (they lived in memory only). Now, at start, every sonde whose logfile
  (data/logs/<serial>-YYYYMMDD-HHMMSS.log, newest per serial) was written
  within webui.sonde_retention_time is reloaded in the background: full
  track, type/subtype, last values incl. PTU, frame times kept, so the
  retention cleanup removes it at the normal time; new frames append to
  the same logfile. A sonde received again before the reload finishes is
  left as it is. Total/today's frames, total sondes and the frequency set
  are saved to data/webui_state.json (every 15 s, on reset, at exit) and
  restored (today's frames only on the same UTC day); the reset button
  still clears everything. Switch off with webui.restore_on_start: false
  (default true). Test: testscripts/test_restart_restore.py.
- .031 Restored sondes had no vertical speed (tiles N/A, popup
  'undefined'), so every restored track ended with a balloon icon even
  for descending/landed sondes. Cause: the logfile reader split
  'Velocity H/V: 20.0/-5.3 m/s' at every '/', including the one in
  'm/s', so vel_v never parsed (old bug, also in the sonde-from-logs
  reader). Unit is stripped first now ('N/A' kept as none). Restored
  points also carry their frame number (was #0).
- .032 SIGINT report/summary: the OpenWX SDR logo (navbar style, inline
  radar icon, no external files) at the top left of the headline.
  'Frequencies used' gets a 'Received frequencies (MHz)' stacked bar chart
  below the table like the RX statistics (count per frequency; dark =
  flights first heard in the last 24 h of the report, light = earlier).
  'All flights' gets a radar chart below the table: centre = gateway,
  range rings (auto scale), every flight's track by azimuth/range,
  coloured by type, with its serial at the outer ring at the bearing of
  its last position (labels spread so they do not overlap, red =
  flagged). Tracks are read from the sonde logfiles for the report only
  (max 60 points per flight, not stored in tracks.json). Inline SVG,
  works offline and in print.
- .033 Network waterfall (mqtt.openwx.de): new opt-in
  openwx.mqtt.publish_spectrum (default false). Each finished minute of
  the band waterfall (spectrum_history) is published to
  OPENWXSDR/<callsign>/spectrum: 600 x 10 kHz (400-406 MHz), dB above the
  local noise floor as one byte per column (0 = not covered, v = 1 + 2*dB),
  base64, plus the sondes decoded in that minute, ~1 kB/min. Same scale
  for every SDR/gain, so the broker-side aggregator can merge all
  gateways (strongest per cell). Needs owxrx and
  detection.spectrum_history.enabled; MQTT enabled.
- .034 Dashboard sidebar: the sonde list switches to the compact one-row
  tiles as soon as the first tile starts to scroll under the sticky
  'Active Radiosondes' header while more tiles follow than fit in the
  window (before only when the end of the list came into view, so with
  many sondes 4-5 tiles scrolled out of sight first).
- .035 Dashboard sidebar (replaces the .034 rule): sonde tiles collapse
  one at a time. When the tiles do not all fit, each further scroll step
  down (with the 'Active Radiosondes' header pinned) collapses the next
  tile into its one-row view, pinned in a stack below the header, and the
  following full tiles move up; the last tile is never collapsed. With
  all but the last collapsed the sidebar scrolls on normally. Scrolling up
  expands them again one by one (at the very top: wheel / swipe up).
- .036 Fix .035: collapsed sonde tiles did not expand again when
  scrolling up if more statistics tiles sit above the sonde list (the
  scroll anchor was measured from the header's current position, which
  is only correct while it is pinned).
- .037 Dashboard band waterfall as the network waterfall: 'Colour range'
  slider (10-60 dB, saved in the browser; Save PNG and the daily PNG use
  the last value), layer select Spectrum + sondes / Spectrum / Sondes,
  right-click on a sonde -> 'Show track on map' (also new tab).
  Colours now dB above the noise floor for every SDR (Airspy, RTL-SDR,
  any gain; before only while sweeping), fixed scale -7 dB black .. range
  white, so all gateways look alike. spectrum_history.flatten: false
  keeps absolute dBFS.
- .038 Waterfall layer 'Sondes': each sonde in the colour of its signal
  level (strongest column over its bandwidth in that minute, same scale
  and slider as the spectrum; grey = no spectrum line), like the network
  waterfall. Map page /?sonde=SERIAL (right-click 'Show track on map',
  sonde tile 'Show on map'): the track never appeared because the
  loading dialog was created before it existed in the page, which
  stopped the script (also the live updates); now after page load.
  Logfile lookup also finds 'TYPE-SERIAL-...' names.

## 2.0.15
- Graw PS-15 dropsonde (DFM protocol), SondeHub type PS-15.

## 2.0.1-2.0.14
- Band sweep, Airspy on owxrx, one sonde per SDR, 10 kHz raster,
  overload guards, install.sh flags, fixes.

## 2.0.0 OpenWXSDR2
- New owxrx receiver, all sondes in parallel (owx_engine.py).
