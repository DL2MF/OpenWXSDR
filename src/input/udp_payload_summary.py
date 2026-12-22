"""
# =============================================================================
#  OpenWX -- Open Weather Radiosonde Telemetry System
# =============================================================================
#
#  File   : udp_payload_summary.py
#  Author : M.F. Guenther, DL2MF - DL2MF@darc.de
#  License: GNU General Public License v2.0 (GPL-2.0)
#
# -----------------------------------------------------------------------------
#  Description
# -----------------------------------------------------------------------------
#
#  UDP input for telemetry from other receivers (2.0.18.008).
#
#  Listens for the "PAYLOAD_SUMMARY" JSON datagrams that radiosonde_auto_rx
#  (autorx/ozimux.py, station.cfg payload_summary_*; default broadcast port
#  55673) and other Horus/Chasemapper-compatible receivers send, and turns
#  each into a SondeTelemetry marked external=True. The app then handles it
#  like a decoded frame (map, logfiles, statistics) but does not pass it to
#  SondeHub / MQTT / HTTP / UDP output unless input.udp_payload_summary.forward
#  says so (the sending receiver uploads it already).
#
#  Packet (auto_rx):  type "PAYLOAD_SUMMARY", station, callsign (sonde id,
#  e.g. S1234567, DFM-19012345, M10-xxx, IMET-xxxxxxxx), latitude,
#  longitude, altitude, speed (km/h, -1 = none), heading (-1 = none),
#  time (HH:MM:SS), comment, model, freq ("401.500 MHz"), temp (-273 =
#  none), frame, datetime (ISO); optional bt, humidity, pressure, sats,
#  batt, snr, fest, f_centre, ppm, subtype, sdr_device_idx, vel_v, vel_h, aux.
#
# =============================================================================
"""

import ipaddress
import json
import logging
import socket
import threading
import time
from datetime import datetime, timedelta, timezone
from typing import Callable, Optional

from ..decoders.models import SondeTelemetry, SondePosition, SondeVelocity, SondeEnvironment, parse_iso_utc

DEFAULT_PORT = 55673          # auto_rx station.cfg default (our output.udp sends to 55672)

# auto_rx id prefixes -> our serial (DFM 8 digits, M10/M20 'xxx-x-xxxxx',
# iMet 8 hex digits as owx_engine.imet_serial, RS41/RS92 as sent).
_ID_PREFIXES = ('DFM-', 'M10-', 'M20-', 'IMET-', 'IMET5-', 'LMS6-', 'MRZ-', 'IMS100-',
                'RS11G-', 'MTS01-', 'WXR-', 'WXR301-', 'MEISEI-')

_MODEL_MAP = {'IMET': 'IMET', 'IMET4': 'IMET', 'IMET-4': 'IMET', 'IMET1': 'IMET', 'IMET-1': 'IMET'}


def _num(value, missing=None) -> Optional[float]:
    """float(value), None for absent / non-numeric / the auto_rx 'no value' marker."""
    try:
        v = float(value)
    except (TypeError, ValueError):
        return None
    if v != v or (missing is not None and v <= missing):   # NaN or marker
        return None
    return v


def _parse_freq_hz(value) -> float:
    """'401.500 MHz', 401.5 (MHz) or 401500000 (Hz) -> Hz; 0.0 when unknown."""
    if value is None:
        return 0.0
    text = str(value).strip().split()[0] if str(value).strip() else ''
    v = _num(text)
    if not v or v <= 0:
        return 0.0
    return v * 1e6 if v < 10_000 else v


def _parse_time(pkt: dict):
    """(naive UTC datetime, sonde_time). 'datetime' first, then 'time'
    (HH:MM:SS, nearest day), else the receiver clock (sonde_time False)."""
    now = datetime.utcnow()
    # 2.0.18.009: fractions of a second kept (any number of digits, also on
    # Python 3.10); 'time' HH:MM:SS[.fff] keeps its fraction too.
    raw = pkt.get('datetime')
    if raw:
        dt = parse_iso_utc(raw)
        if dt is not None:
            return dt, True
    raw = pkt.get('time')
    if raw:
        try:
            txt = str(raw).strip()
            hms, _, frac = txt.partition('.')
            t = datetime.strptime(hms[:8], '%H:%M:%S').time()
            if frac[:6].isdigit():
                t = t.replace(microsecond=int(frac[:6].ljust(6, '0')))
            dt = datetime.combine(now.date(), t)
            if dt - now > timedelta(hours=12):
                dt -= timedelta(days=1)
            elif now - dt > timedelta(hours=12):
                dt += timedelta(days=1)
            return dt, True
        except ValueError:
            pass
    return now, False


