"""
# =============================================================================
#  OpenWX -- Open Weather Radiosonde Telemetry System
# =============================================================================
#
#  File   : openwxsdr_app.py
#  Author : M.F. Guenther, DL2MF - DL2MF@darc.de
#  License: GNU General Public License v2.0 (GPL-2.0)
#
#  This program is free software; you can redistribute it and/or modify
#  it under the terms of the GNU General Public License as published by
#  the Free Software Foundation; version 2 of the License.
#
#  This program is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
#  GNU General Public License for more details.
#
#  You should have received a copy of the GNU General Public License
#  along with this program. If not, see <https://www.gnu.org/licenses/>.
#
# -----------------------------------------------------------------------------
#  Description
# -----------------------------------------------------------------------------
#
#  Main application entry point and top-level orchestrator for OpenWX.
#
#  The OpenWXSDR class initializes, wires together, and manages the lifecycle
#  of all subsystems based on the active SDR backend type configured in
#  config.yaml. Supported backends: rtlsdr, airspy, ka9q.
#
#  Component lifecycle:
#    initialize() -> start() -> _main_loop() -> stop()
#
#  Subsystems managed:
#    SDR backends    : OwxEngineManager (RTL-SDR and Airspy, owxrx), AirspyReceiver
#                      (Airspy decode_mode legacy), KA9QReceiver
#    Decoder backend : owxrx; rs1729 for KA9Q and Airspy legacy
#    Output plugins  : UDPOutput, MQTTOutput, HttpOutput,
#                      SondeHubOutput / SondeHubQueueOutput
#    Web interface   : WebUI (Flask + Leaflet map)
#
# =============================================================================
"""

import logging
import os
import signal
import sys
import threading
import time
from datetime import datetime, timezone
from typing import Optional, TYPE_CHECKING

# A full disk must not turn every log line into a multi-line traceback
# ('--- Logging error ---'); the record is still printed to the console.
logging.raiseExceptions = False


class FrequencyRepository:
    """Per-session log of radiosonde band activity → logs/sdrfreq_<ts>.log.

    Two row types (per the "Both" design):
      * detected  — a sonde-like peak the scanner found (freq/SNR, no serial)
      * confirmed — a decode produced real telemetry (freq/type/serial/SNR/RSSI)
    Deduped so the file stays compact: one 'detected' row per 10 kHz channel and
    one 'confirmed' row per sonde serial per session. The web UI reads the file
    back (glob newest sdrfreq_*.log) to show the repository modal.
    """

    HEADER = "datetime_utc,event,frequency_mhz,type,serial,snr_db,rssi_dbm,alt_m,device\n"

    def __init__(self, logdir: str = "logs"):
        self.logger = logging.getLogger("FreqRepo")
        self._logdir = logdir
        self._lock = threading.Lock()
        self._path: Optional[str] = None
        self._detected_keys = set()       # 10 kHz channel buckets
        self._confirmed_serials = set()
        self._filename = f"sdrfreq_{datetime.now().strftime('%Y%m%d_%H%M%S')}.log"

    @staticmethod
    def _key(freq_hz: float) -> int:
        return round(freq_hz / 10_000.0)   # 10 kHz channel bucket

    def _row(self, event, freq_hz, sonde_type="", serial="", snr=None, rssi=None, alt=None, device=""):
        def num(v, spec):
            try:
                return spec.format(v) if (v is not None and v != 0.0) else ""
            except Exception:
                return ""
        dt = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        return (f"{dt},{event},{freq_hz/1e6:.3f},{sonde_type or ''},{serial or ''},"
                f"{num(snr, '{:.1f}')},{num(rssi, '{:.1f}')},{num(alt, '{:.0f}')},{device or ''}\n")

    def _append(self, line: str):
        try:
            with self._lock:
                if self._path is None:
                    os.makedirs(self._logdir, exist_ok=True)
                    self._path = os.path.join(self._logdir, self._filename)
                    with open(self._path, "a", encoding="utf-8") as f:
                        f.write("# OpenWXSDR frequency repository (session)\n")
                        f.write(self.HEADER)
                with open(self._path, "a", encoding="utf-8") as f:
                    f.write(line)
        except Exception as e:
            self.logger.debug(f"freq repo write failed: {e}")

    def record_detected(self, freq_hz: float, snr=None, device=""):
        k = self._key(freq_hz)
        with self._lock:
            if k in self._detected_keys:
                return
            self._detected_keys.add(k)
        self._append(self._row("detected", freq_hz, snr=snr, device=device))
        self.logger.info(f"Freq repo: detected {freq_hz/1e6:.3f} MHz")

    def record_confirmed(self, telemetry):
        serial = getattr(telemetry, "serial", "") or ""
        if not serial:
            return
        with self._lock:
            if serial in self._confirmed_serials:
                return
            self._confirmed_serials.add(serial)
        alt = telemetry.position.altitude if getattr(telemetry, "position", None) else None
        self._append(self._row(
            "confirmed", telemetry.frequency, sonde_type=telemetry.sonde_type, serial=serial,
            snr=getattr(telemetry, "snr", None), rssi=getattr(telemetry, "rssi", None),
            alt=alt, device=getattr(telemetry, "receiver_device", "") or ""))
        self.logger.info(
            f"Freq repo: confirmed {telemetry.sonde_type} {serial} @ "
            f"{telemetry.frequency/1e6:.3f} MHz")

