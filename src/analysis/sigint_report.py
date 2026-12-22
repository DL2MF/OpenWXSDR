#!/usr/bin/env python3
"""
OpenWXSDR2 - Signal Intelligence RX report (2.0.16.019)
=======================================================

A self-contained HTML report over one reception interval (24 h, 48 h, 72 h
or one week):

- overview of the time range, key figures
- number and types of all radiosondes received (from data/logs)
- table of the frequencies used (decoded sondes + unexplained signals)
- the latest 24 h band waterfall (spectrum_history), embedded as PNG
- a written summary of the interval: identified, unidentified and special
  candidates. The text is composed locally from the measured facts with
  varying wording, sentence order and emphasis, so two reports never read
  the same (no cloud service, no LLM needed)
- an outlook: observation settings worth trying in the next interval

Config (config.yaml, under webui: like sigint_enable, or top level):

    sigint_report: true            # automatic reports on/off (manual 'Generate now' always works)
    sigint_report_interval: 24     # 24 | 48 | 72 | weekly

Automatic reports end on a UTC midnight (weekly: Monday 00:00 UTC) and are
written a few minutes later. Files: data/reports/sigint_report_<end>_<interval>.html
plus a .json with the figures (used for the comparison with the previous report).
"""

from __future__ import annotations

import base64
import glob
import html
import json
import logging
import math
import os
import random
import re
import threading
import time
from collections import Counter, defaultdict
from datetime import datetime, timedelta, timezone
from typing import Callable, Dict, List, Optional, Tuple

from . import flight_analysis as fa

# Windows: OPENWXSDR_HOME (%ProgramData%\OpenWXSDR); Pi: the source tree
APP_ROOT = os.environ.get('OPENWXSDR_HOME') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
WEEK_H = 168
SETTLE_S = 180            # wait after the boundary so the last waterfall minute is on disk
NAME_RE = re.compile(r'sigint_(report|summary)_\d{8}-\d{4}Z_[\w]+\.(html|json)')


# --- config ---------------------------------------------------------------------------

def _lookup(config: dict, *keys):
    cfg = config or {}
    web = cfg.get('webui', {}) or {}
    for src in (cfg, web):
        for k in keys:
            if k in src:
                return src[k]
    return None


def _truthy(v) -> bool:
    if isinstance(v, str):
        return v.strip().lower() in ('1', 'true', 'yes', 'on')
    return bool(v)


def parse_interval(v) -> int:
    """24 / 48 / 72 / 'weekly' (also '168', '7d', '1w', '24h') -> hours."""
    if v is None:
        return 24
    s = str(v).strip().lower().replace(' ', '')
    if s in ('weekly', 'week', '1w', 'w', '7d', '168', '168h'):
        return WEEK_H
    m = re.fullmatch(r'(\d+)(h|d)?', s)
    if m:
        h = int(m.group(1)) * (24 if m.group(2) == 'd' else 1)
        if h in (24, 48, 72, WEEK_H):
            return h
        if h > 0:
            # Round to the nearest supported interval.
            return min((24, 48, 72, WEEK_H), key=lambda x: abs(x - h))
    return 24


def interval_label(hours: int) -> str:
    return 'weekly' if hours == WEEK_H else f'{hours}h'


def report_config(config: dict) -> dict:
    return {
        'enabled': _truthy(_lookup(config, 'sigint_report', 'signint_report') or False),
        'hours': parse_interval(_lookup(config, 'sigint_report_interval', 'signint_report_interval')),
        # 2.0.16.024: roll-up over a longer period - weekly (Saturday 00:00 UTC, the
        # night from Friday to Saturday, 2.0.16.025) for 24/48/72 h reports, monthly (1st of
        # the next month 00:00 UTC) for weekly reports.
        'summary': _truthy(_lookup(config, 'sigint_report_summary', 'signint_report_summary') or False),
    }


def summary_period(hours: int) -> str:
    return 'month' if hours == WEEK_H else 'week'


def summary_boundary(period: str, now: float) -> float:
    """Latest summary end <= now: Saturday 00:00 UTC or the 1st of the month 00:00 UTC."""
    d = datetime.fromtimestamp(int(now), tz=timezone.utc)
    if period == 'month':
        return datetime(d.year, d.month, 1, tzinfo=timezone.utc).timestamp()
    day0 = datetime(d.year, d.month, d.day, tzinfo=timezone.utc)
    back = (day0.weekday() - 5) % 7          # Monday 0 ... Saturday 5 -> days since Saturday
    return (day0 - timedelta(days=back)).timestamp()


def summary_start(period: str, end: float) -> float:
    if period == 'month':
        d = datetime.fromtimestamp(int(end), tz=timezone.utc) - timedelta(days=1)
        return datetime(d.year, d.month, 1, tzinfo=timezone.utc).timestamp()
    return end - 7 * 86400


def _abs(p: str) -> str:
    return p if os.path.isabs(p) else os.path.join(APP_ROOT, p)


def _utc(ts: float, fmt: str = '%Y-%m-%d %H:%M') -> str:
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime(fmt)


# --- data collection --------------------------------------------------------------------

def _log_start(name: str) -> Optional[float]:
    m = re.search(r'-(\d{8})-(\d{6})\.log$', name)
    if not m:
        return None
    try:
        # File names use the gateway's local time; allow a day of slack.
        return datetime.strptime(m.group(1) + m.group(2), '%Y%m%d%H%M%S').replace(tzinfo=timezone.utc).timestamp()
    except ValueError:
        return None


def collect_flights(log_dir: str, start: float, end: float, cfg: dict, station: dict,
                    campaigns: List[dict], confirmations: Dict[str, dict]) -> List[dict]:
    paths = []
    for p in glob.glob(os.path.join(log_dir, '*.log')):
        name = os.path.basename(p)
        if name.startswith('openwxsdr_') or name.count('-') < 2:
            continue
        try:
            if os.path.getmtime(p) < start:
                continue
        except OSError:
            continue
        t0 = _log_start(name)
        if t0 is not None and t0 > end + 86400:
            continue
        paths.append(p)
    flights = fa.analyse_logs(sorted(paths), cfg, station, campaigns)
    out = []
    for r in flights:
        if r['last_t'] < start or r['first_t'] > end:
            continue
        c = confirmations.get(r['id']) or confirmations.get(r['serial'])
        if c:
            r['confirmation'] = c.get('status', r['confirmation'])
            r['note'] = c.get('note', '')
        if station and station.get('lat') is not None and r.get('last_lat') is not None:
            try:
                r['last_range_km'] = round(fa.haversine_km(float(station['lat']), float(station['lon']),
                                                           r['last_lat'], r['last_lon']), 1)
            except (TypeError, ValueError):
                pass
        rng = [x for x in (r.get('first_range_km'), r.get('last_range_km')) if x is not None]
        r['max_range_km'] = max(rng) if rng else None
        out.append(r)
    out.sort(key=lambda r: r['first_t'])
    _attach_tracks(out, log_dir, cfg)
    return out


def _attach_tracks(flights: List[dict], log_dir: str, cfg: dict, max_points: int = 60):
    """Downsampled lat/lon track of each flight (radar chart, 2.0.16.032).
    Read here and not kept by flight_analysis, so tracks.json stays small."""
    by_file: Dict[str, List[dict]] = defaultdict(list)
    for r in flights:
        if r.get('file'):
            by_file[os.path.basename(r['file'])].append(r)
    for name, rs in by_file.items():
        try:
            pts = fa.parse_sonde_log(os.path.join(log_dir, name), cfg.get('plausibility'))['points']
        except Exception:
            continue
        for r in rs:
            tr = [(p['lat'], p['lon']) for p in pts
                  if r['first_t'] <= p['t'] <= r['last_t'] and p.get('lat') is not None and p.get('lon') is not None]
            if len(tr) > max_points:
                step = (len(tr) - 1) / (max_points - 1)
                tr = [tr[round(i * step)] for i in range(max_points)]
            r['track'] = [(round(a, 5), round(b, 5)) for a, b in tr]


def type_of(r: dict) -> str:
    v = r.get('variant') or {}
    t = (v.get('subtype') or v.get('family') or 'unknown').strip() or 'unknown'
    return t.upper() if t.lower() != 'unknown' else 'unknown'


def family_of(r: dict) -> str:
    t = type_of(r).replace('-', '')
    for fam in ('RS41', 'RS92', 'DFM', 'M10', 'M20', 'IMET', 'PS15', 'MRZ', 'LMS6', 'MEISEI', 'RD41'):
        if t.startswith(fam):
            return {'IMET': 'iMet', 'PS15': 'PS-15'}.get(fam, fam)
    return type_of(r)


def is_special(r: dict) -> bool:
    v = r.get('variant') or {}
    return bool(v.get('notes')) and any(k in type_of(r).replace('-', '') for k in ('PS15', 'SGM', 'RD41'))


