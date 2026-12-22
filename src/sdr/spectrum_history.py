#!/usr/bin/env python3
"""
OpenWXSDR2 - 24 h band waterfall (spectrum history)
===================================================

Once a minute one line of the whole band (default 400-406 MHz) in a 10 kHz
raster: each column is the mean over the minute of the strongest owxrx
spectrum bin inside that 10 kHz. With detection.band_sweep the line fills
from the segments visited in that minute; with several SDRs each column takes
the strongest receiver. Window edges (RTL roll-off) and the DC spike are left
out. Columns no SDR saw in that minute stay empty.

Every decoded sonde of the minute is kept as a marker (frequency, type,
serial); the dashboard draws it twice as wide as the sonde's bandwidth.

Storage: data/spectrum_history/YYYYMMDD.bin (UTC day, int16 tenths of dB per
column) and YYYYMMDD.jsonl (markers). The dashboard shows the rolling last
24 h or one archived day; day files older than archive_days are removed.

Band sweep: a segment only fills the columns of its own core (the part of
the band nearest its centre). Overlapping windows used to be averaged, which
gave blocks at the window edges.

Display (flatten): 'auto' (default) shows the lines as dB above the local
noise floor: per line and 100 kHz block the noise floor (30th percentile) is
subtracted. Gain steps per hop or per minute and the RTL/Airspy roll-off then
no longer paint stripes and blocks; signals keep their SNR. Since 2.0.16.037
'auto' does this for every SDR (before: only while an SDR sweeps), so Airspy,
RTL-SDR and every gain look alike and match the network waterfall
(mqtt.openwx.de). false = absolute dBFS; stored data stay absolute (dBFS).
Colour range (dashboard slider, PNG): -7 dB black .. range_db white (default
25 dB, as the network waterfall); the last value used is kept in
data/waterfall/settings.json for the daily PNG.

Config (detection.spectrum_history):
    enabled: true, band_min_hz, band_max_hz, step_hz 10000, archive_days 7,
    flatten: auto
"""

from __future__ import annotations

import base64
import json
import logging
import os
import struct
import threading
import time
from array import array
from collections import deque
from datetime import datetime, timedelta, timezone
from typing import Dict, List, Optional, Sequence, Tuple

MAGIC = b'OWXH'
HEADER = struct.Struct('<4sHIIH')     # magic, version, low kHz, step Hz, columns
ROW_TIME = struct.Struct('<I')         # unix time of the minute
EMPTY = -32768                         # column without data (int16)
EDGE_TRIM = 0.05                       # left out at each window edge (RTL roll-off)
# Windows: OPENWXSDR_HOME (%ProgramData%\OpenWXSDR); Pi: the source tree
APP_ROOT = os.environ.get('OPENWXSDR_HOME') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DC_GAP_HZ = 5000                       # left out around the tuned centre (DC spike)
ROLLING_S = 24 * 3600
FLAT_BLOCK = 10                        # columns per noise-floor block (100 kHz at 10 kHz)
FLAT_PCT = 0.3                         # noise floor = this percentile of the block

# Occupied bandwidth per sonde type (Hz); the marker is drawn twice as wide.
SONDE_BANDWIDTH_HZ = {
    'RS41': 10000, 'RS92': 10000, 'DFM': 10000, 'M10': 20000, 'M20': 20000,
    'MRZ': 10000, 'IMET': 10000, 'MEISEI': 10000, 'PS15': 10000,
}
DEFAULT_BANDWIDTH_HZ = 10000


def sonde_bandwidth_hz(sonde_type: str) -> int:
    t = str(sonde_type or '').upper().replace('-', '')
    for key, bw in SONDE_BANDWIDTH_HZ.items():
        if t.startswith(key):
            return bw
    return DEFAULT_BANDWIDTH_HZ


def _hz(value, default: int) -> int:
    try:
        v = float(value)
    except (TypeError, ValueError):
        return default
    return int(round(v * 1e6)) if v < 10000 else int(round(v))


