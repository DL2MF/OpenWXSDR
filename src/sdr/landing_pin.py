"""
Band sweep landing pin (2.0.17.001).

A sweeping SDR shares its time between the band segments, so a sonde coming
down near the station loses most of its last frames while the SDR looks at
the other segments. When a decoded sonde is below max_altitude_m and within
max_range_km of the station (and, by default, descending), its frequency is
pinned and the sweep is locked on its segment (owxrx stdin 'lock') until the
sonde has landed (altitude steady for landed_after_s), was lost (no frame for
lost_after_s) or max_pin_s has passed. Then the sweep resumes.

Config: detection.band_sweep.landing_pin
    enabled: true
    max_altitude_m: 3000
    max_range_km: 30
    descending_only: true
    landed_after_s: 180
    lost_after_s: 120
    max_pin_s: 3600

Needs the station position (station.lat / station.lon, not 0/0).
"""

import math
import time
from typing import Dict, List, Optional, Tuple

DEFAULTS = {
    'enabled': True,
    'max_altitude_m': 3000.0,
    'max_range_km': 30.0,
    'descending_only': True,
    'landed_after_s': 180.0,
    'lost_after_s': 120.0,
    'max_pin_s': 3600.0,
}

LANDED_ALT_SPREAD_M = 30.0     # altitude change within landed_after_s that still counts as landed
LANDED_MAX_VEL_V = 1.5         # m/s
DESCENT_MIN_MPS = 1.0          # 'descending': vertical speed below -1 m/s
RELEASED_MEMORY_S = 6 * 3600   # a released sonde is not pinned again for this long


def landing_pin_config(config: dict) -> dict:
    det = (config or {}).get('detection', {}) or {}
    sw = det.get('band_sweep', {}) or {}
    raw = sw.get('landing_pin', {}) if isinstance(sw, dict) else {}
    if not isinstance(raw, dict):
        raw = {'enabled': bool(raw)}
    out = dict(DEFAULTS)
    for k, v in raw.items():
        if k not in DEFAULTS or v is None:
            continue
        try:
            out[k] = bool(v) if isinstance(DEFAULTS[k], bool) else float(v)
        except (TypeError, ValueError):
            pass
    return out


def station_position(config: dict) -> Optional[Tuple[float, float]]:
    st = (config or {}).get('station', {}) or {}
    try:
        lat = float(st.get('lat', st.get('latitude', 0)) or 0)
        lon = float(st.get('lon', st.get('longitude', 0)) or 0)
    except (TypeError, ValueError):
        return None
    if (lat == 0.0 and lon == 0.0) or abs(lat) > 90 or abs(lon) > 180:
        return None
    return lat, lon


def distance_km(lat1, lon1, lat2, lon2) -> float:
    r = 6371.0088
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * r * math.asin(min(1.0, math.sqrt(a)))


class LandingPins:
    """Which sondes of one sweeping SDR are pinned for their landing."""

    def __init__(self, cfg: dict, station: Optional[Tuple[float, float]]):
        self.cfg = cfg
        self.station = station
        self.active: Dict[str, dict] = {}       # serial -> {'freq', 'type', 'since', 'last', 'track'}
        self.released: Dict[str, float] = {}    # serial -> time released

    @property
    def usable(self) -> bool:
        return bool(self.cfg.get('enabled')) and self.station is not None

    def frequencies(self) -> List[int]:
        return sorted({int(p['freq']) for p in self.active.values()})

    def on_frame(self, serial: str, sonde_type: str, freq_hz: int, lat, lon, alt, vel_v,
                 now: Optional[float] = None) -> Optional[str]:
        """A decoded frame. Returns 'pinned' when this frame starts a pin."""
        if not self.usable or not serial or not freq_hz:
            return None
        now = time.time() if now is None else now
        p = self.active.get(serial)
        if p is not None:
            p['last'] = now
            if alt is not None:
                p['track'].append((now, float(alt), None if vel_v is None else float(vel_v)))
                keep = now - self.cfg['landed_after_s'] - 5
                p['track'] = [x for x in p['track'] if x[0] >= keep]
            if abs(int(freq_hz) - p['freq']) > 3000:
                p['freq'] = int(freq_hz)
            return None
        if serial in self.released and now - self.released[serial] < RELEASED_MEMORY_S:
            return None
        if lat is None or lon is None or alt is None:
            return None
        if float(alt) > self.cfg['max_altitude_m']:
            return None
        if self.cfg['descending_only'] and (vel_v is None or float(vel_v) > -DESCENT_MIN_MPS):
            return None
        if distance_km(self.station[0], self.station[1], float(lat), float(lon)) > self.cfg['max_range_km']:
            return None
        self.active[serial] = {'freq': int(freq_hz), 'type': sonde_type, 'since': now, 'last': now,
                               'track': [(now, float(alt), None if vel_v is None else float(vel_v))]}
        return 'pinned'

    def _landed(self, p: dict, now: float) -> bool:
        window = self.cfg['landed_after_s']
        track = p['track']
        if not track or now - p['since'] < window or track[0][0] > now - window + 10:
            return False
        recent = [x for x in track if x[0] >= now - window]
        if len(recent) < 3:
            return False
        alts = [x[1] for x in recent]
        if max(alts) - min(alts) > LANDED_ALT_SPREAD_M:
            return False
        return all(x[2] is None or abs(x[2]) <= LANDED_MAX_VEL_V for x in recent)

    def tick(self, now: Optional[float] = None) -> List[Tuple[str, dict, str]]:
        """Release landed / lost / too long pins. Returns [(serial, pin, reason)]."""
        now = time.time() if now is None else now
        out = []
        for serial, p in list(self.active.items()):
            why = None
            if now - p['last'] > self.cfg['lost_after_s']:
                why = 'lost'
            elif self._landed(p, now):
                why = 'landed'
            elif self.cfg['max_pin_s'] > 0 and now - p['since'] > self.cfg['max_pin_s']:
                why = 'time limit'
            if why:
                self.active.pop(serial)
                self.released[serial] = now
                out.append((serial, p, why))
        for s in [s for s, t in self.released.items() if now - t > RELEASED_MEMORY_S]:
            self.released.pop(s)
        return out

    def clear(self) -> List[Tuple[str, dict, str]]:
        out = [(s, p, 'disabled') for s, p in self.active.items()]
        self.active.clear()
        return out