def compute_figures(flights: List[dict], signals: List[dict], start: float, end: float) -> dict:
    serials = {r['serial'] for r in flights}
    types = Counter(type_of(r) for r in flights)
    fams = Counter(family_of(r) for r in flights)
    freq_rows: Dict[float, dict] = {}
    for r in flights:
        for f in (r.get('freqs_mhz') or [])[:3]:
            row = freq_rows.setdefault(round(f, 3), {'freq_mhz': round(f, 3), 'flights': 0, 'serials': set(),
                                                     'types': Counter(), 'first': r['first_t'], 'last': r['last_t'],
                                                     'max_snr': None, 'signals': 0, 'flagged': 0})
            row['flights'] += 1
            row['serials'].add(r['serial'])
            row['types'][type_of(r)] += 1
            row['first'] = min(row['first'], r['first_t'])
            row['last'] = max(row['last'], r['last_t'])
            if r.get('max_snr') is not None:
                row['max_snr'] = max(row['max_snr'] or -99, r['max_snr'])
            if r.get('flagged'):
                row['flagged'] += 1
    sig_by_freq: Dict[float, int] = Counter()
    for s in signals:
        f = round(s['freq_hz'] / 1e6, 2)
        sig_by_freq[f] += 1
        hit = [k for k in freq_rows if abs(k - s['freq_hz'] / 1e6) <= 0.010]
        if hit:
            freq_rows[hit[0]]['signals'] += 1
    freqs = []
    for k in sorted(freq_rows):
        row = freq_rows[k]
        freqs.append(dict(row, serials=sorted(row['serials']), types=dict(row['types'].most_common())))
    hours = Counter(int(_utc(r['first_t'], '%H')) for r in flights)
    days = Counter(_utc(r['first_t'], '%Y-%m-%d') for r in flights)
    pos = [r for r in flights if r.get('max_alt') is not None]
    span_h = max(1.0, (end - start) / 3600.0)
    flagged = [r for r in flights if r.get('flagged')]
    return {
        'flights': len(flights),
        'sondes': len(serials),
        'types': dict(types.most_common()),
        'families': dict(fams.most_common()),
        'freqs': freqs,
        'n_freqs': len(freqs),
        'hours': {h: hours.get(h, 0) for h in range(24)},
        'days': dict(sorted(days.items())),
        'per_day': round(len(serials) / (span_h / 24.0), 1),
        'max_alt': max(pos, key=lambda r: r['max_alt']) if pos else None,
        'max_range': max((r for r in flights if r.get('max_range_km') is not None),
                         key=lambda r: r['max_range_km'], default=None),
        'longest': max(flights, key=lambda r: r.get('duration_s') or 0, default=None),
        'best_snr': max((r for r in flights if r.get('max_snr') is not None),
                        key=lambda r: r['max_snr'], default=None),
        'balloon': sum(1 for r in flights if r.get('deployment') == 'balloon'),
        'dropsonde': [r for r in flights if r.get('deployment') == 'possible_dropsonde'],
        'descent_only': [r for r in flights if r.get('deployment') == 'descent_only'],
        'special': [r for r in flights if is_special(r)],
        'flagged': flagged,
        'confirmed': [r for r in flights if r.get('confirmation') == 'confirmed'],
        'unknown_dep': sum(1 for r in flights if r.get('deployment') == 'unknown'),
        'signals': signals,
        'framing': [s for s in signals if s.get('kind') == 'framing_no_decode'],
        'sig_freqs': dict(sig_by_freq.most_common()),
        'median_first_alt': _median([r['first_alt'] for r in flights if r.get('first_alt') is not None]),
        'median_snr': _median([r['max_snr'] for r in flights if r.get('max_snr') is not None]),
    }


