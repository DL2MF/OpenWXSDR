#!/usr/bin/env python3
"""
OpenWXSDR2 - per-sonde plausibility filter for decoded frames
=============================================================

A frame can pass the decoder's CRC and still carry nonsense (a DFM17 at
34 906 992 m, positions hundreds of km away). Such frames must not reach the
logs, the map, the statistics or any upload. Every frame is checked against

  absolute limits   altitude min_alt_m .. max_alt_m (default -500 .. 50 000 m),
                    lat/lon in range and not 0/0, |vel_h| <= max_speed_mps,
                    |vel_v| <= max_vspeed_mps

  the last accepted frame of the same serial (dt = seconds between them):
                    horizontal distance <= speed  * factor * dt + tol_h_m
                    altitude change     <= ascent * factor * dt + tol_v_m
                    speed  = max(|vel_h| of both frames, min_speed_mps)
                    ascent = max(|vel_v| of both frames, min_ascent_mps)
                    (velocity unknown -> fallback_speed_mps / fallback_ascent_mps)

A rejected frame never becomes the reference. If the reference itself was a
bad (but in-range) frame, the real track would be rejected forever: after
`reanchor_frames` consecutive rejected frames that agree with each other the
newest one is accepted and becomes the new reference.

Used live (openwxsdr_app._handle_telemetry, before logs/web UI/outputs) and
when old logs are read (flight_analysis.parse_sonde_log, web UI log charts),
so tracks recorded before this filter existed are cleaned when shown.
"""

from __future__ import annotations

import math
import re
import threading
import time
from typing import Dict, Iterable, List, Optional

DEFAULTS = {
    'enabled': True,
    'max_alt_m': 50000.0,        # no radiosonde balloon gets higher
    'min_alt_m': -500.0,         # below the lowest land surface
    'max_speed_mps': 200.0,      # horizontal (jet stream ~100 m/s, dropsonde after release)
    'max_vspeed_mps': 200.0,     # vertical (free fall right after burst stays far below)
    'factor': 2.0,               # allowed = speed/ascent * factor * dt
    'min_speed_mps': 10.0,       # floor for the horizontal speed used
    'min_ascent_mps': 8.0,       # floor for the vertical speed used
    'fallback_speed_mps': 100.0,  # speed used when no velocity is known
    'fallback_ascent_mps': 60.0,  # vertical speed used when unknown
    'tol_h_m': 500.0,            # GPS scatter / timing tolerance, horizontal
    'tol_v_m': 150.0,            # ... vertical
    'reanchor_frames': 3,        # consistent rejected frames that replace the reference
    'reset_s': 6 * 3600.0,       # forget a serial's reference after this silence
}


# 2.0.17.001: M10/M20 serial as printed on the sonde (AAB-C-DDDDD, year digit,
# month 01-12). A frame with any other serial is a damaged decode.
M10_SERIAL = re.compile(r'^[0-9](0[1-9]|1[0-2])-[0-9]-[0-9]{5}$')
ID_CONFIRM_FRAMES = 2       # frames of a new M10/M20 serial before it is accepted
ID_CONFIRM_WINDOW_S = 60.0  # ... within this time


def m10_serial_valid(serial: str) -> bool:
    return bool(M10_SERIAL.match(str(serial or '').strip()))


def config_of(config: Optional[dict]) -> dict:
    """Defaults merged with config.yaml 'plausibility:' (top level or under detection:)."""
    cfg = dict(DEFAULTS)
    if config:
        user = config.get('plausibility')
        if not isinstance(user, dict):
            user = ((config.get('detection') or {}).get('plausibility') or {})
        for k, v in (user or {}).items():
            if k in cfg and v is not None:
                try:
                    cfg[k] = bool(v) if k == 'enabled' else float(v)
                except (TypeError, ValueError):
                    pass
    cfg['reanchor_frames'] = max(1, int(cfg['reanchor_frames']))
    return cfg


def _num(v) -> Optional[float]:
    try:
        f = float(v)
    except (TypeError, ValueError):
        return None
    return f if math.isfinite(f) else None


def _dist_m(lat1, lon1, lat2, lon2) -> float:
    r = 6371000.0
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * r * math.asin(min(1.0, math.sqrt(max(0.0, a))))


def make_point(t, lat=None, lon=None, alt=None, vel_h=None, vel_v=None) -> dict:
    p = {'t': _num(t), 'lat': _num(lat), 'lon': _num(lon), 'alt': _num(alt),
         'vel_h': _num(vel_h), 'vel_v': _num(vel_v)}
    if p['lat'] is not None and p['lon'] is not None and p['lat'] == 0 and p['lon'] == 0:
        p['lat'] = p['lon'] = None      # "no fix" marker of some decoders, not a position
    return p