def normalise_id(callsign: str) -> str:
    serial = str(callsign or '').strip()
    up = serial.upper()
    for prefix in _ID_PREFIXES:
        if up.startswith(prefix):
            return serial[len(prefix):]
    return serial


def parse_payload_summary(pkt: dict, source: str = '') -> Optional[SondeTelemetry]:
    """One PAYLOAD_SUMMARY dict -> SondeTelemetry (external=True), or None
    when it is not a usable radiosonde position."""
    if not isinstance(pkt, dict) or str(pkt.get('type', '')).upper() != 'PAYLOAD_SUMMARY':
        return None
    if pkt.get('software_name'):        # our own output.udp format: never loop it back
        return None
    model = str(pkt.get('model') or '').strip()
    serial = normalise_id(pkt.get('callsign'))
    if not model or not serial:
        return None                     # not a radiosonde (e.g. a Horus payload or the chase car)
    lat, lon = _num(pkt.get('latitude')), _num(pkt.get('longitude'))
    if lat is None or lon is None or not (-90 <= lat <= 90 and -180 <= lon <= 180) \
            or (lat == 0.0 and lon == 0.0):
        return None
    alt = _num(pkt.get('altitude')) or 0.0

    sonde_type = _MODEL_MAP.get(model.upper(), model.upper())
    if sonde_type.startswith('DFM'):
        sonde_type = 'DFM'
    subtype = str(pkt.get('subtype') or '').strip() or None
    if sonde_type == 'IMET' and not subtype:
        subtype = 'iMet-4'
    if subtype and subtype.upper() == sonde_type:
        subtype = None

    when, sonde_time = _parse_time(pkt)

    vel_h = _num(pkt.get('vel_h'))
    if vel_h is None:
        speed_kmh = _num(pkt.get('speed'), missing=-0.5)
        vel_h = speed_kmh / 3.6 if speed_kmh is not None else None
    heading = _num(pkt.get('heading'), missing=-0.5)
    vel_v = _num(pkt.get('vel_v'))
    velocity = None
    if vel_h is not None or vel_v is not None:
        velocity = SondeVelocity(horizontal_speed=vel_h or 0.0, vertical_speed=vel_v or 0.0,
                                 heading=heading or 0.0)

    temp = _num(pkt.get('temp'), missing=-273.0)
    hum = _num(pkt.get('humidity'), missing=-0.5)
    pres = _num(pkt.get('pressure'), missing=-0.5)
    environment = None
    if temp is not None or hum is not None or pres is not None:
        environment = SondeEnvironment(temperature=temp, humidity=hum, pressure=pres)

    bt = _num(pkt.get('bt'))
    sats = _num(pkt.get('sats'))
    station = str(pkt.get('station') or '').strip()
    try:
        frame = int(pkt.get('frame') or 0)
    except (TypeError, ValueError):
        frame = 0

    return SondeTelemetry(
        sonde_type=sonde_type,
        serial=serial,
        frame_number=frame,
        subtype=subtype,
        satellites=int(sats) if sats is not None else None,
        position=SondePosition(latitude=lat, longitude=lon, altitude=alt, datetime=when),
        velocity=velocity,
        environment=environment,
        frequency=_parse_freq_hz(pkt.get('freq')),
        snr=_num(pkt.get('snr')) or 0.0,
        battery=_num(pkt.get('batt')),
        burst_timer=int(bt) if bt is not None and 0 <= bt < 65535 else None,
        sonde_time=sonde_time,
        receiver_device=f"UDP {station or source or 'external'}",
        decoder_name='udp_payload_summary',
        external=True,
        external_source=f"{station}@{source}" if station and source else (station or source or None),
    )


