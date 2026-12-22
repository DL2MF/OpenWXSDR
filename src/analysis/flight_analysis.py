#!/usr/bin/env python3
"""
OpenWXSDR2 - flight analysis (unidentified / dropsonde candidates)
==================================================================

Work package A: re-analyses decoded tracks, live (when a sonde goes silent)
and over the whole history (scripts/reanalyse_tracks.py). The live decoders
are not touched; this only reads the sonde logs data/logs/<serial>-*.log.

Four questions are answered separately for every flight, because a familiar
protocol does not prove a familiar deployment, and an unfamiliar flight
pattern does not make a new sonde model:

    is_sonde      'decoded' (valid telemetry) - this layer only sees decoded tracks
    variant       protocol family, subtype, notes (PS-15 pilotsonde, encrypted
                  RS41-SGM, DFM-17 = EL-18/KITsonde electronics)
    deployment    'balloon' | 'possible_dropsonde' | 'descent_only' | 'unknown'
    confirmation  'unconfirmed' | 'campaign_match' | 'confirmed' | 'rejected'

'possible_dropsonde' needs a high first reception with a sustained descent
and no ascent, PLUS at least one independent indicator (aircraft-like
motion, level flight before the descent, a group of such sondes, or a
documented release window from data/campaigns.yaml). A track first heard
while descending alone is 'descent_only': a balloon sonde often enters the
reception area only after burst.
"""

from __future__ import annotations

import math
import os
import re
from datetime import datetime, timezone
from typing import Dict, Iterable, List, Optional

from . import plausibility as plaus

# Defaults, overridable by detection.unidentified in config.yaml.
DEFAULTS = {
    'high_first_alt_m': 4000.0,     # first reception at or above: "high"
    'min_descent_m': 1000.0,        # sustained descent: at least this far down ...
    'min_descent_s': 120.0,         # ... over at least this long
    'min_ascent_m': 500.0,          # an observed ascent: at least this far up
    'aircraft_speed_mps': 90.0,     # horizontal speed only an aircraft reaches (jet streams stay below)
    'level_flight_speed_mps': 70.0, # level flight before release: |vel_v| < 3 m/s at this speed or more
    'group_window_s': 1200.0,       # sondes first heard within +-20 min ...
    'group_radius_km': 75.0,        # ... and within this distance form a group
    'flight_gap_s': 7200.0,         # a log is split into flights at silences longer than this
}

_FRAME = re.compile(r'^Frame\s+(\d+)\s+-\s+(\S+)')
_NUM = r'(-?\d+(?:\.\d+)?)'


def _parse_time(s: str) -> Optional[float]:
    s = s.strip().rstrip('Z')
    try:
        dt = datetime.fromisoformat(s)
    except ValueError:
        return None
    if dt.year < 2020:
        return None
    return dt.replace(tzinfo=timezone.utc).timestamp()


def _f(text: str) -> Optional[float]:
    m = re.search(_NUM, text)
    if not m:
        return None
    try:
        v = float(m.group(1))
    except ValueError:
        return None
    return v if math.isfinite(v) else None


def parse_sonde_log(path: str, plaus_cfg: Optional[dict] = None) -> dict:
    """One data/logs/<serial>-YYYYMMDD-HHMMSS.log (web_server.add_telemetry
    format) -> {'serial', 'type', 'receiver', 'file', 'points': [...]}.
    Implausible frames (plausibility.py) keep their time but lose position,
    altitude and velocity, so logs written before the live filter existed
    do not show 34 906 992 m altitudes or 300 km jumps."""
    name = os.path.basename(path)
    serial = name.rsplit('-', 2)[0] if name.count('-') >= 2 else name
    info = {'serial': serial, 'type': '', 'receiver': '', 'file': name, 'points': []}
    cur: Optional[dict] = None
    with open(path, 'r', encoding='utf-8', errors='ignore') as f:
        for raw in f:
            line = raw.strip()
            if not line:
                continue
            m = _FRAME.match(line)
            if m:
                t = _parse_time(m.group(2))
                cur = {'frame': int(m.group(1)), 't': t} if t is not None else None
                if cur is not None:
                    info['points'].append(cur)
                continue
            if line.startswith('Sonde:') and '(' in line and not info['type']:
                info['type'] = line.split('(', 1)[1].split(')', 1)[0].strip()
                continue
            if line.startswith('Receiver:') and not info['receiver']:
                info['receiver'] = line.split(':', 1)[1].strip()
                continue
            if cur is None or ':' not in line:
                continue
            key, val = line.split(':', 1)
            key = key.strip()
            if key == 'Type':
                cur['type'] = val.strip()
            elif key == 'Position':
                parts = val.split(',')
                if len(parts) == 2:
                    lat, lon = _f(parts[0]), _f(parts[1])
                    if lat is not None and lon is not None and not (lat == 0 and lon == 0):
                        cur['lat'], cur['lon'] = lat, lon
            elif key == 'Altitude':
                cur['alt'] = _f(val)
            elif key == 'Velocity H/V':
                hv = val.replace('m/s', '').split('/')
                if len(hv) == 2:
                    cur['vel_h'] = _f(hv[0])
                    cur['vel_v'] = _f(hv[1]) if 'N/A' not in hv[1] else None
            elif key == 'Frequency':
                cur['freq_mhz'] = _f(val)
            elif key == 'SNR':
                cur['snr'] = _f(val)
            elif key == 'Satellites':
                cur['sats'] = _f(val)
            elif key == 'Temperature':
                cur['temp'] = _f(val)
            elif key == 'Humidity':
                cur['humidity'] = _f(val)
            elif key == 'Pressure':
                cur['pressure'] = _f(val)
    info['points'].sort(key=lambda p: p['t'])
    info['points'] = plaus.clean_points(info['points'], cfg=plaus_cfg or plaus.config_of(None))
    return info