def history_config(config: dict) -> dict:
    det = (config.get('detection', {}) or {})
    h = det.get('spectrum_history', {})
    if not isinstance(h, dict):
        h = {'enabled': bool(h)}
    sw = det.get('band_sweep', {}) or {}
    if not isinstance(sw, dict):
        sw = {}
    low = _hz(h.get('band_min_hz', sw.get('band_min_hz', 400_000_000)), 400_000_000)
    high = _hz(h.get('band_max_hz', sw.get('band_max_hz', 406_000_000)), 406_000_000)
    step = max(1000, _hz(h.get('step_hz', 10000), 10000))
    if high <= low:
        low, high = 400_000_000, 406_000_000
    try:
        days = max(0, int(h.get('archive_days', 7)))
    except (TypeError, ValueError):
        days = 7
    return {
        'enabled': bool(h.get('enabled', True)),
        'low': low, 'high': high, 'step': step,
        'archive_days': days,
        # Absolute below the install folder: survives restart, reboot and an
        # update unpacked over it (the package carries no data/ folder).
        'dir': _abs(h.get('dir') or os.path.join('data', 'spectrum_history')),
        'png_dir': _abs(h.get('png_dir') or os.path.join('data', 'waterfall')),
        'autosave_png': bool(h.get('autosave_png', False)),
        'flatten': _flatten_mode(h.get('flatten', 'auto')),
    }


def _flatten_mode(v):
    if isinstance(v, str) and v.strip().lower() == 'auto':
        return 'auto'
    if isinstance(v, str):
        return v.strip().lower() in ('1', 'true', 'yes', 'on')
    return bool(v)


def _abs(path) -> str:
    path = str(path)
    return path if os.path.isabs(path) else os.path.join(APP_ROOT, path)


def _day_of(ts: float) -> str:
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime('%Y%m%d')