class UdpPayloadSummaryInput:
    """Listener thread for input.udp_payload_summary."""

    def __init__(self, config: dict, on_telemetry: Callable[[SondeTelemetry], None],
                 is_local: Optional[Callable[[str], bool]] = None):
        self.logger = logging.getLogger('UdpPayloadSummary')
        cfg = ((config.get('input') or {}).get('udp_payload_summary') or {})
        self.enabled = bool(cfg.get('enabled', False))
        self.host = str(cfg.get('host', '0.0.0.0') or '0.0.0.0')
        self.port = int(cfg.get('port', DEFAULT_PORT) or DEFAULT_PORT)
        self.skip_if_local_s = float(cfg.get('skip_if_local_s', 60) or 0)
        self.stations = {str(s).strip() for s in (cfg.get('stations') or []) if str(s).strip()}
        self.ignore_stations = {str(s).strip() for s in (cfg.get('ignore_stations') or []) if str(s).strip()}
        self.allowed = []
        for item in (cfg.get('allowed_sources') or []):
            try:
                self.allowed.append(ipaddress.ip_network(str(item).strip(), strict=False))
            except ValueError:
                self.logger.warning(f"input.udp_payload_summary.allowed_sources: '{item}' is not an IP or network")
        fwd = cfg.get('forward') or {}
        self.forward = {k: bool(fwd.get(k, False)) for k in ('sondehub', 'mqtt', 'http', 'udp')}
        self._on_telemetry = on_telemetry
        self._is_local = is_local
        self._sock: Optional[socket.socket] = None
        self._thread: Optional[threading.Thread] = None
        self._stop = threading.Event()
        self._seen = {}                 # (serial, frame) -> monotonic, duplicates from several senders
        self.stats = {'packets': 0, 'accepted': 0, 'ignored': 0, 'skipped_local': 0,
                      'duplicates': 0, 'refused_source': 0, 'bad_json': 0}

        out = ((config.get('output') or {}).get('udp') or {})
        if self.enabled and out.get('enabled') and int(out.get('port') or 0) == self.port:
            self.logger.warning(
                f"output.udp sends to port {self.port}, the port input.udp_payload_summary listens on. "
                "Our own output is not in PAYLOAD_SUMMARY format and is ignored, but use another port.")

    def start(self) -> bool:
        if not self.enabled:
            return False
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            # Share the port with Chasemapper / another listener on this host.
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            if hasattr(socket, 'SO_REUSEPORT'):
                try:
                    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
                except OSError:
                    pass
            s.bind((self.host, self.port))
            s.settimeout(1.0)
        except OSError as e:
            self.logger.error(f"UDP payload summary input: cannot listen on {self.host}:{self.port}: {e}")
            self.enabled = False
            return False
        self._sock = s
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, name='udp-payload-summary', daemon=True)
        self._thread.start()
        fw = ', '.join(k for k, v in self.forward.items() if v) or 'none'
        self.logger.info(f"UDP payload summary input listening on {self.host}:{self.port} "
                         f"(forward to: {fw})")
        return True

    def close(self):
        self._stop.set()
        if self._sock:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None
        if self._thread and self._thread is not threading.current_thread():
            self._thread.join(timeout=2.0)
        self._thread = None

    def _source_allowed(self, ip: str) -> bool:
        if not self.allowed:
            return True
        try:
            addr = ipaddress.ip_address(ip)
        except ValueError:
            return False
        return any(addr in net for net in self.allowed)

    def _run(self):
        while not self._stop.is_set():
            sock = self._sock
            if sock is None:
                break
            try:
                data, addr = sock.recvfrom(65535)
            except socket.timeout:
                continue
            except OSError:
                if self._stop.is_set():
                    break
                time.sleep(0.5)
                continue
            try:
                self.handle_datagram(data, addr[0])
            except Exception as e:
                self.logger.error(f"UDP payload summary: {e}", exc_info=True)

    def handle_datagram(self, data: bytes, source_ip: str) -> Optional[SondeTelemetry]:
        """Parse, filter and hand one datagram on; returns the telemetry passed on."""
        self.stats['packets'] += 1
        if not self._source_allowed(source_ip):
            self.stats['refused_source'] += 1
            return None
        try:
            pkt = json.loads(data.decode('utf-8', errors='replace'))
        except ValueError:
            self.stats['bad_json'] += 1
            return None
        station = str(pkt.get('station') or '').strip() if isinstance(pkt, dict) else ''
        if (self.stations and station not in self.stations) or station in self.ignore_stations:
            self.stats['ignored'] += 1
            return None
        telemetry = parse_payload_summary(pkt, source_ip)
        if telemetry is None:
            self.stats['ignored'] += 1
            return None
        if self.skip_if_local_s > 0 and self._is_local and self._is_local(telemetry.serial):
            self.stats['skipped_local'] += 1
            return None
        now = time.monotonic()
        key = (telemetry.serial, telemetry.frame_number)
        if telemetry.frame_number and now - self._seen.get(key, -1e9) < 60:
            self.stats['duplicates'] += 1
            return None
        self._seen[key] = now
        if len(self._seen) > 5000:
            self._seen = {k: t for k, t in self._seen.items() if now - t < 60}
        self.stats['accepted'] += 1
        self._on_telemetry(telemetry)
        return telemetry