class TrackCheck:
    """Plausibility state of one sonde track."""

    def __init__(self, cfg: Optional[dict] = None):
        self.cfg = cfg or dict(DEFAULTS)
        self.ref: Optional[dict] = None        # last accepted frame
        self.cand: List[dict] = []             # consecutive rejected, self-consistent frames
        self.rejected = 0

    def absolute(self, p: dict) -> Optional[str]:
        c = self.cfg
        alt = p.get('alt')
        if alt is not None and not (c['min_alt_m'] <= alt <= c['max_alt_m']):
            return f"altitude {alt:.0f} m outside {c['min_alt_m']:.0f}..{c['max_alt_m']:.0f} m"
        lat, lon = p.get('lat'), p.get('lon')
        if lat is not None and lon is not None and not (-90 <= lat <= 90 and -180 <= lon <= 180):
            return f"position {lat:.4f},{lon:.4f} out of range"
        if p.get('vel_h') is not None and abs(p['vel_h']) > c['max_speed_mps']:
            return f"horizontal speed {p['vel_h']:.0f} m/s > {c['max_speed_mps']:.0f} m/s"
        if p.get('vel_v') is not None and abs(p['vel_v']) > c['max_vspeed_mps']:
            return f"vertical speed {p['vel_v']:.0f} m/s > {c['max_vspeed_mps']:.0f} m/s"
        return None

    def relative(self, ref: dict, p: dict) -> Optional[str]:
        c = self.cfg
        if ref.get('t') is None or p.get('t') is None:
            return None
        dt = max(1.0, abs(p['t'] - ref['t']))
        f = c['factor']
        if None not in (ref.get('lat'), ref.get('lon'), p.get('lat'), p.get('lon')):
            vh = [abs(v) for v in (ref.get('vel_h'), p.get('vel_h')) if v is not None]
            speed = max(max(vh), c['min_speed_mps']) if vh else c['fallback_speed_mps']
            d = _dist_m(ref['lat'], ref['lon'], p['lat'], p['lon'])
            allowed = speed * f * dt + c['tol_h_m']
            if d > allowed:
                return (f"position jump {d/1000:.1f} km in {dt:.0f} s "
                        f"(max {allowed/1000:.1f} km at {speed:.0f} m/s)")
        if ref.get('alt') is not None and p.get('alt') is not None:
            vv = [abs(v) for v in (ref.get('vel_v'), p.get('vel_v')) if v is not None]
            ascent = max(max(vv), c['min_ascent_mps']) if vv else c['fallback_ascent_mps']
            dz = abs(p['alt'] - ref['alt'])
            allowed = ascent * f * dt + c['tol_v_m']
            if dz > allowed:
                return (f"altitude jump {dz:.0f} m in {dt:.0f} s "
                        f"(max {allowed:.0f} m at {ascent:.0f} m/s)")
        return None

    def check(self, p: dict) -> Optional[str]:
        """None = plausible (and taken as the new reference), else the reason."""
        if p.get('alt') is None and (p.get('lat') is None or p.get('lon') is None):
            return None                         # nothing to judge (no fix)
        why = self.absolute(p)
        if why:
            self.rejected += 1
            return why                          # never a reference, keeps the candidate run
        if self.ref is not None and p.get('t') is not None and self.ref.get('t') is not None \
                and p['t'] - self.ref['t'] > self.cfg['reset_s']:
            self.ref = None
        if self.ref is None:
            self._accept(p)
            return None
        why = self.relative(self.ref, p)
        if why is None:
            self._accept(p)
            return None
        # Rejected against the reference: maybe the reference was the bad one.
        if self.cand and self.relative(self.cand[-1], p) is None:
            self.cand.append(p)
        else:
            self.cand = [p]
        if len(self.cand) >= self.cfg['reanchor_frames']:
            self._accept(p)
            return None
        self.rejected += 1
        return why

    def _accept(self, p: dict):
        self.ref = p
        self.cand = []