def split_flights(points: List[dict], gap_s: float) -> List[List[dict]]:
    flights: List[List[dict]] = []
    for p in points:
        if not flights or p['t'] - flights[-1][-1]['t'] > gap_s:
            flights.append([])
        flights[-1].append(p)
    return flights


def haversine_km(lat1, lon1, lat2, lon2) -> float:
    r = 6371.0
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dp, dl = p2 - p1, math.radians(lon2 - lon1)
    a = math.sin(dp / 2) ** 2 + math.cos(p1) * math.cos(p2) * math.sin(dl / 2) ** 2
    return 2 * r * math.asin(min(1.0, math.sqrt(a)))


def _median(vals: List[float]) -> Optional[float]:
    vals = sorted(v for v in vals if v is not None)
    if not vals:
        return None
    n = len(vals)
    return vals[n // 2] if n % 2 else (vals[n // 2 - 1] + vals[n // 2]) / 2


def _variant(family: str, subtypes: List[str], points: List[dict]) -> dict:
    sub = subtypes[-1] if subtypes else ''
    label = (sub or family).upper().replace('-', '')
    notes = []
    if 'PS15' in label:
        notes.append('Graw PS-15 pilotsonde (GNSS wind sonde, no PTU) - not a dropsonde model')
    if 'SGM' in label:
        notes.append('Vaisala RS41-SGM: position/PTU encrypted, status metadata only')
    if 'DFM17' in label:
        notes.append('DFM-17 electronics are also used in the KIT EL-18 (KITsonde) dropsonde')
    if 'RD41' in label:
        notes.append('Vaisala RD41 dropsonde')
    with_ptu = any(p.get('temp') is not None for p in points)
    return {'family': family, 'subtype': sub, 'subtypes': subtypes, 'ptu': with_ptu, 'notes': notes}


def analyse_flight(serial: str, family: str, points: List[dict], cfg: dict,
                   station: Optional[dict] = None, file: str = '') -> dict:
    """Features, indicators and the four separate answers for one flight."""
    pos = [p for p in points if p.get('alt') is not None]
    subtypes: List[str] = []
    for p in points:
        t = p.get('type')
        if t and (not subtypes or subtypes[-1] != t):
            subtypes.append(t)
    freqs = sorted({round(p['freq_mhz'], 3) for p in points if p.get('freq_mhz')})
    res = {
        'id': f"{serial}@{int(points[0]['t'])}",
        'serial': serial, 'file': file,
        'first_t': points[0]['t'], 'last_t': points[-1]['t'],
        'duration_s': round(points[-1]['t'] - points[0]['t'], 1),
        'frames': len(points), 'positions': len(pos),
        'implausible': sum(1 for p in points if p.get('implausible')),
        'freqs_mhz': freqs,
        'max_snr': max((p['snr'] for p in points if p.get('snr') is not None), default=None),
        'is_sonde': 'decoded',
        'variant': _variant(family, subtypes, points),
    }
    first = pos[0] if pos else None
    res.update({
        'first_alt': first['alt'] if first else None,
        'first_lat': first.get('lat') if first else None,
        'first_lon': first.get('lon') if first else None,
        'max_alt': max((p['alt'] for p in pos), default=None),
        'last_alt': pos[-1]['alt'] if pos else None,
        'last_lat': pos[-1].get('lat') if pos else None,
        'last_lon': pos[-1].get('lon') if pos else None,
    })
    if first and station and station.get('lat') is not None and first.get('lat') is not None:
        try:
            res['first_range_km'] = round(haversine_km(float(station['lat']), float(station['lon']),
                                                       first['lat'], first['lon']), 1)
        except (TypeError, ValueError):
            pass

    # Climb and descent from consecutive altitudes (gaps up to 2 min, sane rates).
    ascent_m = descent_m = 0.0
    descent_s = 0.0
    descent_rates: List[float] = []
    descent_start: Optional[int] = None
    for i in range(1, len(pos)):
        a, b = pos[i - 1], pos[i]
        dt = b['t'] - a['t']
        if dt <= 0 or dt > 120:
            continue
        rate = (b['alt'] - a['alt']) / dt
        if 0.5 <= rate <= 15:
            ascent_m += b['alt'] - a['alt']
        elif -90 <= rate <= -0.5:
            descent_m += a['alt'] - b['alt']
            descent_s += dt
            descent_rates.append(rate)
            if descent_start is None:
                descent_start = i - 1
    vv = [p.get('vel_v') for p in pos]
    res['ascent_m'] = round(ascent_m)
    res['descent_m'] = round(descent_m)
    res['ascent_observed'] = ascent_m >= cfg['min_ascent_m']
    res['sustained_descent'] = descent_m >= cfg['min_descent_m'] and descent_s >= cfg['min_descent_s']
    res['descent_rate_mps'] = round(_median(descent_rates), 1) if descent_rates else None
    early = [v for p, v in zip(pos, vv) if v is not None and p['t'] - pos[0]['t'] <= 120]
    res['first_vel_v'] = round(_median(early), 1) if early else None
    low = [p.get('vel_v') for p in pos if p.get('vel_v') is not None and p['alt'] < 1500]
    res['low_descent_rate_mps'] = round(_median([v for v in low if v < 0]), 1) if any(v < 0 for v in low) else None

    # Horizontal motion before the descent (aircraft-like speeds, level flight).
    before = pos[:descent_start + 1] if descent_start is not None else pos
    hs = [p.get('vel_h') for p in pos if p.get('vel_h') is not None]
    res['max_vel_h'] = round(max(hs), 1) if hs else None
    hb = [p.get('vel_h') for p in before if p.get('vel_h') is not None]
    res['vel_h_before_descent'] = round(_median(hb), 1) if hb else None
    fast = [p for p in pos if (p.get('vel_h') or 0) >= cfg['aircraft_speed_mps'] and p['alt'] > 1000]
    level = [p for p in before if p.get('vel_v') is not None and abs(p['vel_v']) < 3
             and (p.get('vel_h') or 0) >= cfg['level_flight_speed_mps'] and p['alt'] > 2000]

    ind: Dict[str, str] = {}
    high_first = first is not None and first['alt'] >= cfg['high_first_alt_m']
    first_desc = res['first_vel_v'] is not None and res['first_vel_v'] < -2
    if high_first:
        ind['high_first_alt'] = f"first heard at {first['alt']:.0f} m"
    descent_only = res['sustained_descent'] and not res['ascent_observed']
    if descent_only and high_first and (first_desc or descent_start in (0, 1)):
        ind['descent_without_ascent'] = (f"descent {descent_m:.0f} m, no ascent seen"
                                         + (f", {res['descent_rate_mps']} m/s" if res['descent_rate_mps'] else ''))
    if len(fast) >= 3:
        ind['aircraft_like_motion'] = f"{len(fast)} frames at >= {cfg['aircraft_speed_mps']:.0f} m/s (max {res['max_vel_h']} m/s)"
    if len(level) >= 3 and descent_start is not None:
        ind['level_flight_before_descent'] = f"{len(level)} frames level at >= {cfg['level_flight_speed_mps']:.0f} m/s"
    res['indicators'] = ind
    res['group'] = []
    res['campaign'] = None
    res['confirmation'] = 'unconfirmed'
    classify(res)
    return res


WEIGHTS = {'descent_without_ascent': 2, 'aircraft_like_motion': 3, 'level_flight_before_descent': 3,
           'group_descent': 2, 'campaign_match': 3}


def classify(res: dict):
    """Deployment class + confidence from the indicators (re-run after the
    group and campaign steps)."""
    ind = res['indicators']
    score = sum(WEIGHTS.get(k, 0) for k in ind)
    extra = [k for k in ind if k in ('aircraft_like_motion', 'level_flight_before_descent',
                                     'group_descent', 'campaign_match')]
    if 'descent_without_ascent' in ind and extra:
        dep = 'possible_dropsonde'
    elif ('aircraft_like_motion' in ind or 'level_flight_before_descent' in ind) and 'high_first_alt' in ind \
            and not res['ascent_observed']:
        dep = 'possible_dropsonde'
    elif res['ascent_observed']:
        dep = 'balloon'
    elif 'descent_without_ascent' in ind:
        dep = 'descent_only'
    else:
        dep = 'unknown'
    res['deployment'] = dep
    res['score'] = score
    if dep == 'possible_dropsonde':
        res['confidence'] = 'high' if score >= 6 or ('campaign_match' in ind and len(extra) >= 2) else 'medium'
    elif dep == 'descent_only':
        res['confidence'] = 'low'
    else:
        res['confidence'] = None
    if res.get('confirmation') in (None, 'unconfirmed', 'campaign_match'):
        res['confirmation'] = 'campaign_match' if 'campaign_match' in ind else 'unconfirmed'
    v = res['variant']
    res['flagged'] = dep in ('possible_dropsonde', 'descent_only') or bool(v['notes'] and any(
        k in (v['subtype'] or '').upper().replace('-', '') for k in ('PS15', 'SGM', 'RD41')))


def find_groups(results: List[dict], cfg: dict):
    """Descent-only / dropsonde-like flights first heard close together in
    time and space: several sondes released together (KITsonde containers)."""
    cand = [r for r in results if 'descent_without_ascent' in r['indicators'] and r.get('first_lat') is not None]
    for r in cand:
        mates = []
        for o in cand:
            if o is r or o['serial'] == r['serial']:
                continue
            if abs(o['first_t'] - r['first_t']) > cfg['group_window_s']:
                continue
            if haversine_km(r['first_lat'], r['first_lon'], o['first_lat'], o['first_lon']) > cfg['group_radius_km']:
                continue
            mates.append(o['serial'])
        r['group'] = sorted(set(mates))
        if mates:
            r['indicators']['group_descent'] = f"{len(mates) + 1} descent-only sondes together: {', '.join(r['group'][:5])}"
        else:
            r['indicators'].pop('group_descent', None)
        classify(r)


def _ts(v) -> Optional[float]:
    if v is None:
        return None
    if isinstance(v, (int, float)):
        return float(v)
    if isinstance(v, datetime):
        return (v if v.tzinfo else v.replace(tzinfo=timezone.utc)).timestamp()
    return _parse_time(str(v))


def match_campaigns(results: List[dict], campaigns: List[dict]):
    """data/campaigns.yaml: documented release windows/areas; serials listed
    there are confirmed."""
    for r in results:
        r['campaign'] = None
        r['indicators'].pop('campaign_match', None)
        for c in campaigns or []:
            serials = {str(s) for s in (c.get('serials') or [])}
            if r['serial'] in serials:
                r['campaign'] = c.get('name')
                r['confirmation'] = 'confirmed'
                break
            start, end = _ts(c.get('start')), _ts(c.get('end'))
            if start is None or end is None or r['last_t'] < start or r['first_t'] > end:
                continue
            lat, lon, rad = c.get('lat'), c.get('lon'), c.get('radius_km')
            if lat is not None and lon is not None and rad and r.get('first_lat') is not None:
                if haversine_km(float(lat), float(lon), r['first_lat'], r['first_lon']) > float(rad):
                    continue
            r['campaign'] = c.get('name')
            r['indicators']['campaign_match'] = f"in release window '{c.get('name')}'"
            break
        classify(r)


def analyse_log(path: str, cfg: dict, station: Optional[dict] = None) -> List[dict]:
    info = parse_sonde_log(path, cfg.get('plausibility'))
    family = info['type'] or ''
    out = []
    for flight in split_flights(info['points'], cfg['flight_gap_s']):
        if flight:
            out.append(analyse_flight(info['serial'], family, flight, cfg, station, info['file']))
    return out


def analyse_logs(paths: Iterable[str], cfg: dict, station: Optional[dict] = None,
                 campaigns: Optional[List[dict]] = None) -> List[dict]:
    results: List[dict] = []
    for p in paths:
        try:
            results.extend(analyse_log(p, cfg, station))
        except OSError:
            continue
    find_groups(results, cfg)
    match_campaigns(results, campaigns or [])
    results.sort(key=lambda r: r['first_t'])
    return results


def config_of(config: dict) -> dict:
    cfg = dict(DEFAULTS)
    user = ((config or {}).get('detection', {}) or {}).get('unidentified', {}) or {}
    for k in DEFAULTS:
        if user.get(k) is not None:
            try:
                cfg[k] = float(user[k])
            except (TypeError, ValueError):
                pass
    cfg['plausibility'] = plaus.config_of(config)
    return cfg