def _median(v: List[float]) -> Optional[float]:
    v = sorted(x for x in v if x is not None)
    if not v:
        return None
    n = len(v)
    return v[n // 2] if n % 2 else (v[n // 2 - 1] + v[n // 2]) / 2.0


# --- waterfall --------------------------------------------------------------------------

def waterfall_png(history, until: float) -> Optional[bytes]:
    """The 24 h band waterfall ending at 'until' (PNG bytes) or None."""
    if history is None or not getattr(history, 'enabled', False):
        return None
    from ..sdr.spectrum_history import flatten_row, sonde_bandwidth_hz
    from ..sdr.waterfall_png import render
    top = int(until // 60) * 60
    lo = top - 86400
    rows = {}
    for day in sorted({_utc(lo, '%Y%m%d'), _utc(top - 1, '%Y%m%d')}):
        for r in history._read_day(day):
            if lo < r[0] <= top:
                rows[r[0]] = r
    try:
        with history._lock:
            for r in history._rows:
                if lo < r[0] <= top:
                    rows.setdefault(r[0], r)
    except Exception:
        pass
    rows = [rows[t] for t in sorted(rows)]
    if not rows:
        return None
    flat = history.flatten
    if flat:
        rows = [(t, flatten_row(row, history.breaks), ms) for t, row, ms in rows]
    title = f'OPENWXSDR 24H BAND WATERFALL{history._title_names()} UNTIL {_utc(top)} UTC'
    return render(rows, history.low, history.high, history.step, top, title, sonde_bandwidth_hz,
                  relative=flat)


def compact_image(png: bytes) -> Tuple[bytes, str]:
    """The waterfall PNG is ~1 MB (noise does not compress); as JPEG it is a
    fraction of that, which matters for a report every day on an SD card.
    Without Pillow the PNG is kept."""
    try:
        import io
        from PIL import Image
        im = Image.open(io.BytesIO(png)).convert('RGB')
        buf = io.BytesIO()
        im.save(buf, 'JPEG', quality=75)   # no optimize: 'Suspension not allowed' on older Pillow
        data = buf.getvalue()
        if len(data) < len(png):
            return data, 'image/jpeg'
    except Exception:
        pass
    return png, 'image/png'


# --- the written summary ----------------------------------------------------------------

def _mhz(f: float) -> str:
    return f'{f:.3f} MHz'


def _pct(a: int, b: int) -> int:
    return int(round(100.0 * a / b)) if b else 0


def _join(items: List[str], rng: random.Random) -> str:
    items = [i for i in items if i]
    if not items:
        return ''
    if len(items) == 1:
        return items[0]
    last = rng.choice((' and ', ', and ')) if len(items) > 2 else ' and '
    return ', '.join(items[:-1]) + last + items[-1]


def _hour_windows(hours: Dict[int, int]) -> List[Tuple[int, int]]:
    """Busiest hours (hour, count) - the top two that are not neighbours."""
    ranked = sorted(hours.items(), key=lambda kv: (-kv[1], kv[0]))
    out: List[Tuple[int, int]] = []
    for h, n in ranked:
        if n <= 0:
            break
        if all(min(abs(h - o), 24 - abs(h - o)) > 2 for o, _ in out):
            out.append((h, n))
        if len(out) == 2:
            break
    return out


def _synoptic_share(hours: Dict[int, int]) -> float:
    total = sum(hours.values())
    if not total:
        return 0.0
    win = sum(hours.get(h, 0) for h in (10, 11, 12, 22, 23, 0, 4, 5, 6, 16, 17, 18))
    return win / total


class Narrator:
    """Composes the interval summary and the outlook from the figures.
    Every statement is backed by a measured number; only the wording, the
    order and the emphasis vary from report to report."""

    def __init__(self, fig: dict, meta: dict, previous: Optional[dict], seed: Optional[int] = None):
        self.f = fig
        self.m = meta
        self.prev = previous
        self.r = random.Random(seed if seed is not None else time.time_ns())

    def p(self, *opts) -> str:
        return self.r.choice(opts)

    # headline -----------------------------------------------------------------------------
    def headline(self) -> str:
        f = self.f
        n = f['sondes']
        top = next(iter(f['families']), None)
        odd = len(f['dropsonde']) + len(f['special'])
        if n == 0:
            return self.p('A silent band', 'Nothing on the air', 'An empty logbook for this interval',
                          'Quiet skies - no sonde decoded')
        mood = self.mood()
        if odd:
            tail = self.p(f'with {odd} curious {"track" if odd == 1 else "tracks"}',
                          f'and {odd} {"flight" if odd == 1 else "flights"} worth a second look',
                          f'plus {odd} special {"candidate" if odd == 1 else "candidates"}')
        elif f['framing']:
            tail = self.p('and a few signals that refused to decode', 'with undecoded framing on the band')
        else:
            tail = self.p('and nothing out of the ordinary', 'with a clean, explainable band',
                          'without surprises', 'all by the book')
        word = {'quiet': self.p('A quiet', 'A calm', 'A slow'),
                'moderate': self.p('A steady', 'A regular', 'A routine'),
                'busy': self.p('A busy', 'A lively', 'A full')}[mood]
        span = self.m['span_word']
        return f'{word} {span} of {top or "radiosondes"} {tail}'

    def mood(self) -> str:
        pd = self.f['per_day']
        return 'quiet' if pd < 3 else ('moderate' if pd < 8 else 'busy')

    # paragraphs ---------------------------------------------------------------------------
    def opening(self) -> str:
        f, m = self.f, self.m
        st = m['station'] or 'the gateway'
        n, fl = f['sondes'], f['flights']
        if n == 0:
            return self.p(
                f"Between {m['start_s']} and {m['end_s']} UTC {st} did not decode a single radiosonde.",
                f"The {m['span_word']} from {m['start_s']} to {m['end_s']} UTC stayed empty: no sonde was decoded at {st}.",
                f"No radiosonde made it into the logs of {st} between {m['start_s']} and {m['end_s']} UTC.")
        extra = f' ({fl} flights, a few serials were heard more than once)' if fl > n else ''
        nf = f['n_freqs']
        fr = f'on {nf} {"frequency" if nf == 1 else "different frequencies"}'
        return self.p(
            f"Over the {m['span_word']} from {m['start_s']} to {m['end_s']} UTC, {st} decoded {n} radiosondes{extra} {fr}.",
            f"{st} logged {n} radiosondes{extra} between {m['start_s']} and {m['end_s']} UTC, spread {fr}.",
            f"Between {m['start_s']} and {m['end_s']} UTC the receiver at {st} picked up {n} sondes{extra} {fr}.",
            f"In this {m['span_word']} ({m['start_s']} to {m['end_s']} UTC) {n} radiosondes{extra} reached {st}, {fr}.",
        ) + ' ' + self.rate()

    def rate(self) -> str:
        pd = self.f['per_day']
        mood = self.mood()
        if self.m['hours'] <= 24:
            return {'quiet': self.p('That is a quiet day.', 'A rather slow day on the band.'),
                    'moderate': self.p('A normal working day for the band.', 'About what a regular day brings.'),
                    'busy': self.p('A busy day by any measure.', 'Plenty of traffic for a single day.')}[mood]
        return self.p(f'That averages {pd} sondes per day.', f'On average {pd} sondes came in per day.',
                      f'The daily mean works out at {pd} sondes.')

    def types_par(self) -> str:
        f = self.f
        n = f['flights']
        if not n:
            return ''
        types = list(f['types'].items())
        top, cnt = types[0]
        if len(types) == 1:
            return self.p(f'Every flight was a {top}; the band carried no other sonde type.',
                          f'The mix was as simple as it gets: {top} only.',
                          f'All {n} flights were {top} sondes - a single-type interval.')
        rest = _join([f'{t} ({c})' for t, c in types[1:5]], self.r)
        more = f' and {len(types) - 5} more types' if len(types) > 5 else ''
        share = _pct(cnt, n)
        if share >= 60:
            lead = self.p(f'{top} dominated with {cnt} of {n} flights ({share} %)',
                          f'The {top} was clearly the workhorse: {cnt} of {n} flights ({share} %)',
                          f'With {share} % of all flights ({cnt}), {top} set the tone')
        else:
            lead = self.p(f'The type mix was varied: {top} led with {cnt} flights ({share} %)',
                          f'No single type ruled the band; {top} came first with {cnt} ({share} %)',
                          f'A mixed bag: {top} was most frequent with {cnt} flights')
        return f"{lead}, {self.p('followed by', 'ahead of', 'before')} {rest}{more}."

    def timing_par(self) -> str:
        f = self.f
        if not f['flights']:
            return ''
        win = _hour_windows(f['hours'])
        if not win:
            return ''
        hs = _join([f'{h:02d} UTC ({n})' for h, n in win], self.r)
        syn = _synoptic_share(f['hours'])
        if syn >= 0.6:
            tail = self.p('which fits the synoptic launch routine around 00/06/12/18 UTC.',
                          'in line with the regular synoptic ascents.',
                          'a pattern typical of operational weather service launches.')
        elif syn >= 0.35:
            tail = self.p('partly following the synoptic routine, partly off-schedule.',
                          'a mix of routine ascents and launches at unusual hours.')
        else:
            tail = self.p('mostly outside the classic synoptic windows, which points to research, '
                          'military or ad-hoc launches.',
                          'an off-schedule pattern worth keeping an eye on.')
        return self.p(f'First receptions clustered around {hs}, {tail}',
                      f'The busiest hours were {hs}, {tail}',
                      f'Activity peaked at {hs} - {tail}')

    def records_par(self) -> str:
        f = self.f
        bits = []
        a = f['max_alt']
        if a:
            bits.append(self.p(f"the highest track was {a['serial']} ({type_of(a)}) at {a['max_alt']/1000:.1f} km",
                               f"{a['serial']} climbed highest with {a['max_alt']:.0f} m",
                               f"{type_of(a)} {a['serial']} set the altitude record at {a['max_alt']/1000:.1f} km"))
        rg = f['max_range']
        if rg and rg.get('max_range_km'):
            bits.append(self.p(f"{rg['serial']} was heard out to {rg['max_range_km']:.0f} km",
                               f"the longest distance was {rg['max_range_km']:.0f} km ({rg['serial']})",
                               f"range peaked at {rg['max_range_km']:.0f} km with {rg['serial']}"))
        lg = f['longest']
        if lg and (lg.get('duration_s') or 0) > 1800:
            bits.append(self.p(f"{lg['serial']} stayed in reception for {lg['duration_s']/3600:.1f} h",
                               f"the longest contact lasted {lg['duration_s']/3600:.1f} h ({lg['serial']})"))
        if not bits:
            return ''
        self.r.shuffle(bits)
        s = _join(bits, self.r)
        return self.p('Records of the interval: ', 'A few highlights: ', 'Notable: ', 'On the record side, ') + s + '.'

    def ident_par(self) -> str:
        f = self.f
        n = f['flights']
        if not n:
            return ''
        bal = f['balloon']
        flagged = len(f['flagged'])
        parts = []
        if flagged == 0:
            parts.append(self.p(
                f'All {n} flights fit the normal balloon picture or showed nothing unusual; none was flagged by the flight analysis.',
                f'The flight analysis found nothing suspicious: {bal} clear balloon ascents, no candidates.',
                f'Every track could be explained - {bal} with an observed ascent, the rest too short to judge, none flagged.'))
        else:
            parts.append(self.p(
                f'{bal} of {n} flights were clearly identified as balloon ascents, while {flagged} were flagged for a closer look.',
                f'The flight analysis confirmed {bal} balloon ascents and flagged {flagged} {"flight" if flagged == 1 else "flights"}.',
                f'{flagged} of {n} tracks did not fit the standard balloon pattern; {bal} did.'))
        do = f['descent_only']
        if do:
            parts.append(self.p(
                f"{len(do)} {'track was' if len(do) == 1 else 'tracks were'} heard only while descending ({_join([r['serial'] for r in do[:4]], self.r)}{'...' if len(do) > 4 else ''}). "
                'Usually that is a balloon sonde that entered the reception area after burst, so check SondeHub for the missing ascent before drawing conclusions.',
                f"Descent-only reception: {len(do)} ({_join([r['serial'] for r in do[:4]], self.r)}{'...' if len(do) > 4 else ''}). "
                'On its own this is weak evidence - most of these are balloon sondes first heard after burst.'))
        ds = f['dropsonde']
        if ds:
            det = _join([f"{r['serial']} ({type_of(r)}, confidence {r.get('confidence') or '-'})" for r in ds[:4]], self.r)
            parts.append(self.p(
                f'The real highlight: {len(ds)} possible {"dropsonde" if len(ds) == 1 else "dropsondes"} - {det}.',
                f'Most interesting are {len(ds)} possible dropsonde {"track" if len(ds) == 1 else "tracks"}: {det}.',
                f'Worth a careful look: {det}, classified as possible {"dropsonde" if len(ds) == 1 else "dropsondes"}.'))
            why = set()
            for r in ds:
                why.update(k for k in r.get('indicators', {}) if k != 'high_first_alt')
            if why:
                parts.append(self.p('The evidence: ', 'Indicators behind this: ', 'What triggered it: ')
                             + _join([k.replace('_', ' ') for k in sorted(why)], self.r) + '.')
        sp = f['special']
        if sp:
            kinds = Counter(type_of(r) for r in sp)
            parts.append(self.p(
                f"Special sonde types showed up as well: {_join([f'{c}x {t}' for t, c in kinds.items()], self.r)}.",
                f"Among the special variants: {_join([f'{t} ({c})' for t, c in kinds.items()], self.r)}.",
                f"Not every day brings {_join(list(kinds), self.r)} - this interval did ({len(sp)})."))
        if f['confirmed']:
            parts.append(f"{len(f['confirmed'])} {'flight has' if len(f['confirmed']) == 1 else 'flights have'} been confirmed by the operator or a campaign list.")
        return ' '.join(parts)

    def signals_par(self) -> str:
        f = self.f
        s = f['signals']
        if not s:
            return self.p('No unexplained carrier was logged - every signal on the band could be matched to a decoded sonde.',
                          'The band was clean: no unexplained signals in this interval.',
                          'Nothing unexplained remained on the band.')
        fr = f['framing']
        top = list(f['sig_freqs'].items())[:3]
        where = _join([f'{k:.2f} MHz' + (f' ({c}x)' if c > 1 else '') for k, c in top], self.r)
        out = self.p(f"{len(s)} unexplained {'signal was' if len(s) == 1 else 'signals were'} recorded, mainly around {where}.",
                     f"The receiver also noted {len(s)} {'carrier' if len(s) == 1 else 'carriers'} without a decoded sonde, most often near {where}.",
                     f"Unexplained activity: {len(s)} {'entry' if len(s) == 1 else 'entries'}, concentrated at {where}.")
        if fr:
            fams = _join(sorted({x.get('family') or 'sonde' for x in fr}), self.r)
            out += ' ' + self.p(
                f'{len(fr)} of them carried valid {fams} framing that no decoder accepted - the most promising lead for an unknown variant or encrypted payload.',
                f'Particularly interesting: {len(fr)} showed {fams} sync words without a single valid frame.',
                f'{len(fr)} had recognisable {fams} framing but never decoded, which deserves an IQ recording.')
        rec = [k for k, c in f['sig_freqs'].items() if c >= 3]
        if rec:
            out += ' ' + self.p(f"{_join([f'{k:.2f} MHz' for k in rec[:3]], self.r)} came back repeatedly, which smells like local interference.",
                                f"Recurring entries on {_join([f'{k:.2f} MHz' for k in rec[:3]], self.r)} suggest a stationary transmitter rather than a sonde.")
        return out

    def compare_par(self) -> str:
        pv = self.prev
        if not pv or not pv.get('sondes') and pv.get('sondes') != 0:
            return ''
        a, b = self.f['sondes'], pv.get('sondes', 0)
        pr = f"the previous {self.m['span_word']}" if self.m.get('title') else 'the previous report'
        if pv.get('hours') and pv['hours'] != self.m['hours']:
            b = b * self.m['hours'] / pv['hours']
        if b <= 0:
            return '' if a == 0 else self.p('The previous report had no sondes at all, so this is a clear step up.',
                                             f'Compared with the empty {pr[4:]}, this is a revival.')
        d = (a - b) / b * 100
        if abs(d) < 10:
            return self.p(f'Compared with {pr} the traffic was practically unchanged.',
                          f'Traffic was on a par with {pr} ({b:.0f} sondes).',
                          'No real change against the previous interval.')
        if d > 0:
            return self.p(f'That is {d:.0f} % more than in {pr}.',
                          f'Activity rose by {d:.0f} % compared with the previous interval.',
                          f'Up {d:.0f} % on {pr}.')
        return self.p(f'That is {-d:.0f} % less than in {pr}.',
                      f'Activity dropped by {-d:.0f} % against the previous interval.',
                      f'Down {-d:.0f} % on {pr}.')

    def closing(self) -> str:
        f = self.f
        if not f['sondes']:
            return self.p('Check that the receiver ran during the whole interval (service events, SDR health).',
                          'If this is unexpected, look at the service log and the SDR status first.')
        if f['dropsonde'] or f['framing']:
            return self.p('All in all an interval with real material for the evidence layer.',
                          'In short: routine traffic with a few genuine puzzles.',
                          'Bottom line: mostly routine, but with leads worth following up.')
        return self.p('All in all a routine interval for the band.',
                      'In short: the band behaved as expected.',
                      'Bottom line: steady, explainable reception.',
                      'Overall, a clean and unremarkable interval - which is good news for the gateway.')

    def summary(self) -> List[str]:
        middle = [x for x in (self.types_par(), self.timing_par(), self.records_par()) if x]
        self.r.shuffle(middle)
        first = self.opening()
        cmp_ = self.compare_par()
        if cmp_:
            first += ' ' + cmp_
        pars = [first]
        # Merge two short ones now and then so the rhythm changes.
        if len(middle) >= 2 and self.r.random() < 0.5:
            middle = [middle[0] + ' ' + middle[1]] + middle[2:]
        pars += middle
        pars += [x for x in (self.ident_par(), self.signals_par()) if x]
        pars.append(self.closing())
        return pars

    # outlook -------------------------------------------------------------------------------
    def outlook(self, campaigns: List[dict]) -> List[str]:
        f, m = self.f, self.m
        tips: List[str] = []
        win = _hour_windows(f['hours'])
        if win:
            hs = _join([f'{(h - 1) % 24:02d}:30-{(h + 1) % 24:02d}:30 UTC' for h, _ in win], self.r)
            tips.append(self.p(f'Keep the receiver and band sweep running especially during {hs}; that is when most sondes appeared.',
                               f'Prime time for reception: {hs}. Avoid maintenance or restarts in these windows.',
                               f'Plan restarts and updates outside {hs}, the busiest reception windows.'))
        if f['freqs']:
            top = sorted(f['freqs'], key=lambda r: -r['flights'])[:3]
            tips.append(self.p(f"Most used frequencies: {_join([_mhz(r['freq_mhz']) for r in top], self.r)}. "
                               'Make sure none of them is on the blacklist and that they sit inside the sweep band.',
                               f"Expect the regular traffic on {_join([_mhz(r['freq_mhz']) for r in top], self.r)}; "
                               'a short manual check there tells quickly whether the station is healthy.'))
        if f['framing']:
            fq = _join(sorted({f"{s['freq_hz']/1e6:.3f} MHz" for s in f['framing']})[:3], self.r)
            tips.append(self.p(f'Undecoded framing was seen on {fq}: keep detection.unidentified.iq enabled (auto trigger) or '
                               'start a manual "Record channel" there, so the next occurrence is preserved for the offline decoders.',
                               f'Set an IQ recording on {fq} next time it appears - valid sync words without frames are the best lead for an unknown variant.'))
        rec = [k for k, c in f['sig_freqs'].items() if c >= 3]
        if rec:
            tips.append(self.p(f"{_join([f'{k:.2f} MHz' for k in rec[:3]], self.r)} came up again and again. If it is a local "
                               'carrier, add it to the blacklist to free the channel for real sondes; if not, record it once to be sure.',
                               f"Look into the recurring carrier(s) on {_join([f'{k:.2f} MHz' for k in rec[:3]], self.r)}: blacklist if local interference."))
        if f['descent_only']:
            tips.append(self.p('Several sondes were first heard during descent. A higher or less obstructed antenna, or an LNA, '
                               'would catch more ascents and turn "descent only" into clear balloon tracks.',
                               'Cross-check the descent-only serials on SondeHub; if their ascents were missed regularly, '
                               'improve the antenna view towards the launch site.'))
        mfa = f['median_first_alt']
        if mfa and mfa > 3000 and not f['descent_only']:
            tips.append(f'The median first reception altitude was {mfa/1000:.1f} km - the low part of the ascent is often missed. '
                        'Antenna height or a filtered LNA would help most here.')
        snr = f['median_snr']
        if snr is not None and snr < 8:
            tips.append(f'Median best SNR was only {snr:.1f} dB. Check the gain (band_sweep.max_gain), cable losses and the LNA.')
        if f['dropsonde'] or f['special']:
            tips.append(self.p('Candidates are waiting for a verdict: confirm or reject them in the Signal Intelligence view, '
                               'with a note on the source (SondeHub, NOTAM, campaign).',
                               'Review the flagged flights and mark them confirmed/rejected - the verdicts make the next reports sharper.'))
        nxt = []
        now_end = m['end']
        horizon = now_end + m['hours'] * 3600
        for c in campaigns or []:
            s, e = fa._ts(c.get('start')), fa._ts(c.get('end'))
            if s is not None and e is not None and s <= horizon and e >= now_end:
                nxt.append(f"{c.get('name') or 'campaign'} ({_utc(s)} - {_utc(e)} UTC)")
        if nxt:
            tips.append('Campaign windows in the next interval: ' + _join(nxt[:3], self.r)
                        + '. Keep IQ recording on and the band sweep covering the full band.')
        if not m.get('waterfall'):
            tips.append('No band waterfall data was available. Enable detection.spectrum_history (owxrx receiver) '
                        'so unexplained carriers can be found outside the decoder channels too.')
        if f['sondes']:
            exp = f['per_day'] * m['hours'] / 24.0
            tips.append(self.p(f"Expectation for the next {m['span_word']}: roughly {max(1, round(exp))} sondes if the pattern holds.",
                               f"If the launch pattern stays the same, the next {m['span_word']} should bring about {max(1, round(exp))} sondes.",
                               f"Forecast: about {max(1, round(exp))} sondes in the next {m['span_word']}."))
        else:
            tips.append('Verify the SDR, antenna and service status first; with no decoded sonde there is nothing to compare against.')
        # Keep the expectation last, shuffle the rest a little.
        head, last = tips[:-1], tips[-1:]
        self.r.shuffle(head)
        return head + last


# --- HTML ---------------------------------------------------------------------------------

def _e(s) -> str:
    return html.escape('' if s is None else str(s))


def _m(v) -> str:
    return '-' if v is None else f'{v:.0f} m'


def _db(v) -> str:
    return '-' if v is None else f'{v:.1f} dB'


def _km(v) -> str:
    return '-' if v is None else f'{v:.0f} km'


def _dur(s) -> str:
    s = max(0, s or 0)
    if s < 60:
        return f'{s:.0f} s'
    return f'{s/3600:.1f} h' if s >= 3600 else f'{s/60:.0f} min'


DEP_LABEL = {'possible_dropsonde': ('Possible dropsonde', 'red'), 'descent_only': ('Descent only', 'amber'),
             'balloon': ('Balloon', 'green'), 'unknown': ('Unknown', 'grey')}

CSS = """
:root{--bg:#f4f6fb;--card:#fff;--ink:#1e293b;--mute:#64748b;--line:#e2e8f0;--acc:#667eea;--acc2:#764ba2;
--green:#16a34a;--amber:#d97706;--red:#dc2626;--grey:#94a3b8}
@media (prefers-color-scheme:dark){:root{--bg:#0f172a;--card:#1e293b;--ink:#e2e8f0;--mute:#94a3b8;--line:#334155}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--ink);font:15px/1.55 -apple-system,Segoe UI,Roboto,Helvetica,Arial,sans-serif}
.wrap{max-width:1180px;margin:0 auto;padding:24px 16px 48px}
header{background:linear-gradient(135deg,var(--acc),var(--acc2));color:#fff;border-radius:16px;padding:24px 28px;margin-bottom:20px}
header{display:flex;align-items:center;gap:22px;flex-wrap:wrap}
header h1{margin:0 0 4px;font-size:1.7em}header .sub{opacity:.9}
.logo{background:#1b1b1b;border-radius:10px;padding:8px 14px;font-weight:700;font-size:1.45em;line-height:1.2;
white-space:nowrap;display:inline-flex;align-items:center;gap:6px;box-shadow:0 2px 8px rgba(0,0,0,.25)}
.logo .lo-a{color:#4DA6FF}.logo .lo-b{color:#F0F0F0}.logo svg{width:.95em;height:.95em;fill:#4DA6FF}
.chart{width:100%;height:auto;display:block;margin-top:14px}.chart text{fill:currentColor}
.radar{max-width:760px;margin:14px auto 0}
.card{background:var(--card);border-radius:14px;padding:20px 24px;margin-bottom:18px;box-shadow:0 2px 10px rgba(0,0,0,.06)}
h2{margin:0 0 12px;font-size:1.2em;color:var(--acc)}
.kpis{display:grid;grid-template-columns:repeat(auto-fill,minmax(150px,1fr));gap:12px}
.kpi{background:var(--card);border-radius:12px;padding:14px 16px;box-shadow:0 2px 10px rgba(0,0,0,.06)}
.kpi b{display:block;font-size:1.7em;line-height:1.2}.kpi span{color:var(--mute);font-size:.85em}
.headline{font-size:1.25em;font-weight:700;margin:0 0 10px}
.summary p{margin:0 0 10px}
table{width:100%;border-collapse:collapse;font-size:.88em}th,td{text-align:left;padding:6px 8px;border-bottom:1px solid var(--line);vertical-align:top}
th{color:var(--mute);font-weight:600;white-space:nowrap}td.n{text-align:right;white-space:nowrap}
.scroll{overflow-x:auto}
.bar{height:10px;background:var(--acc);border-radius:5px;display:inline-block;vertical-align:middle}
.tag{display:inline-block;padding:1px 8px;border-radius:10px;font-size:.8em;color:#fff;white-space:nowrap}
.tag.green{background:var(--green)}.tag.amber{background:var(--amber)}.tag.red{background:var(--red)}.tag.grey{background:var(--grey)}
.wf{width:100%;height:auto;border-radius:8px;image-rendering:pixelated}
.mute{color:var(--mute)}ul.tips{margin:0;padding-left:20px}ul.tips li{margin-bottom:6px}
footer{color:var(--mute);font-size:.82em;text-align:center;margin-top:24px}
@media print{body{background:#fff}.card,.kpi{box-shadow:none;border:1px solid #ddd}}
"""


def _hours_svg(hours: Dict[int, int]) -> str:
    mx = max(hours.values()) or 1
    w, h, bw = 720, 140, 30
    bars = []
    for i in range(24):
        v = hours.get(i, 0)
        bh = int((h - 42) * v / mx)      # room for the count above the tallest bar
        x = i * bw + 4
        bars.append(f'<rect x="{x}" y="{h - 20 - bh}" width="{bw - 8}" height="{bh}" rx="3" fill="#667eea"><title>{i:02d} UTC: {v}</title></rect>')
        if v:
            bars.append(f'<text x="{x + (bw - 8) / 2}" y="{h - 24 - bh}" font-size="10" text-anchor="middle" fill="currentColor">{v}</text>')
        bars.append(f'<text x="{x + (bw - 8) / 2}" y="{h - 6}" font-size="10" text-anchor="middle" fill="currentColor" opacity=".6">{i:02d}</text>')
    return f'<svg viewBox="0 0 {w} {h}" width="100%" role="img" aria-label="Sondes per hour (UTC)">{"".join(bars)}</svg>'


def _days_svg(days: Dict[str, int], start: float, end: float) -> str:
    keys = []
    t = int(start)
    while t < end:
        keys.append(_utc(t, '%Y-%m-%d'))
        t += 86400
    if not keys:
        return ''
    mx = max([days.get(k, 0) for k in keys] + [1])
    bw = max(14, min(60, 720 // len(keys)))
    w, h = bw * len(keys) + 8, 150
    bars = []
    for i, k in enumerate(keys):
        v = days.get(k, 0)
        bh = int((h - 44) * v / mx)
        x = i * bw + 4
        bars.append(f'<rect x="{x}" y="{h - 22 - bh}" width="{bw - 4}" height="{bh}" rx="3" fill="#764ba2"><title>{k}: {v}</title></rect>')
        if v:
            bars.append(f'<text x="{x + (bw - 4) / 2}" y="{h - 26 - bh}" font-size="10" text-anchor="middle" fill="currentColor">{v}</text>')
        if len(keys) <= 10 or i % 2 == 0:
            bars.append(f'<text x="{x + (bw - 4) / 2}" y="{h - 6}" font-size="9" text-anchor="middle" fill="currentColor" opacity=".6">{k[8:]}</text>')
    return (f'<svg viewBox="0 0 {w} {h}" width="100%" style="max-width:{max(w * 1.3, 360):.0f}px" role="img" '
            f'aria-label="Sondes per day">{"".join(bars)}</svg>')


RADAR_ICON = ('<svg viewBox="0 0 16 16" aria-hidden="true"><path d="M6.634 1.135A7 7 0 0 1 15 8a.5.5 0 0 1-1 0 '
              '6 6 0 1 0-6.5 5.98v-1.005A5 5 0 1 1 13 8a.5.5 0 0 1-1 0 4 4 0 1 0-4.5 3.969v-1.011A2.999 2.999 0 1 1 '
              '11 8a.5.5 0 0 1-1 0 2 2 0 1 0-2.5 1.936v-1.07a1 1 0 1 1 1 0V15.5a.5.5 0 0 1-1 0v-.518a7 7 0 0 1-'
              '.866-13.847Z"/></svg>')


def _logo_html() -> str:
    """The OpenWX SDR logo of the web UI navbar (text + radar icon), inline."""
    return (f'<div class="logo" role="img" aria-label="OpenWX SDR"><span class="lo-a">Open</span>'
            f'<span class="lo-b">WX</span>{RADAR_ICON}<span class="lo-a">SDR</span></div>')


def _flabel(f: float) -> str:
    t = f'{f:.3f}'.rstrip('0')
    return t + '0' if t.endswith('.') else t


def _nice_step(mx: float, ticks: int = 7) -> float:
    raw = max(mx, 1) / ticks
    mag = 10 ** math.floor(math.log10(raw))
    for m in (1, 2, 2.5, 5, 10):
        if raw <= m * mag:
            return max(1.0, m * mag)
    return max(1.0, 10 * mag)


def _freq_svg(flights: List[dict], end: float) -> str:
    """Received frequencies, stacked per frequency: flights first heard in the
    last 24 h of the report vs. earlier (like the RX statistics chart)."""
    rows: Dict[float, List[int]] = {}
    recent_from = end - 86400
    for r in flights:
        for f in (r.get('freqs_mhz') or [])[:3]:
            c = rows.setdefault(round(f, 3), [0, 0])
            c[1 if r['first_t'] >= recent_from else 0] += 1
    if not rows:
        return ''
    keys = sorted(rows)
    mx = max(a + b for a, b in rows.values())
    step = _nice_step(mx)
    top = math.ceil(mx / step) * step
    left, right, ytop, plot_h = 44, 10, 40, 210
    bw = max(16, min(46, 860 // len(keys)))
    w = left + bw * len(keys) + right
    h = ytop + plot_h + 64
    y = lambda v: ytop + plot_h - plot_h * v / top
    o = [f'<svg class="chart" viewBox="0 0 {w} {h}" style="max-width:{max(w, 420)}px" role="img" '
         f'aria-label="Received frequencies">']
    # legend
    lx = w / 2 - 120
    o.append(f'<rect x="{lx:.0f}" y="8" width="34" height="12" fill="#ffc107"/>'
             f'<text x="{lx + 40:.0f}" y="18" font-size="12">Earlier</text>'
             f'<rect x="{lx + 110:.0f}" y="8" width="34" height="12" fill="#cc8a00"/>'
             f'<text x="{lx + 150:.0f}" y="18" font-size="12">Last 24 h</text>')
    v = 0.0
    while v <= top + 1e-9:
        yy = y(v)
        o.append(f'<line x1="{left}" x2="{w - right}" y1="{yy:.1f}" y2="{yy:.1f}" stroke="currentColor" opacity=".12"/>'
                 f'<text x="{left - 6}" y="{yy + 4:.1f}" font-size="11" text-anchor="end" opacity=".7">{v:g}</text>')
        v += step
    o.append(f'<text transform="translate(12 {ytop + plot_h / 2}) rotate(-90)" font-size="12" text-anchor="middle" opacity=".8">Count</text>')
    for i, k in enumerate(keys):
        older, recent = rows[k]
        x = left + i * bw + bw * 0.12
        bwi = bw * 0.76
        if older:
            o.append(f'<rect x="{x:.1f}" y="{y(older):.1f}" width="{bwi:.1f}" height="{y(0) - y(older):.1f}" fill="#ffc107">'
                     f'<title>{_flabel(k)} MHz: {older} earlier</title></rect>')
        if recent:
            o.append(f'<rect x="{x:.1f}" y="{y(older + recent):.1f}" width="{bwi:.1f}" height="{y(older) - y(older + recent):.1f}" '
                     f'fill="#cc8a00"><title>{_flabel(k)} MHz: {recent} in the last 24 h</title></rect>')
        cx = x + bwi / 2
        o.append(f'<text transform="translate({cx:.1f} {ytop + plot_h + 10}) rotate(-45)" font-size="11" '
                 f'text-anchor="end" opacity=".75">{_flabel(k)}</text>')
    o.append(f'<line x1="{left}" x2="{w - right}" y1="{y(0):.1f}" y2="{y(0):.1f}" stroke="currentColor" opacity=".3"/>')
    o.append(f'<text x="{left + (w - left - right) / 2:.0f}" y="{h - 4}" font-size="12" text-anchor="middle" '
             f'opacity=".8">Frequency (MHz)</text></svg>')
    return ''.join(o)


FAMILY_COLOR = {'RS41': '#3b82f6', 'RS92': '#0ea5e9', 'DFM': '#f59e0b', 'M10': '#10b981', 'M20': '#059669',
                'iMet': '#a855f7', 'PS-15': '#ec4899', 'MRZ': '#84cc16', 'LMS6': '#14b8a6'}


def _bearing_deg(lat1, lon1, lat2, lon2) -> float:
    p1, p2 = math.radians(lat1), math.radians(lat2)
    dl = math.radians(lon2 - lon1)
    x = math.sin(dl) * math.cos(p2)
    y = math.cos(p1) * math.sin(p2) - math.sin(p1) * math.cos(p2) * math.cos(dl)
    return (math.degrees(math.atan2(x, y)) + 360) % 360


def _spread(angles: List[float], sep: float) -> List[float]:
    """Label angles at least sep degrees apart, kept close to their own bearing."""
    n = len(angles)
    if n < 2:
        return list(angles)
    sep = min(sep, 360.0 / n)
    order = sorted(range(n), key=lambda i: angles[i])
    a = [angles[i] for i in order]
    for _ in range(3):
        for i in range(1, n):
            a[i] = max(a[i], a[i - 1] + sep)
        shift = sum(a[i] - angles[order[i]] for i in range(n)) / n
        a = [x - shift for x in a]
        for i in range(1, n):
            a[i] = max(a[i], a[i - 1] + sep)
    out = [0.0] * n
    for k, i in enumerate(order):
        out[i] = a[k] % 360
    return out


def _radar_svg(flights: List[dict], station: dict) -> str:
    """Polar chart around the gateway: every flight's track (azimuth/range) and
    its serial at the outer ring, at the bearing of its last position."""
    try:
        slat, slon = float(station.get('lat')), float(station.get('lon'))
    except (TypeError, ValueError, AttributeError):
        return '<p class="mute">Radar chart needs station lat/lon in config.yaml.</p>'
    items = []
    for r in flights:
        tr = r.get('track') or [p for p in ((r.get('first_lat'), r.get('first_lon')),
                                            (r.get('last_lat'), r.get('last_lon'))) if p[0] is not None]
        if not tr:
            continue
        pol = [(_bearing_deg(slat, slon, a, b), fa.haversine_km(slat, slon, a, b)) for a, b in tr]
        items.append((r, pol))
    if not items:
        return '<p class="mute">No flight with a position in this interval.</p>'
    dmax = max(d for _, pol in items for _, d in pol) or 1.0
    step = next((s for s in (5, 10, 20, 25, 50, 75, 100, 150, 200, 250, 500) if dmax / s <= 5), 1000)
    rings = max(1, math.ceil(dmax / step))
    rmax_km = rings * step
    R = 270.0
    pad = 120
    size = 2 * (R + pad)
    def xy(az, d, rr=None):
        rr = R * d / rmax_km if rr is None else rr
        a = math.radians(az)
        return rr * math.sin(a), -rr * math.cos(a)
    o = [f'<svg class="chart radar" viewBox="{-size / 2} {-size / 2} {size} {size}" role="img" '
         f'aria-label="Radar chart of all flights">']
    for i in range(1, rings + 1):
        rr = R * i / rings
        lx, ly = xy(15, 0, rr)          # ring labels just right of north, clear of the 'N'
        o.append(f'<circle r="{rr:.1f}" fill="none" stroke="currentColor" opacity="{.35 if i == rings else .15}"/>'
                 f'<text x="{lx + 3:.1f}" y="{ly + 11:.1f}" font-size="10" opacity=".6">{i * step:g} km</text>')
    for az in range(0, 360, 30):
        x, y = xy(az, 0, R)
        o.append(f'<line x1="0" y1="0" x2="{x:.1f}" y2="{y:.1f}" stroke="currentColor" opacity=".1"/>')
    for az, t in ((0, 'N'), (90, 'E'), (180, 'S'), (270, 'W')):
        x, y = xy(az, 0, R - 14)
        o.append(f'<text x="{x:.1f}" y="{y + 4:.1f}" font-size="12" font-weight="700" text-anchor="middle" opacity=".55">{t}</text>')
    label_az = _spread([pol[-1][0] for _, pol in items], 3.2)
    fams = []
    for (r, pol), laz in zip(items, label_az):
        fam = family_of(r)
        col = FAMILY_COLOR.get(fam, '#64748b')
        if fam not in fams:
            fams.append(fam)
        pts = ' '.join(f'{x:.1f},{y:.1f}' for x, y in (xy(a, d) for a, d in pol))
        o.append(f'<polyline points="{pts}" fill="none" stroke="{col}" stroke-width="1.6" opacity=".85">'
                 f'<title>{_e(r["serial"])} ({_e(type_of(r))})</title></polyline>')
        ex, ey = xy(*pol[-1])
        o.append(f'<circle cx="{ex:.1f}" cy="{ey:.1f}" r="2.6" fill="{col}"/>')
        rx, ry = xy(laz, 0, R + 4)
        o.append(f'<line x1="{ex:.1f}" y1="{ey:.1f}" x2="{rx:.1f}" y2="{ry:.1f}" stroke="{col}" opacity=".35" '
                 f'stroke-dasharray="2 3"/>')
        tx, ty = xy(laz, 0, R + 8)
        flip = 180 < laz < 360
        rot = laz + 90 if flip else laz - 90
        lab_col = '#dc2626' if r.get('flagged') else col
        o.append(f'<text transform="translate({tx:.1f} {ty:.1f}) rotate({rot:.1f})" font-size="10" '
                 f'dominant-baseline="middle" text-anchor="{"end" if flip else "start"}" fill="{lab_col}">'
                 f'{_e(r["serial"])}</text>')
    o.append('<circle r="4" fill="currentColor"/>')
    ly = size / 2 - 16 - 16 * (len(fams) - 1)
    for i, fam in enumerate(fams):
        yy = ly + 16 * i
        o.append(f'<rect x="{-size / 2 + 10}" y="{yy - 9:.0f}" width="18" height="4" fill="{FAMILY_COLOR.get(fam, "#64748b")}"/>'
                 f'<text x="{-size / 2 + 34}" y="{yy - 4:.0f}" font-size="11" dominant-baseline="middle">{_e(fam)}</text>')
    o.append('</svg>')
    skipped = len(flights) - len(items)
    note = (f'<p class="mute">Centre = this gateway, rings = range, labels at the bearing of the last position '
            f'(red = flagged).{f" {skipped} flight(s) without a position not shown." if skipped else ""}</p>')
    return ''.join(o) + note


def summary_sections(meta: dict, fig: dict, reports: List[dict]) -> List[str]:
    """Extra cards of a weekly/monthly summary: sondes per day and the reports of the period."""
    out = ['<div class="card"><h2>Sondes per day</h2>' + _days_svg(fig['days'], meta['start'], meta['end']) + '</div>']
    rows = []
    for r in sorted(reports, key=lambda x: x.get('end', 0)):
        rows.append(f'<tr><td>{_utc(r["start"])} &ndash; {_utc(r["end"])}</td><td>{_e(interval_label(r.get("hours") or 24))}'
                    f'{" (manual)" if r.get("manual") else ""}</td><td><a href="/sigint/report/{_e(r["file"])}">{_e(r.get("headline"))}</a></td>'
                    f'<td class="n">{r.get("sondes", 0)}</td><td class="n">{r.get("flagged", 0)}</td><td class="n">{r.get("signals", 0)}</td></tr>')
    out.append('<div class="card"><h2>Reports in this period</h2><div class="scroll"><table><thead><tr><th>Interval (UTC)</th>'
               '<th>Type</th><th>Headline</th><th>Sondes</th><th>Flagged</th><th>Signals</th></tr></thead><tbody>'
               + (''.join(rows) or '<tr><td colspan="6" class="mute">No single reports in this period.</td></tr>')
               + '</tbody></table></div></div>')
    return out


def render_html(meta: dict, fig: dict, flights: List[dict], headline: str, summary: List[str],
                outlook: List[str], png: Optional[bytes], extra: Optional[List[str]] = None) -> str:
    st = meta['station'] or 'OpenWXSDR'
    k = [
        (fig['sondes'], 'radiosondes'),
        (len(fig['types']), 'sonde types'),
        (fig['n_freqs'], 'frequencies'),
        (len(fig['flagged']), 'flagged candidates'),
        (len(fig['signals']), 'unexplained signals'),
        (f"{fig['max_alt']['max_alt']/1000:.1f} km" if fig['max_alt'] else '-', 'max altitude'),
        (f"{fig['max_range']['max_range_km']:.0f} km" if fig['max_range'] else '-', 'max range'),
    ]
    out = [f'<!doctype html><html lang="en"><head><meta charset="utf-8">'
           f'<meta name="viewport" content="width=device-width,initial-scale=1">'
           f'<title>SIGINT RX Report {_e(st)} {_e(meta["end_s"])}</title><style>{CSS}</style></head><body><div class="wrap">',
           f'<header>{_logo_html()}<div><h1>{_e(meta.get("title") or "Signal Intelligence RX Report")}</h1><div class="sub">{_e(st)} &middot; '
           f'{_e(meta["start_s"])} &ndash; {_e(meta["end_s"])} UTC &middot; {_e(meta["interval_text"])}'
           f'{" &middot; manual" if meta.get("manual") else ""}</div></div></header>',
           '<div class="kpis">' + ''.join(f'<div class="kpi"><b>{_e(v)}</b><span>{_e(t)}</span></div>' for v, t in k)
           + '</div><div style="height:18px"></div>']
    # Summary
    out.append(f'<div class="card summary"><h2>Summary</h2><p class="headline">{_e(headline)}</p>'
               + ''.join(f'<p>{_e(p)}</p>' for p in summary) + '</div>')
    out.extend(extra or [])
    # Sonde types
    rows = []
    n = fig['flights'] or 1
    by_type = defaultdict(list)
    for r in flights:
        by_type[type_of(r)].append(r)
    for t, c in fig['types'].items():
        fr = sorted({f for r in by_type[t] for f in (r.get('freqs_mhz') or [])[:1]})
        ma = max((r['max_alt'] for r in by_type[t] if r.get('max_alt') is not None), default=None)
        rows.append(f'<tr><td><b>{_e(t)}</b></td><td class="n">{c}</td><td><span class="bar" style="width:{max(4, int(200 * c / n))}px"></span> '
                    f'{_pct(c, n)} %</td><td>{_e(", ".join(f"{x:.3f}" for x in fr[:6]))}{" ..." if len(fr) > 6 else ""}</td><td class="n">{_m(ma)}</td></tr>')
    out.append('<div class="card"><h2>Received radiosondes by type</h2><div class="scroll"><table><thead><tr><th>Type</th><th>Flights</th>'
               '<th>Share</th><th>Frequencies (MHz)</th><th>Max altitude</th></tr></thead><tbody>'
               + (''.join(rows) or '<tr><td colspan="5" class="mute">No sonde decoded in this interval.</td></tr>')
               + '</tbody></table></div>')
    if fig['flights']:
        out.append('<h2 style="margin-top:18px">Sondes per hour of first reception (UTC)</h2>' + _hours_svg(fig['hours']))
        if len(fig['days']) > 1:
            out.append('<p class="mute">Per day: ' + _e(', '.join(f'{d[5:]}: {c}' for d, c in fig['days'].items())) + '</p>')
    out.append('</div>')
    # Frequencies
    rows = []
    for r in sorted(fig['freqs'], key=lambda x: (-x['flights'], x['freq_mhz'])):
        types = ', '.join(f'{t} ({c})' if c > 1 else t for t, c in r['types'].items())
        flag = []
        if r['flagged']:
            flag.append(f'<span class="tag amber">{r["flagged"]} flagged</span>')
        if r['signals']:
            flag.append(f'<span class="tag grey">{r["signals"]} unexplained</span>')
        rows.append(f'<tr><td><b>{r["freq_mhz"]:.3f}</b></td><td class="n">{r["flights"]}</td><td>{_e(types)}</td>'
                    f'<td>{_utc(r["first"], "%m-%d %H:%M")}</td><td>{_utc(r["last"], "%m-%d %H:%M")}</td>'
                    f'<td class="n">{_db(r["max_snr"])}</td><td>{" ".join(flag)}</td></tr>')
    out.append('<div class="card"><h2>Frequencies used</h2><div class="scroll"><table><thead><tr><th>MHz</th><th>Flights</th>'
               '<th>Types</th><th>First (UTC)</th><th>Last (UTC)</th><th>Best SNR</th><th>Notes</th></tr></thead><tbody>'
               + (''.join(rows) or '<tr><td colspan="7" class="mute">No frequencies in use.</td></tr>') + '</tbody></table></div>'
               + (('<h2 style="margin-top:18px">Received frequencies (MHz)</h2>' + _freq_svg(flights, meta['end']))
                  if fig['freqs'] else '') + '</div>')
    # Waterfall
    if png:
        img, mime = compact_image(png)
        out.append('<div class="card"><h2>Latest 24 h band waterfall</h2>'
                   f'<img class="wf" alt="24 h band waterfall" src="data:{mime};base64,{base64.b64encode(img).decode("ascii")}">'
                   f'<p class="mute">24 h until {_e(meta["wf_until_s"])} UTC, newest line on top, magenta lines = decoded sondes.</p></div>')
    else:
        out.append('<div class="card"><h2>Latest 24 h band waterfall</h2><p class="mute">No band waterfall data '
                   '(detection.spectrum_history needs the owxrx receiver).</p></div>')
    # Candidates
    cand = fig['flagged']
    rows = []
    for r in cand:
        lab, col = DEP_LABEL.get(r.get('deployment'), ('-', 'grey'))
        ind = '; '.join(v for kk, v in (r.get('indicators') or {}).items())
        notes = '; '.join((r.get('variant') or {}).get('notes') or [])
        rows.append(f'<tr><td>{_utc(r["first_t"])}</td><td><b>{_e(r["serial"])}</b></td><td>{_e(type_of(r))}</td>'
                    f'<td>{_m(r.get("first_alt"))} / {_m(r.get("max_alt"))}</td><td><span class="tag {col}">{lab}</span>'
                    f'{" " + _e(r.get("confidence")) if r.get("confidence") else ""}</td><td>{_e(ind or notes)}</td>'
                    f'<td>{_e(r.get("confirmation"))}{(" - " + _e(r["note"])) if r.get("note") else ""}</td></tr>')
    out.append('<div class="card"><h2>Unidentified &amp; special candidates</h2><div class="scroll"><table><thead><tr>'
               '<th>First heard (UTC)</th><th>Serial</th><th>Type</th><th>First / max alt</th><th>Deployment</th>'
               '<th>Indicators / notes</th><th>Confirmation</th></tr></thead><tbody>'
               + (''.join(rows) or '<tr><td colspan="7" class="mute">No flagged flights in this interval.</td></tr>')
               + '</tbody></table></div>')
    rows = []
    for s in sorted(fig['signals'], key=lambda x: x['first'])[:200]:
        what = ('undecoded ' + (s.get('family') or 'sonde') + ' framing' if s.get('kind') == 'framing_no_decode'
                else ('undecoded carrier' if s.get('source') == 'channel' else 'carrier without sonde'))
        lvl = (f"SNR {s['max_snr']:.1f} dB" if s.get('max_snr') is not None else
               (f"{s['max_db']} dB" if s.get('max_db') is not None else '-'))
        rows.append(f'<tr><td>{_utc(s["first"])}</td><td><b>{s["freq_hz"]/1e6:.3f}</b></td><td>{_e(s.get("source"))}</td>'
                    f'<td>{_e(what)}</td><td class="n">{_dur(s.get("duration_s"))}</td><td>{_e(lvl)}</td><td class="n">{s.get("sightings", 1)}</td></tr>')
    out.append('<h2 style="margin-top:18px">Unexplained signals</h2><div class="scroll"><table><thead><tr><th>First (UTC)</th><th>MHz</th>'
               '<th>Source</th><th>What</th><th>Duration</th><th>Level</th><th>Seen</th></tr></thead><tbody>'
               + (''.join(rows) or '<tr><td colspan="7" class="mute">None.</td></tr>') + '</tbody></table></div></div>')
    # Outlook
    out.append('<div class="card"><h2>Outlook &amp; observation settings for the next interval</h2><ul class="tips">'
               + ''.join(f'<li>{_e(t)}</li>' for t in outlook) + '</ul></div>')
    # All flights
    rows = []
    for r in flights:
        lab, col = DEP_LABEL.get(r.get('deployment'), ('-', 'grey'))
        rows.append(f'<tr><td>{_utc(r["first_t"])}</td><td>{_e(r["serial"])}</td><td>{_e(type_of(r))}</td>'
                    f'<td>{_e(", ".join(f"{x:.3f}" for x in (r.get("freqs_mhz") or [])[:2]))}</td>'
                    f'<td class="n">{_m(r.get("first_alt"))}</td><td class="n">{_m(r.get("max_alt"))}</td>'
                    f'<td class="n">{_km(r.get("max_range_km"))}</td>'
                    f'<td class="n">{_dur(r.get("duration_s"))}</td><td><span class="tag {col}">{lab}</span></td></tr>')
    out.append('<div class="card"><h2>All flights</h2><div class="scroll"><table><thead><tr><th>First heard (UTC)</th><th>Serial</th>'
               '<th>Type</th><th>MHz</th><th>First alt</th><th>Max alt</th><th>Range</th><th>Duration</th><th>Deployment</th>'
               '</tr></thead><tbody>' + (''.join(rows) or '<tr><td colspan="9" class="mute">None.</td></tr>')
               + '</tbody></table></div>'
               + (('<h2 style="margin-top:18px">Radar chart of all flights</h2>' + _radar_svg(flights, meta.get('station_pos') or {}))
                  if flights else '') + '</div>')
    out.append(f'<footer>OpenWXSDR {_e(meta["version"])} &middot; generated {_e(meta["generated_s"])} UTC &middot; '
               'summary and outlook composed locally from the measured data (no cloud service)</footer></div></body></html>')
    return ''.join(out)


# --- service ------------------------------------------------------------------------------

class ReportService:
    def __init__(self, config: dict, history_getter: Optional[Callable[[], object]] = None,
                 logger: Optional[logging.Logger] = None):
        self.config = config or {}
        self.logger = logger or logging.getLogger('SigintReport')
        rc = report_config(self.config)
        self.enabled = rc['enabled']
        self.hours = rc['hours']
        self.summary_enabled = rc['summary']
        self.period = summary_period(self.hours)
        self.dir = _abs('data/reports')
        u = ((self.config.get('detection', {}) or {}).get('unidentified', {}) or {})
        self.log_dir = _abs(str(u.get('log_dir') or 'data/logs'))
        self.history_getter = history_getter
        self._fallback_history = None
        self._lock = threading.Lock()
        self._thread: Optional[threading.Thread] = None
        self._stop = threading.Event()
        self.job = {'running': False, 'error': None, 'file': None, 'started': None}

    # schedule ---------------------------------------------------------------------------
    def _state_path(self) -> str:
        return os.path.join(self.dir, 'state.json')

    def _load_state(self) -> dict:
        try:
            with open(self._state_path(), 'r', encoding='utf-8') as f:
                return json.load(f) or {}
        except (OSError, ValueError):
            return {}

    def _save_state(self, st: dict):
        try:
            os.makedirs(self.dir, exist_ok=True)
            tmp = self._state_path() + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                json.dump(st, f)
            os.replace(tmp, self._state_path())
        except OSError as e:
            self.logger.warning(f'SIGINT report: cannot write state: {e}')

    def boundary(self, now: float) -> float:
        """Latest report end <= now: UTC midnight (every interval) or Monday 00:00 UTC."""
        day0 = (int(now) // 86400) * 86400
        if self.hours == WEEK_H:
            wd = datetime.fromtimestamp(day0, tz=timezone.utc).weekday()
            return day0 - wd * 86400
        step = self.hours // 24
        days = day0 // 86400
        return (days - days % step) * 86400

    def next_due(self, now: Optional[float] = None) -> Optional[float]:
        if not self.enabled:
            return None
        now = now or time.time()
        st = self._load_state()
        last = st.get('last_end')
        b = self.boundary(now)
        if last is None or st.get('hours') != self.hours:
            return b + self.hours * 3600 + SETTLE_S
        if b > last:
            return b + SETTLE_S
        return last + self.hours * 3600 + SETTLE_S

    def next_summary_due(self, now: Optional[float] = None) -> Optional[float]:
        if not self.summary_enabled:
            return None
        now = now or time.time()
        last = self._load_state().get('summary_last_end') or summary_boundary(self.period, now)
        b = summary_boundary(self.period, now)
        if b > last:
            return b + SETTLE_S
        # The next boundary after 'last'.
        nxt = summary_boundary(self.period, last + (32 if self.period == 'month' else 7) * 86400 + 3600)
        return nxt + SETTLE_S

    def start(self):
        if not (self.enabled or self.summary_enabled) or (self._thread and self._thread.is_alive()):
            return
        st = self._load_state()
        if self.enabled and (st.get('last_end') is None or st.get('hours') != self.hours):
            # First run (or interval changed): the first report ends at the next boundary.
            st.update(last_end=self.boundary(time.time()), hours=self.hours)
        if self.summary_enabled and (st.get('summary_last_end') is None or st.get('summary_period') != self.period):
            st.update(summary_last_end=summary_boundary(self.period, time.time()), summary_period=self.period)
        self._save_state(st)
        self._thread = threading.Thread(target=self._loop, name='SigintReport', daemon=True)
        self._thread.start()
        if self.enabled:
            self.logger.info(f'SIGINT report: automatic {interval_label(self.hours)} reports, next '
                             f'{_utc(self.next_due() or 0)} UTC')
        if self.summary_enabled:
            self.logger.info(f'SIGINT report: {self.period}ly summary, next {_utc(self.next_summary_due() or 0)} UTC')

    def stop(self):
        self._stop.set()

    def _loop(self):
        while not self._stop.wait(60):
            try:
                now = time.time()
                st = self._load_state()
                b = self.boundary(now - SETTLE_S)
                last = st.get('last_end') or 0
                if self.enabled and b > last and now >= b + SETTLE_S and not self.job['running']:
                    self._run(b, self.hours, manual=False)
                    st = self._load_state()
                    st.update(last_end=b, hours=self.hours)
                    self._save_state(st)
                # The summary after the report of the same midnight (it lists it).
                sb = summary_boundary(self.period, now - SETTLE_S)
                slast = st.get('summary_last_end') or 0
                if self.summary_enabled and sb > slast and now >= sb + SETTLE_S and not self.job['running']:
                    self._run(sb, 0, manual=False, period=self.period)
                    st = self._load_state()
                    st.update(summary_last_end=sb, summary_period=self.period)
                    self._save_state(st)
            except Exception as e:
                self.logger.error(f'SIGINT report: {e}', exc_info=True)

    # generation -------------------------------------------------------------------------
    def generate_async(self, hours: Optional[int] = None) -> bool:
        """hours: 24/48/72/weekly, or 'summary-week' / 'summary-month' (period up to now)."""
        if self.job['running']:
            return False
        s = str(hours or '').strip().lower()
        if s in ('summary-week', 'summary-month', 'summary'):
            period = s.split('-', 1)[1] if '-' in s else self.period
            args = (time.time(), 0, True, period)
        else:
            args = (time.time(), parse_interval(hours) if hours else self.hours, True)
        threading.Thread(target=self._run, args=args, daemon=True, name='SigintReportManual').start()
        return True

    def _history(self):
        h = None
        if self.history_getter:
            try:
                h = self.history_getter()
            except Exception:
                h = None
        if h is None:
            if self._fallback_history is None:
                try:
                    from ..sdr.spectrum_history import SpectrumHistory
                    self._fallback_history = SpectrumHistory(self.config, self.logger)
                except Exception as e:
                    self.logger.debug(f'SIGINT report: no spectrum history: {e}')
                    self._fallback_history = False
            h = self._fallback_history or None
        return h

    def _run(self, end: float, hours: int, manual: bool, period: Optional[str] = None):
        self.job = {'running': True, 'error': None, 'file': None, 'started': time.time()}
        try:
            name = self.generate_summary(end, period, manual) if period else self.generate(end, hours, manual)
            self.job.update(running=False, file=name)
        except Exception as e:
            self.logger.error(f'SIGINT report failed: {e}', exc_info=True)
            self.job.update(running=False, error=str(e))

    def generate_summary(self, end: float, period: str = 'week', manual: bool = False,
                         seed: Optional[int] = None) -> str:
        """Weekly or monthly roll-up (manual: the last 7 days / the calendar month so far)."""
        if manual:
            start = end - 7 * 86400 if period == 'week' else summary_boundary('month', end)
            if end - start < 86400:
                start = end - 86400
        else:
            start = summary_start(period, end)
        return self.generate(end, max(1, int(round((end - start) / 3600))), manual, seed, start=start, period=period)

    def generate(self, end: float, hours: int, manual: bool = False, seed: Optional[int] = None,
                 start: Optional[float] = None, period: Optional[str] = None) -> str:
        from .. import __version__
        from .service import get_analysis
        start = end - hours * 3600 if start is None else start
        a = get_analysis(self.config)
        station = self.config.get('station', {}) or {}
        campaigns = a.campaigns()
        flights = collect_flights(self.log_dir, start, end, a.cfg, station, campaigns, dict(a.confirmations))
        signals = [s for s in a.signals.list(start) if s.get('first', 0) <= end and not s.get('blacklisted')]
        fig = compute_figures(flights, signals, start, end)
        png = None
        wf_until = end
        try:
            png = waterfall_png(self._history(), wf_until)
        except Exception as e:
            self.logger.warning(f'SIGINT report: waterfall failed: {e}')
        span_word = {24: 'day', 48: 'two days', 72: 'three days', WEEK_H: 'week'}.get(hours, f'{hours} hours')
        if period:
            span_word = period
        meta = {
            'station': str(station.get('callsign') or ''),
            'station_pos': {'lat': station.get('lat'), 'lon': station.get('lon')},
            'start': start, 'end': end, 'hours': hours,
            'start_s': _utc(start), 'end_s': _utc(end), 'wf_until_s': _utc(wf_until),
            'generated_s': _utc(time.time()),
            'interval_text': {24: '24 h report', 48: '48 h report', 72: '72 h report', WEEK_H: 'weekly report'}.get(hours, f'{hours} h report'),
            'span_word': span_word, 'manual': manual, 'version': __version__, 'waterfall': png is not None,
        }
        extra = None
        if period:
            label = 'Weekly' if period == 'week' else 'Monthly'
            meta['title'] = f'Signal Intelligence {label} Summary'
            meta['interval_text'] = (f'{label.lower()} summary' if not manual else
                                     f'{label.lower()} summary (so far)')
            reports = [r for r in self.list() if r.get('kind', 'report') == 'report'
                       and start < r.get('end', 0) <= end]
            extra = summary_sections(meta, fig, reports)
        prev = self._previous(end, 'summary' if period else 'report', period)
        nar = Narrator(fig, meta, prev, seed)
        headline = nar.headline()
        summary = nar.summary()
        outlook = nar.outlook(campaigns)
        doc = render_html(meta, fig, flights, headline, summary, outlook, png, extra)
        base = (f'sigint_summary_{_utc(end, "%Y%m%d-%H%M")}Z_{period}' if period else
                f'sigint_report_{_utc(end, "%Y%m%d-%H%M")}Z_{interval_label(hours)}')
        os.makedirs(self.dir, exist_ok=True)
        path = os.path.join(self.dir, base + '.html')
        with open(path + '.tmp', 'w', encoding='utf-8') as f:
            f.write(doc)
        os.replace(path + '.tmp', path)
        info = {
            'file': base + '.html', 'start': start, 'end': end, 'hours': hours, 'manual': manual,
            'kind': 'summary' if period else 'report', 'period': period,
            'generated': round(time.time()), 'headline': headline, 'sondes': fig['sondes'], 'flights': fig['flights'],
            'types': fig['types'], 'frequencies': fig['n_freqs'], 'flagged': len(fig['flagged']),
            'dropsonde': len(fig['dropsonde']), 'special': len(fig['special']), 'signals': len(fig['signals']),
            'waterfall': png is not None,
        }
        with open(os.path.join(self.dir, base + '.json'), 'w', encoding='utf-8') as f:
            json.dump(info, f)
        self.logger.info(f'SIGINT report written: {path} ({fig["sondes"]} sondes, {len(fig["flagged"])} flagged)')
        try:
            from ..event_log import get_event_log
            get_event_log(self.config).add('report', 'SIGINT RX summary ready' if period else 'SIGINT RX report ready',
                                           f'{meta["interval_text"]} {meta["start_s"]} - {meta["end_s"]} UTC: {headline}',
                                           'info', file=base + '.html')
        except Exception:
            pass
        return base + '.html'

    def _previous(self, end: float, kind: str = 'report', period: Optional[str] = None) -> Optional[dict]:
        best = None
        for r in self.list():
            if r.get('kind', 'report') != kind or (period and r.get('period') != period):
                continue
            if r.get('end', 0) < end - 60 and not r.get('manual'):
                if best is None or r['end'] > best['end']:
                    best = r
        return best

    def list(self) -> List[dict]:
        out = []
        for p in glob.glob(os.path.join(self.dir, 'sigint_report_*.json')) + \
                glob.glob(os.path.join(self.dir, 'sigint_summary_*.json')):
            try:
                with open(p, 'r', encoding='utf-8') as f:
                    info = json.load(f)
                if os.path.exists(os.path.join(self.dir, info.get('file', ''))):
                    out.append(info)
            except (OSError, ValueError):
                continue
        out.sort(key=lambda r: (r.get('end', 0), r.get('generated', 0)), reverse=True)
        return out

    def path_of(self, name: str) -> Optional[str]:
        if not NAME_RE.fullmatch(name or ''):
            return None
        p = os.path.join(self.dir, name)
        return p if os.path.exists(p) else None

    def status(self) -> dict:
        return {'enabled': self.enabled, 'hours': self.hours, 'interval': interval_label(self.hours),
                'next_due': self.next_due(), 'summary_enabled': self.summary_enabled, 'summary_period': self.period,
                'next_summary_due': self.next_summary_due(), 'job': self.job, 'reports': self.list()[:80]}


_instance: Optional[ReportService] = None
_ilock = threading.Lock()


def reset_report_service() -> None:
    """Stop the scheduler and forget the instance (Android: gateway restart in
    the same process; the next get_report_service() uses the new config)."""
    global _instance
    with _ilock:
        if _instance is not None:
            _instance.stop()
        _instance = None


def get_report_service(config: Optional[dict] = None, history_getter=None) -> ReportService:
    global _instance
    with _ilock:
        if _instance is None:
            _instance = ReportService(config or {}, history_getter)
        elif history_getter is not None and _instance.history_getter is None:
            _instance.history_getter = history_getter
        return _instance