class SpectrumHistory:
    """Collects owxrx spectra into one band line per minute (thread-safe)."""

    def __init__(self, config: dict, logger: Optional[logging.Logger] = None):
        cfg = history_config(config)
        self.enabled = cfg['enabled']
        self.low = cfg['low']
        self.step = cfg['step']
        self.columns = max(1, (cfg['high'] - cfg['low']) // cfg['step'])
        self.high = self.low + self.columns * self.step
        self.archive_days = cfg['archive_days']
        self.dir = cfg['dir']
        self.png_dir = cfg['png_dir']
        self._settings_path = os.path.join(self.png_dir, 'settings.json')
        self.autosave_png = self._load_settings(cfg['autosave_png'])
        self.png_range_db = self._load_range()
        self.on_png_saved = None          # callback(filename, auto) for the event log
        self.on_line = None               # callback(t, row, markers) per finished minute (MQTT)
        self.station = ''                 # callsign and receiver names for the PNG title
        self.receivers: List[str] = []
        self.flatten_mode = cfg['flatten']   # 'auto', True or False
        self.sweeping = False                # set by the engine: an SDR sweeps the band
        self.breaks: List[int] = []          # columns where a sweep segment's core starts
        self._breaks_key = None
        self.logger = logger or logging.getLogger('SpectrumHistory')
        self._lock = threading.Lock()
        self._minute: Optional[int] = None
        self._acc: Dict[str, Tuple[List[float], List[int]]] = {}   # receiver -> (sum dB, count)
        self._sondes: Dict[str, list] = {}                          # serial -> [freq, type]
        self._rows: deque = deque()                                 # (t, array('h'), markers)
        self._encoded: Dict[int, tuple] = {}                        # t -> (lo dB, bytes, row)
        self._enc_lock = threading.Lock()                           # web requests run in parallel
        self._last_cleanup_day: Optional[str] = None
        if self.enabled:
            try:
                os.makedirs(self.dir, exist_ok=True)
            except OSError as e:
                self.logger.warning(f'Spectrum history: cannot create {self.dir}: {e}')
            self._load_rolling()

    # --- input ------------------------------------------------------------------

    def _learn_breaks(self, sweep: dict):
        key = (sweep.get('segments'), sweep.get('low'), sweep.get('high'))
        if key == self._breaks_key:
            return
        self._breaks_key = key
        n = int(sweep['segments'])
        low, high = float(sweep['low']), float(sweep['high'])
        self.breaks = sorted({int(round((low + k * (high - low) / n - self.low) / self.step))
                              for k in range(1, n)})

    @property
    def flatten(self) -> bool:
        return True if self.flatten_mode == 'auto' else bool(self.flatten_mode)

    def add_spectrum(self, receiver_id: str, spectrum: dict, center_hz: Optional[float] = None,
                     now: Optional[float] = None, sweep: Optional[dict] = None):
        """One owxrx status spectrum {'start', 'step', 'db'} of one receiver;
        sweep: the status' {'segments', 'low', 'high'} while it sweeps."""
        if not self.enabled:
            return
        db = spectrum.get('db') or []
        if not db:
            return
        try:
            start = float(spectrum.get('start', 0))
            bin_hz = float(spectrum.get('step', 0))
        except (TypeError, ValueError):
            return
        if bin_hz <= 0:
            return
        span = bin_hz * len(db)
        lo = start + EDGE_TRIM * span
        hi = start + span - EDGE_TRIM * span
        center = float(center_hz) if center_hz else start + span / 2
        core = _sweep_core(sweep)
        if core:
            # Only this segment's own share of the band, so every column
            # comes from one segment (and one gain) only.
            lo = max(lo, core[0])
            hi = min(hi, core[1])
            self._learn_breaks(sweep)
        peaks: Dict[int, float] = {}
        for i, v in enumerate(db):
            f = start + (i + 0.5) * bin_hz
            if f < lo or f > hi or abs(f - center) < DC_GAP_HZ or f < self.low or f >= self.high:
                continue
            try:
                v = float(v)
            except (TypeError, ValueError):
                continue
            col = int((f - self.low) // self.step)
            if col not in peaks or v > peaks[col]:
                peaks[col] = v
        if not peaks:
            return
        with self._lock:
            self._roll(now)
            sums, counts = self._acc.setdefault(receiver_id, ([0.0] * self.columns, [0] * self.columns))
            for col, v in peaks.items():
                sums[col] += v
                counts[col] += 1

    def add_sonde(self, freq_hz: float, sonde_type: str, serial: str, now: Optional[float] = None):
        """A decoded frame: marks the sonde in this minute's line."""
        if not self.enabled or not freq_hz:
            return
        key = str(serial or '') or f'{int(freq_hz)}'
        with self._lock:
            self._roll(now)
            self._sondes[key] = [int(freq_hz), str(sonde_type or '')]

    def tick(self, now: Optional[float] = None):
        """Closes the minute when it has passed (called every few seconds)."""
        if not self.enabled:
            return
        with self._lock:
            self._roll(now)

    # --- minute line --------------------------------------------------------------

    def _roll(self, now: Optional[float]):
        minute = int((now if now is not None else time.time()) // 60) * 60
        if self._minute is None:
            self._minute = minute
            return
        if minute == self._minute:
            return
        row = array('h', [EMPTY] * self.columns)
        has_data = False
        for sums, counts in self._acc.values():
            for c in range(self.columns):
                if counts[c]:
                    v = int(round(sums[c] / counts[c] * 10))
                    v = max(-32767, min(32767, v))
                    if row[c] == EMPTY or v > row[c]:
                        row[c] = v
                    has_data = True
        markers = [[f, t, s] for s, (f, t) in self._sondes.items()
                   if self.low <= f < self.high]
        t = self._minute
        day_changed = _day_of(minute) != _day_of(t)
        self._minute = minute
        self._acc = {}
        self._sondes = {}
        finished = _day_of(t) if day_changed and self.autosave_png else None
        if not has_data and not markers:
            self._start_autosave(finished)
            return
        self._rows.append((t, row, markers))
        cutoff = t - ROLLING_S
        while self._rows and self._rows[0][0] <= cutoff:
            self._rows.popleft()
        self._write(t, row, markers)
        cb = self.on_line
        if cb:
            try:
                cb(t, row, markers)
            except Exception as e:        # never break the waterfall for an output
                self.logger.debug(f'Spectrum line callback failed: {e}')
        self._start_autosave(finished)

    def _start_autosave(self, day: Optional[str]):
        # The UTC day just finished: save it as one PNG (background).
        if day:
            threading.Thread(target=self._autosave_day, args=(day,), daemon=True).start()

    def catch_up_autosave(self):
        """After a restart: yesterday's PNG if it was missed at midnight."""
        if not (self.enabled and self.autosave_png):
            return
        y = _day_of(time.time() - 86400)
        name = f'waterfall_{y[:4]}-{y[4:6]}-{y[6:]}.png'
        if os.path.exists(self._paths(y)[0]) and not os.path.exists(os.path.join(self.png_dir, name)):
            self._start_autosave(y)

    def flush(self):
        """Service stop: keep the minute collected so far."""
        if not self.enabled:
            return
        with self._lock:
            if self._minute is not None:
                self._roll(self._minute + 60)

    # --- PNG ------------------------------------------------------------------------

    def _load_settings(self, default: bool) -> bool:
        try:
            with open(self._settings_path, 'r', encoding='utf-8') as f:
                return bool(json.load(f).get('autosave_png', default))
        except (OSError, ValueError):
            return default

    def _load_range(self) -> float:
        try:
            with open(self._settings_path, 'r', encoding='utf-8') as f:
                return _range_db(json.load(f).get('range_db'))
        except (OSError, ValueError):
            return RANGE_DB_DEFAULT

    def set_autosave(self, on: bool):
        self.autosave_png = bool(on)
        self._save_settings()

    def set_png_range(self, range_db) -> float:
        r = _range_db(range_db)
        if r != self.png_range_db:
            self.png_range_db = r
            self._save_settings()
        return r

    def _save_settings(self):
        try:
            os.makedirs(self.png_dir, exist_ok=True)
            with open(self._settings_path, 'w', encoding='utf-8') as f:
                json.dump({'autosave_png': self.autosave_png, 'range_db': self.png_range_db}, f)
        except OSError as e:
            self.logger.warning(f'Spectrum history: cannot save {self._settings_path}: {e}')

    def _autosave_day(self, day: str):
        try:
            self.save_png(f'{day[:4]}-{day[4:6]}-{day[6:]}', auto=True)
        except Exception as e:
            self.logger.warning(f'Spectrum history: daily PNG failed: {e}')

    def save_png(self, day: Optional[str] = None, auto: bool = False, range_db=None) -> str:
        """Rolling last 24 h (day None) or one UTC day as PNG in png_dir;
        returns the file name."""
        from .waterfall_png import render
        now = int(time.time())
        if day:
            rows = self._read_day(day.replace('-', ''))
            top = int(datetime.strptime(day, '%Y-%m-%d').replace(tzinfo=timezone.utc).timestamp()) + 86400
            name = f'waterfall_{day}.png'
            title = f'OPENWXSDR 24H BAND WATERFALL{self._title_names()} {day} (UTC DAY)'
        else:
            cutoff = now - ROLLING_S
            with self._lock:
                rows = [r for r in self._rows if r[0] > cutoff]
            top = (now // 60) * 60 + 60
            stamp = datetime.fromtimestamp(now, tz=timezone.utc).strftime('%Y-%m-%d_%H%M')
            name = f'waterfall_{stamp}Z.png'
            title = f'OPENWXSDR 24H BAND WATERFALL{self._title_names()} UNTIL {stamp.replace("_", " ")} UTC'
        if self.flatten:
            rows = [(t, flatten_row(row, self.breaks), ms) for t, row, ms in rows]
        if range_db is not None:
            self.set_png_range(range_db)
        data = render(rows, self.low, self.high, self.step, top, title, sonde_bandwidth_hz,
                      relative=self.flatten, range_db=self.png_range_db)
        os.makedirs(self.png_dir, exist_ok=True)
        path = os.path.join(self.png_dir, name)
        tmp = path + '.tmp'
        with open(tmp, 'wb') as f:
            f.write(data)
        os.replace(tmp, path)
        self.logger.info(f'Spectrum history: saved {path}')
        if self.on_png_saved:
            try:
                self.on_png_saved(name, auto)
            except Exception:
                pass
        return name

    def _title_names(self) -> str:
        parts = [p for p in (self.station, ', '.join(self.receivers)) if p]
        return ''.join(f' - {p}' for p in parts)

    def png_files(self) -> List[str]:
        try:
            return sorted((n for n in os.listdir(self.png_dir) if n.endswith('.png')), reverse=True)
        except OSError:
            return []

    # --- files --------------------------------------------------------------------

    def _paths(self, day: str) -> Tuple[str, str]:
        return (os.path.join(self.dir, f'{day}.bin'), os.path.join(self.dir, f'{day}.jsonl'))

    def _header(self) -> bytes:
        return HEADER.pack(MAGIC, 1, self.low // 1000, self.step, self.columns)

    def _write(self, t: int, row: array, markers: list):
        day = _day_of(t)
        bin_path, marker_path = self._paths(day)
        try:
            new = not os.path.exists(bin_path)
            if not new:
                with open(bin_path, 'rb') as f:
                    if f.read(HEADER.size) != self._header():
                        # Band or raster changed: keep the old file aside.
                        os.replace(bin_path, bin_path + f'.{int(time.time())}.old')
                        new = True
            with open(bin_path, 'ab') as f:
                if new:
                    f.write(self._header())
                f.write(ROW_TIME.pack(t))
                f.write(row.tobytes() if _little_endian() else _swapped(row))
            if markers:
                with open(marker_path, 'a', encoding='utf-8') as f:
                    f.write(json.dumps({'t': t, 's': markers}, separators=(',', ':')) + '\n')
        except OSError as e:
            self.logger.warning(f'Spectrum history: cannot write {bin_path}: {e}')
        if day != self._last_cleanup_day:
            self._last_cleanup_day = day
            self._cleanup(day)

    def _cleanup(self, today: str):
        """Day files older than archive_days (at least yesterday is kept)."""
        keep = max(1, self.archive_days)
        oldest = (datetime.strptime(today, '%Y%m%d') - timedelta(days=keep)).strftime('%Y%m%d')
        try:
            for name in os.listdir(self.dir):
                day = name.split('.', 1)[0]
                if len(day) == 8 and day.isdigit() and day < oldest:
                    os.remove(os.path.join(self.dir, name))
                    self.logger.info(f'Spectrum history: removed {name} (older than {keep} days)')
        except OSError as e:
            self.logger.warning(f'Spectrum history: cleanup failed: {e}')

    def _read_day(self, day: str) -> List[tuple]:
        bin_path, marker_path = self._paths(day)
        rows: List[tuple] = []
        markers: Dict[int, list] = {}
        try:
            with open(marker_path, 'r', encoding='utf-8') as f:
                for line in f:
                    try:
                        m = json.loads(line)
                        markers[int(m['t'])] = m.get('s') or []
                    except (ValueError, KeyError, TypeError):
                        continue
        except OSError:
            pass
        try:
            with open(bin_path, 'rb') as f:
                if f.read(HEADER.size) != self._header():
                    return []
                size = ROW_TIME.size + 2 * self.columns
                while True:
                    rec = f.read(size)
                    if len(rec) < size:
                        break
                    t = ROW_TIME.unpack_from(rec)[0]
                    row = array('h')
                    row.frombytes(rec[ROW_TIME.size:])
                    if not _little_endian():
                        row.byteswap()
                    rows.append((t, row, markers.get(t, [])))
        except OSError:
            pass
        return rows

    def _load_rolling(self):
        now = time.time()
        rows = self._read_day(_day_of(now - 86400)) + self._read_day(_day_of(now))
        cutoff = now - ROLLING_S
        self._rows = deque(r for r in rows if r[0] > cutoff)
        if self._rows:
            self.logger.info(f'Spectrum history: {len(self._rows)} lines of the last 24 h loaded')

    # --- output ---------------------------------------------------------------------

    def days(self) -> List[str]:
        try:
            names = os.listdir(self.dir)
        except OSError:
            return []
        out = sorted({n[:8] for n in names if n.endswith('.bin') and n[:8].isdigit()}, reverse=True)
        return [f'{d[:4]}-{d[4:6]}-{d[6:]}' for d in out]

    def query(self, day: Optional[str] = None, since: Optional[int] = None) -> dict:
        """Rolling 24 h (day None) or one UTC day 'YYYY-MM-DD'; since: only
        lines newer than this unix time (the dashboard's refresh)."""
        if day:
            rows = self._read_day(day.replace('-', ''))
            mode = 'day'
        else:
            cutoff = time.time() - ROLLING_S
            with self._lock:
                rows = [r for r in self._rows if r[0] > cutoff]
            mode = 'rolling'
        if since:
            rows = [r for r in rows if r[0] > int(since)]
        los = []
        data = bytearray()
        flat = self.flatten
        if day:
            for t, row, _ in rows:
                enc = _encode(flatten_row(row, self.breaks) if flat else row)
                los.append(enc[0])
                data += enc[1]
        else:
            with self._enc_lock:
                for t, row, _ in rows:
                    enc = self._encoded.get(t)
                    if enc is None or enc[2] is not row or enc[3] != flat:
                        enc = self._encoded[t] = _encode(flatten_row(row, self.breaks) if flat else row) + (row, flat)
                    los.append(enc[0])
                    data += enc[1]
                if not since:
                    keep = {r[0] for r in rows}
                    for t in [t for t in self._encoded if t not in keep]:
                        del self._encoded[t]
        markers = []
        for t, _, ms in rows:
            for f, typ, serial in ms:
                markers.append({'t': t, 'freq_hz': f, 'type': typ, 'serial': serial,
                                'bw_hz': sonde_bandwidth_hz(typ)})
        return {
            'enabled': self.enabled,
            'mode': mode,
            'day': day or None,
            'low_mhz': self.low / 1e6,
            'high_mhz': self.high / 1e6,
            'step_khz': self.step / 1000.0,
            'columns': self.columns,
            'times': [r[0] for r in rows],
            'lo_db': los,                # per line
            'relative': flat,            # dB above the noise floor (flatten) instead of dBFS
            'db_step': 0.5,              # cell value v>0: lo_db[line] + (v-1) * db_step; 0 = no data
            'data_b64': base64.b64encode(bytes(data)).decode('ascii'),
            'markers': markers,
            'days': self.days(),
            'now': int(time.time()),
            'autosave_png': self.autosave_png,
            'png_files': self.png_files()[:20],
        }


def _sweep_core(sweep) -> Optional[Tuple[float, float]]:
    """A sweep segment's own share of the band (Hz): segment k of n covers
    low + k * (high - low) / n up to the next one. None = no sweep."""
    if not isinstance(sweep, dict):
        return None
    try:
        # 2.0.18.005 sweep focus (mode dynamic / ai): on a focus centre the
        # SDR receives that window's core, whatever segment it is nearest.
        if sweep.get('focus_high') and float(sweep['focus_high']) > float(sweep.get('focus_low', 0)):
            return float(sweep['focus_low']), float(sweep['focus_high'])
        n = int(sweep.get('segments') or 0)
        k = int(sweep.get('segment', -1))
        low, high = float(sweep.get('low', 0)), float(sweep.get('high', 0))
    except (TypeError, ValueError):
        return None
    if n < 2 or not 0 <= k < n or high <= low:
        return None
    w = (high - low) / n
    return low + k * w, low + (k + 1) * w


def _pct(vals: list, p: float) -> int:
    vals = sorted(vals)
    return vals[min(len(vals) - 1, int(len(vals) * p))]


def _blocks(n: int, breaks: Sequence[int]):
    """Column ranges of about FLAT_BLOCK that never cross a sweep segment edge."""
    edges = [0] + [b for b in sorted(breaks) if 0 < b < n] + [n]
    for a, z in zip(edges, edges[1:]):
        parts = max(1, round((z - a) / FLAT_BLOCK))
        for i in range(parts):
            yield a + (z - a) * i // parts, a + (z - a) * (i + 1) // parts


RANGE_DB_DEFAULT = 25.0


def _range_db(v) -> float:
    """Colour range 10..60 dB (dashboard slider); anything else = default."""
    try:
        v = float(v)
    except (TypeError, ValueError):
        return RANGE_DB_DEFAULT
    return min(60.0, max(10.0, v)) if v == v else RANGE_DB_DEFAULT


def flatten_row(row: array, breaks: Sequence[int] = ()) -> array:
    """A line as dB above its local noise floor (tenths): each block of about
    FLAT_BLOCK columns (split at the sweep segment edges) minus its FLAT_PCT
    percentile. Empty columns stay empty."""
    vals = [v for v in row if v != EMPTY]
    if len(vals) < 3:
        return row
    row_floor = _pct(vals, FLAT_PCT)
    out = array('h', row)
    n = len(row)
    for b, e in _blocks(n, breaks):
        block = [v for v in row[b:e] if v != EMPTY]
        if not block:
            continue
        floor = _pct(block, FLAT_PCT) if len(block) >= 4 else row_floor
        for c in range(b, e):
            v = row[c]
            if v != EMPTY:
                out[c] = max(-32767, min(32767, v - floor))
    return out


def relative_u8(row: array, breaks: Sequence[int] = ()) -> bytes:
    """A line as dB above its local noise floor, one byte per column:
    0 = no data, v = 1 + 2 * dB (0.5 dB steps, 0..126.5 dB). Used for the
    network waterfall (MQTT): every gateway is on the same scale whatever
    its SDR, gain or calibration."""
    flat = flatten_row(row, breaks)
    return bytes(0 if v == EMPTY else 1 + max(0, min(253, (v + 2) // 5)) for v in flat)


def _encode(row: array) -> Tuple[float, bytes]:
    """One line as bytes: 0 = no data, v = lo + (v-1) * 0.5 dB."""
    vals = [v for v in row if v != EMPTY]
    if not vals:
        return 0.0, bytes(len(row))
    lo = min(vals)
    return lo / 10.0, bytes(0 if v == EMPTY else min(255, 1 + (v - lo + 2) // 5) for v in row)


def _little_endian() -> bool:
    return array('h', [1]).tobytes()[0] == 1


def _swapped(row: array) -> bytes:
    r = array('h', row)
    r.byteswap()
    return r.tobytes()