class PlausibilityFilter:
    """Live filter: one TrackCheck per serial, thread safe."""

    def __init__(self, config: Optional[dict] = None):
        self.cfg = config_of(config)
        self.enabled = bool(self.cfg['enabled'])
        self._tracks: Dict[str, TrackCheck] = {}
        self._lock = threading.Lock()
        self.rejected_total = 0
        self.last_reject: Dict[str, dict] = {}
        self._id_seen: Dict[str, list] = {}       # unconfirmed M10/M20 serial -> [first t, n, last t]
        self._id_confirmed: Dict[str, float] = {}  # serial -> last frame time

    def check_identity(self, sonde_type: str, serial: str, decoder: str = '',
                       now: Optional[float] = None) -> Optional[str]:
        """M10/M20 serial: printed form, and (unless owxrx already confirmed
        it) seen in ID_CONFIRM_FRAMES frames within ID_CONFIRM_WINDOW_S. An
        invalid serial must never reach OpenWX or SondeHub (2.0.17.001)."""
        t = str(sonde_type or '').upper()
        if not (t.startswith('M10') or t.startswith('M20')):
            return None
        if not m10_serial_valid(serial):
            return f'invalid {t[:3]} serial {serial!r}'
        if decoder == 'owxrx':
            return None             # owxrx 2.0.17.001+ confirms before it reports
        now = time.time() if now is None else now
        with self._lock:
            if serial in self._id_confirmed:
                self._id_confirmed[serial] = now
                return None
            seen = self._id_seen.get(serial)
            if seen is None or now - seen[0] > ID_CONFIRM_WINDOW_S:
                self._id_seen[serial] = [now, 1, now]
            else:
                seen[1] += 1
                seen[2] = now
                if seen[1] >= ID_CONFIRM_FRAMES:
                    self._id_seen.pop(serial, None)
                    self._id_confirmed[serial] = now
                    return None
            # Keep the tables small.
            for s in [s for s, v in self._id_seen.items() if now - v[2] > ID_CONFIRM_WINDOW_S]:
                self._id_seen.pop(s)
            for s in [s for s, v in self._id_confirmed.items() if now - v > self.cfg['reset_s']]:
                self._id_confirmed.pop(s)
        return f'{t[:3]} serial {serial} not confirmed yet'

    def check(self, serial: str, p: dict) -> Optional[str]:
        if not self.enabled or not serial:
            return None
        with self._lock:
            tc = self._tracks.get(serial)
            if tc is None:
                tc = self._tracks[serial] = TrackCheck(self.cfg)
            why = tc.check(p)
            if why:
                self.rejected_total += 1
                self.last_reject[serial] = {'time': time.time(), 'reason': why,
                                            'count': tc.rejected}
            return why

    def check_telemetry(self, telemetry) -> Optional[str]:
        """SondeTelemetry (decoders.models) -> None or reason. Time = reception time."""
        if self.enabled:
            why = self.check_identity(getattr(telemetry, 'sonde_type', ''), getattr(telemetry, 'serial', ''),
                                      getattr(telemetry, 'decoder_name', '') or '')
            if why:
                return why
        pos = getattr(telemetry, 'position', None)
        vel = getattr(telemetry, 'velocity', None)
        ts = getattr(telemetry, 'timestamp', None)
        try:
            t = ts.timestamp() if hasattr(ts, 'timestamp') else float(ts)
        except (TypeError, ValueError, OSError, OverflowError):
            t = time.time()
        p = make_point(t,
                       pos.latitude if pos else None, pos.longitude if pos else None,
                       pos.altitude if pos else None,
                       vel.horizontal_speed if vel else None, vel.vertical_speed if vel else None)
        return self.check(getattr(telemetry, 'serial', '') or '', p)

    def stats(self) -> dict:
        with self._lock:
            return {'rejected_total': self.rejected_total,
                    'per_serial': {s: dict(v) for s, v in self.last_reject.items()}}


_FILTER: Optional[PlausibilityFilter] = None


def reset_filter() -> None:
    """Forget the filter (Android: gateway restart in the same process)."""
    global _FILTER
    _FILTER = None


def get_filter(config: Optional[dict] = None) -> PlausibilityFilter:
    global _FILTER
    if _FILTER is None:
        _FILTER = PlausibilityFilter(config)
    return _FILTER


def clean_points(points: Iterable[dict], config: Optional[dict] = None, cfg: Optional[dict] = None,
                 t_key: str = 't', drop: bool = False) -> List[dict]:
    """Filter a recorded track (time-sorted dicts with lat/lon/alt/vel_h/vel_v).

    Rejected frames lose their position, altitude and velocity (drop=False, so
    frame counts and PTU stay) or are removed (drop=True). Each kept-but-cleared
    point gets 'implausible': <reason>."""
    cfg = cfg or config_of(config)
    pts = list(points)
    if not cfg['enabled']:
        return pts
    tc = TrackCheck(cfg)
    out: List[dict] = []
    for pt in pts:
        t = pt.get(t_key)
        if t is not None and not isinstance(t, (int, float)):
            t = _iso_ts(t)
        why = tc.check(make_point(t, pt.get('lat'), pt.get('lon'), pt.get('alt'),
                                  pt.get('vel_h'), pt.get('vel_v')))
        if why is None:
            out.append(pt)
        elif not drop:
            for k in ('lat', 'lon', 'alt', 'vel_h', 'vel_v', 'heading'):
                pt.pop(k, None)
            pt['implausible'] = why
            out.append(pt)
    return out


def _iso_ts(s) -> Optional[float]:
    from datetime import datetime, timezone
    try:
        d = datetime.fromisoformat(str(s).strip().replace('Z', '+00:00'))
    except ValueError:
        return None
    if d.tzinfo is None:
        d = d.replace(tzinfo=timezone.utc)
    return d.timestamp()