from .sdr.ka9q_receiver import KA9QReceiver
from .sdr.owx_engine import OwxEngineManager
from .decoders.models import SondeTelemetry, SondePosition, SondeVelocity, SondeEnvironment, parse_iso_utc
from .output.udp_output import UDPOutput
from .output.mqtt_output import MQTTOutput
from .output.http_output import HttpOutput
from .output.sondehub_output import SondeHubOutput
from .output.sondehub_queue import SondeHubQueueOutput
from .output.channel_status import ChannelStatusOutput
from .input.udp_payload_summary import UdpPayloadSummaryInput
from .telemetry.telemetry import InstallPing
from .webui.web_server import WebUI

if TYPE_CHECKING:
    from .sdr.airspy_receiver import AirspyReceiver


class OpenWXSDR:
    """Main application coordinator"""
    
    def __init__(self, config: dict):
        self.config = config
        self.logger = logging.getLogger('OpenWXSDR')
        self.running = False
        
        # Components
        self.ka9q_receiver: Optional[KA9QReceiver] = None
        self.device_manager: Optional[OwxEngineManager] = None
        self.airspy_receiver: Optional['AirspyReceiver'] = None
        self.udp_output: Optional[UDPOutput] = None
        self.mqtt_output: Optional[MQTTOutput] = None
        self.http_output: Optional[HttpOutput] = None
        self.sondehub_output: Optional[object] = None
        self.channel_status_output: Optional[ChannelStatusOutput] = None
        # 2.0.18.008: auto_rx PAYLOAD_SUMMARY telemetry from other receivers
        self.udp_input: Optional[UdpPayloadSummaryInput] = None
        self._local_last_seen = {}      # serial -> monotonic of the last frame we decoded ourselves
        self.webui: Optional[WebUI] = None
        self.install_ping: Optional[InstallPing] = None

        # Per-session repository of detected + confirmed radiosonde frequencies
        # (logs/sdrfreq_<ts>.log). Populated by the scanner (detected) and the
        # telemetry handlers (confirmed); read back by the web UI modal.
        self.frequency_repository = FrequencyRepository()
        # Per-sonde plausibility filter (config 'plausibility:'), shared with the web UI.
        from .analysis.plausibility import get_filter
        self.plausibility = get_filter(config)
        self._stop_event = threading.Event()

        # Setup signal handlers (only possible on the main thread; on Android
        # the gateway runs in a thread of the app and is stopped by the app)
        if threading.current_thread() is threading.main_thread():
            signal.signal(signal.SIGINT, self._signal_handler)
            signal.signal(signal.SIGTERM, self._signal_handler)
            if hasattr(signal, 'SIGBREAK'):   # Windows: Ctrl+Break / console close
                signal.signal(signal.SIGBREAK, self._signal_handler)
    
    def initialize(self) -> bool:
        """Initialize all components"""
        self.logger.info("Initializing OpenWXSDR...")
        
        try:
            # UDP list of active channels (output.channel_status), used by owx_engine
            self.logger.info("Initializing channel status output...")
            self.channel_status_output = ChannelStatusOutput(self.config)

            # RS92 GPS broadcast-ephemeris downloader (opt-in via
            # rs92.ephemeris_download). Fetches the current GPS-day RINEX file
            # into data/rs92 in the background so rs92mod can use it (-e).
            from .sdr.ephemeris import configure as _configure_rs92_ephemeris
            self.rs92_ephemeris = _configure_rs92_ephemeris(self.config)
            if self.rs92_ephemeris.enabled:
                self.logger.info(
                    "RS92 ephemeris download ENABLED — fetching current GPS-day "
                    f"file into {self.rs92_ephemeris.out_dir} (url: "
                    f"{self.rs92_ephemeris.url_template}) ...")
                self.rs92_ephemeris.start_background_refresh()
            else:
                # Logged so a mis-nested config is obvious. Must be nested YAML:
                #   rs92:
                #     ephemeris_download: true
                # NOT a dotted key 'rs92.ephemeris_download: true'.
                self.logger.info(
                    "RS92 ephemeris download disabled "
                    f"(config has rs92 section: {'rs92' in self.config})")

            # Initialize SDR
            sdr_type = self.config['sdr']['type']
            
            if sdr_type == 'rtlsdr':
                # owxrx: every sonde in each dongle's 2.4 MHz window, decoded in parallel
                self.logger.info("Initializing RTL-SDR receiver (owxrx)...")
                self.device_manager = OwxEngineManager(
                    self.config, self._handle_telemetry, self.channel_status_output,
                    frequency_repository=self.frequency_repository
                )
                if not self.device_manager.initialize():
                    self.logger.error("Failed to initialize RTL-SDR receiver (owxrx)")
                    if not self._ui_without_sdr():
                        return False
                    self.device_manager = None
            
            elif sdr_type == 'ka9q' and os.name == 'nt':
                self.logger.error("sdr.type 'ka9q' is not supported on Windows: use 'rtlsdr' or 'airspy'")
                if not self._ui_without_sdr():
                    return False

            elif sdr_type == 'ka9q':
                self.logger.info("Initializing KA9Q receiver...")
                self.ka9q_receiver = KA9QReceiver(self.config, self._handle_ka9q_telemetry)
                if not self.ka9q_receiver.initialize():
                    self.logger.error("Failed to initialize KA9Q receiver")
                    return False
            
            elif sdr_type == 'airspy' and self._airspy_mode() == 'owxrx':
                # owxrx: every sonde in the Airspy's 6/10 MHz window, decoded in parallel
                self.logger.info("Initializing Airspy receiver (owxrx)...")
                self.device_manager = OwxEngineManager(
                    self.config, self._handle_telemetry, self.channel_status_output,
                    frequency_repository=self.frequency_repository
                )
                if not self.device_manager.initialize():
                    self.logger.error("Failed to initialize Airspy receiver (owxrx)")
                    if not self._ui_without_sdr():
                        return False
                    self.device_manager = None

            elif sdr_type == 'airspy':
                self.logger.info("Initializing Airspy receiver...")
                try:
                    from .sdr.airspy_receiver import AirspyReceiver
                except Exception as e:
                    self.logger.error(f"Failed to import AirspyReceiver: {e}", exc_info=True)
                    return False
                self.airspy_receiver = AirspyReceiver(
                    self.config, self._handle_telemetry
                )
                if not self.airspy_receiver.initialize():
                    self.logger.error("Failed to initialize Airspy receiver")
                    return False

            elif sdr_type == 'flux242':
                self.logger.error("sdr.type 'flux242' was removed in 2.0.16: use 'rtlsdr' (owxrx decodes "
                                  "every sonde in the window in parallel)")
                return False

            else:
                self.logger.error(f"Unknown SDR type: {sdr_type}")
                return False
            
            # Initialize output
            self.logger.info("Initializing UDP output...")
            self.udp_output = UDPOutput(self.config)

            # Initialize MQTT output (optional, enabled via openwx.mqtt.enabled)
            self.logger.info("Initializing MQTT output...")
            self.mqtt_output = MQTTOutput(self.config)
            # Network waterfall: finished spectrum_history minutes to the broker (opt-in)
            hist = getattr(self.device_manager, 'spectrum_history', None) if self.device_manager else None
            if self.mqtt_output.publish_spectrum_enabled:
                if hist is not None and hist.enabled:
                    mo = self.mqtt_output
                    hist.on_line = lambda t, row, markers, _h=hist: mo.publish_spectrum(t, row, markers, _h)
                    self.logger.info("MQTT: publishing 1 spectrum line/min to "
                                     f"OPENWXSDR/{mo._gateway_id}/spectrum")
                else:
                    self.logger.warning("openwx.mqtt.publish_spectrum needs the owxrx receiver "
                                        "and detection.spectrum_history.enabled")

            # Initialize HTTP output (optional, enabled via openwx.http.enabled)
            self.logger.info("Initializing HTTP output...")
            self.http_output = HttpOutput(self.config)

            # Initialize SondeHub output (optional, enabled via sondehub.enabled)
            self.logger.info("Initializing SondeHub output...")
            sondehub_cfg = self.config.get('sondehub', {})
            if bool(sondehub_cfg.get('queue_mode', False)):
                self.logger.info("SondeHub uploader mode: queue")
                self.sondehub_output = SondeHubQueueOutput(self.config)
            else:
                self.logger.info("SondeHub uploader mode: direct")
                self.sondehub_output = SondeHubOutput(self.config)
            
            # Anonymous, opt-out install counter (see telemetry.py docstring
            # for exactly what is/isn't sent — no callsign/location/credentials)
            self.logger.info("Initializing anonymous install counter...")
            self.install_ping = InstallPing(self.config)

            # UDP input: PAYLOAD_SUMMARY packets from other receivers (opt-in)
            self.udp_input = UdpPayloadSummaryInput(self.config, self._handle_telemetry,
                                                    is_local=self._received_locally)

            # Initialize web UI
            self.logger.info("Initializing web UI...")
            self.webui = WebUI(self.config)
            
            # Set component references for health monitoring
            if self.webui:
                self.webui.set_components(
                    decoder_manager=(
                        self.airspy_receiver or
                        self.device_manager or
                        self.ka9q_receiver
                    ),
                    ka9q_receiver=self.ka9q_receiver,
                    mqtt_output=self.mqtt_output,
                    sondehub_output=self.sondehub_output
                )
            
            self.logger.info("Initialization complete!")
            return True
            
        except Exception as e:
            self.logger.error(f"Initialization failed: {e}", exc_info=True)
            return False
    
    def _ui_without_sdr(self) -> bool:
        """Windows desktop app: keep the web UI (config editor, logs) running
        when owxrx/the SDR cannot start, so the station can be set up from the
        AppUI; 'Restart receiver' tries again. On the Pi the service still
        exits and systemd restarts it."""
        from .host_os import IS_WINDOWS
        if IS_WINDOWS:
            self.logger.error("No receiver running - the web UI stays available. Check the SDR / "
                              "WinUSB driver (Zadig) and sdr settings, then restart the receiver.")
            return True
        return False

    def start(self):
        """Start all components, then idle in the main loop until stop()."""
        self.logger.info("Starting OpenWXSDR...")
        self.running = True

        try:
            if self.webui:
                self.webui.start()

            # Anonymous install ping (no-op if telemetry.enabled: false)
            if self.install_ping:
                self.install_ping.start()

            sdr_type = self.config['sdr']['type']
            if self.device_manager:             # owxrx: RTL-SDR, Airspy decode_mode owxrx
                self.device_manager.start()
            elif self.ka9q_receiver:
                self.ka9q_receiver.start_receiving()
            elif self.airspy_receiver:          # Airspy decode_mode legacy
                self.airspy_receiver.start()

            if self.udp_input and self.udp_input.enabled:
                self.udp_input.start()

            self.logger.info("OpenWXSDR started successfully!")
            self.logger.info(f"Web UI available at http://localhost:{self.config['webui']['port']}")
            try:
                from . import __version__
                from .event_log import get_event_log
                get_event_log(self.config).service_started(__version__, sdr_type)
            except Exception as e:
                self.logger.debug(f'Event log: {e}')
            try:
                # Unidentified sonde detection mode: analyse each flight when it goes silent.
                from .analysis.service import get_analysis
                from .event_log import get_event_log
                analysis = get_analysis(self.config)
                get_event_log(self.config).on_sonde_silent = analysis.track_ended
            except Exception as e:
                self.logger.warning(f'Analysis: {e}')

            self._main_loop()

        except Exception as e:
            self.logger.error(f"Error during operation: {e}", exc_info=True)
            self.stop()

    def _main_loop(self):
        """The receivers run in their own threads; this only keeps the process alive."""
        while self.running:
            self._stop_event.wait(1.0)

    def stop(self):
        """Stop all components"""
        self.logger.info("Stopping OpenWXSDR...")
        was_running = self.running
        self.running = False
        self._stop_event.set()
        if was_running:
            try:
                from .event_log import get_event_log
                get_event_log(self.config).service_stopped()
            except Exception:
                pass

        # Stop components in reverse order
        if self.install_ping:
            self.install_ping.stop()

        if getattr(self, 'rs92_ephemeris', None) is not None:
            self.rs92_ephemeris.stop()

        if self.udp_input:
            self.udp_input.close()

        if self.device_manager:
            self.device_manager.stop()

        if self.ka9q_receiver:
            self.ka9q_receiver.stop_receiving()
            self.ka9q_receiver.close()

        if self.airspy_receiver:
            self.airspy_receiver.stop()

        for out in (self.udp_output, self.mqtt_output, self.http_output, self.sondehub_output,
                    self.channel_status_output):
            if out:
                out.close()

        # Last: the web UI (Android restarts the gateway in-process and needs
        # the port free; on Linux/Windows the process exits right after).
        if self.webui:
            self.webui.stop()

        self.logger.info("OpenWXSDR stopped")

    def _airspy_mode(self) -> str:
        """sdr.airspy.decode_mode: 'owxrx' or 'legacy' ('channelizer' was removed
        in 2.0.16 and now runs on owxrx)."""
        mode = str((self.config['sdr'].get('airspy', {}) or {}).get('decode_mode', 'legacy')).strip().lower()
        if mode == 'channelizer':
            self.logger.warning("sdr.airspy.decode_mode 'channelizer' was removed in 2.0.16: using 'owxrx'")
            return 'owxrx'
        return mode

    @staticmethod
    def _format_telemetry_log(telemetry) -> str:
        """One-line telemetry summary. Optional fields (T/P/H, SNR, RSSI) print
        N/A when the sonde/receiver supplied no real value — never a fabricated
        default. Temperature 0 °C is a real value (only None → N/A); SNR/RSSI of
        None or exactly 0.0 (the unset default) → N/A."""
        def env(v, spec):
            return spec.format(v) if v is not None else "N/A"
        def sig(v, spec):
            return spec.format(v) if (v is not None and v != 0.0) else "N/A"

        pos = telemetry.position
        pos_str = ""
        if pos:
            pos_str = (f"{pos.latitude:.5f} {pos.longitude:.5f} "
                       f"{pos.altitude:.0f}m ")
        vel_str = ""
        if telemetry.velocity:
            vel_str = f"Vv:{telemetry.velocity.vertical_speed:+.1f}m/s "

        e = telemetry.environment
        temp = e.temperature if e else None
        hum = e.humidity if e else None
        pres = e.pressure if e else None
        return (
            f"{telemetry.sonde_type} {telemetry.serial} "
            f"{telemetry.frequency/1e6:.3f}MHz "
            f"#{telemetry.frame_number} "
            f"{pos_str}{vel_str}"
            f"T:{env(temp, '{:.1f}C')} P:{env(pres, '{:.1f}hPa')} H:{env(hum, '{:.0f}%')} "
            f"SNR:{sig(telemetry.snr, '{:.1f}dB')} RSSI:{sig(telemetry.rssi, '{:.1f}dBm')}"
        )

    def _handle_telemetry(self, telemetry: SondeTelemetry):
        """Decoded telemetry from any receiver: log, frequency repository, web UI, outputs."""
        try:
            self.logger.debug(f"[TELEMETRY] Received: serial={telemetry.serial}, type={telemetry.sonde_type}")
            self.logger.info(self._format_telemetry_log(telemetry))

            # Plausibility: a frame that passed the CRC can still carry nonsense
            # (DFM17 at 34 906 992 m, 300 km position jumps). Such frames go
            # nowhere: no log, map, statistics, MQTT/UDP/HTTP or SondeHub.
            why = self.plausibility.check_telemetry(telemetry)
            if why:
                # A new M10/M20 serial waiting for its second frame is normal.
                log = self.logger.debug if 'not confirmed yet' in why else self.logger.warning
                log(f"Implausible frame dropped: {telemetry.sonde_type} {telemetry.serial} "
                    f"#{telemetry.frame_number}: {why}")
                return

            external = bool(getattr(telemetry, 'external', False))
            if external:
                # Another receiver's frame (input.udp_payload_summary): map, logfile
                # and statistics; outputs only where its 'forward' allows (the
                # sender uploads it already). Not a frequency our SDRs confirmed.
                fwd = self.udp_input.forward if self.udp_input else {}
            else:
                fwd = None
                self._local_last_seen[telemetry.serial] = time.monotonic()
                # Frequency repository: mark this frequency confirmed (once per serial)
                self.frequency_repository.record_confirmed(telemetry)

            def _out(name):
                return fwd is None or bool(fwd.get(name))

            # Send to web UI
            if self.webui:
                self.webui.add_telemetry(telemetry)
            
            # Send to OpenWX via UDP
            if self.udp_output and _out('udp'):
                self.udp_output.send_telemetry(telemetry)

            # Publish via MQTT
            if self.mqtt_output and _out('mqtt'):
                self.mqtt_output.send_telemetry(telemetry)

            # Upload via HTTP
            if self.http_output and _out('http'):
                self.http_output.send_telemetry(telemetry)

            # Upload to SondeHub
            if not _out('sondehub'):
                self.logger.debug(f"[TELEMETRY] {telemetry.serial} from {telemetry.external_source}: "
                                  "external frame, not uploaded to SondeHub")
            elif self.sondehub_output:
                self.logger.debug(f"[TELEMETRY] Routing to SondeHub output for {telemetry.serial}")
                self.sondehub_output.send_telemetry(telemetry)
            else:
                self.logger.debug("[TELEMETRY] SondeHub output not initialized")
            
        except Exception as e:
            self.logger.error(f"Error handling telemetry: {e}", exc_info=True)
    
    def _received_locally(self, serial: str) -> bool:
        """True while our own receiver decoded this serial within
        input.udp_payload_summary.skip_if_local_s (external frames then skipped)."""
        t = self._local_last_seen.get(serial)
        window = self.udp_input.skip_if_local_s if self.udp_input else 0
        return t is not None and time.monotonic() - t < window

    def _handle_ka9q_telemetry(self, telemetry_dict: dict):
        """Handle decoded telemetry from the KA9Q receiver's fsk_demod→decoder
        pipeline. The rs1729 decoder JSON uses 'id' for the serial and carries
        no frequency (that comes from the RTP stream/SSRC and is injected by
        ka9q_receiver before this callback). Converted, then handled like owxrx frames."""
        try:
            serial = str(telemetry_dict.get('id') or telemetry_dict.get('serial') or 'UNKNOWN').strip()
            # Strip family prefixes the way the RTL path does
            for prefix in ('RS41-', 'M10-', 'M20-', 'DFM-', 'iMet-', 'IMET-', 'LMS6-', 'MRZ-'):
                if serial.startswith(prefix):
                    serial = serial[len(prefix):]
                    break
            if not serial or serial == 'UNKNOWN':
                return  # No usable serial → not a real telemetry frame

            # 2.0.18.009: the decoder's datetime with its fraction of a second
            # (any digit count, naive UTC); without one the receiver clock is
            # only for display and sonde_time=False keeps it off SondeHub.
            dt = parse_iso_utc(telemetry_dict.get('datetime'))
            sonde_time = dt is not None
            if dt is None:
                dt = datetime.utcnow()

            position = None
            lat = telemetry_dict.get('lat')
            lon = telemetry_dict.get('lon')
            alt = telemetry_dict.get('alt')
            if lat is not None and lon is not None:
                # Reject obviously invalid fixes (0,0 placeholder / out of range)
                if not (-90 <= lat <= 90 and -180 <= lon <= 180) or (lat == 0.0 and lon == 0.0):
                    return
                position = SondePosition(latitude=lat, longitude=lon,
                                         altitude=alt if alt is not None else 0, datetime=dt)

            velocity = None
            if telemetry_dict.get('vel_h') is not None:
                velocity = SondeVelocity(
                    horizontal_speed=telemetry_dict['vel_h'],
                    vertical_speed=telemetry_dict.get('vel_v', 0),
                    heading=telemetry_dict.get('heading', 0)
                )

            # PTU (temp/humidity/pressure) from the rs41mod --ptu2 JSON. Use
            # `is not None` (not truthiness): a genuine 0.0 °C temperature or
            # 0.0 % humidity is falsy and would otherwise be dropped.
            environment = None
            _temp = telemetry_dict.get('temp')
            _hum = telemetry_dict.get('humidity')
            _pres = telemetry_dict.get('pressure')
            if _temp is not None or _hum is not None or _pres is not None:
                environment = SondeEnvironment(
                    temperature=_temp,
                    humidity=_hum,
                    pressure=_pres
                )

            frequency_hz = float(telemetry_dict.get('frequency', 0.0))  # injected by ka9q_receiver (Hz)

            telemetry = SondeTelemetry(
                serial=serial,
                sonde_type=telemetry_dict.get('type', 'RS41'),
                frame_number=telemetry_dict.get('frame', 0),
                position=position,
                velocity=velocity,
                environment=environment,
                satellites=telemetry_dict.get('sats'),
                frequency=frequency_hz,
                rssi=telemetry_dict.get('rssi'),
                snr=telemetry_dict.get('snr'),
                ref_datetime=telemetry_dict.get('ref_datetime'),
                ref_position=telemetry_dict.get('ref_position'),
                sonde_time=sonde_time,
            )

            self._handle_telemetry(telemetry)

        except Exception as e:
            self.logger.error(f"Error handling KA9Q telemetry: {e}", exc_info=True)

    def _signal_handler(self, signum, frame):
        """Handle shutdown signals"""
        self.logger.info(f"Received signal {signum}, shutting down...")
        self.stop()
        from .host_os import requested_exit_code
        sys.exit(requested_exit_code())   # 0; Windows restart/stop requests use 75/76
