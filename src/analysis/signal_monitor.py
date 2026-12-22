#!/usr/bin/env python3
"""
OpenWXSDR2 - unexplained signals (carriers no decoder explains)
===============================================================

Two independent sources, so a decoder failure never makes the evidence
disappear:

1. owxrx channels (ChannelTracker): the scan opened a channel on a carrier
   but no frame was ever accepted. 'sync words' > 0 means the framing of a
   known family was found but the decoder rejected every frame - the most
   interesting case (unknown variant of a known family, encrypted payload,
   RD41, ...). Fed from every owxrx status line.

2. The band waterfall (SpectrumScanner): columns well above the local noise
   floor for several minutes with no decoded sonde nearby. Catches carriers
   outside an SDR window, below the scan threshold, in a sweep segment or on
   a blacklisted frequency. Fed from the spectrum_history minute lines.

Results: data/analysis/signals.jsonl (one record per signal).
"""

from __future__ import annotations

import json
import logging
import os
import threading
import time
from typing import Callable, Dict, List, Optional

MERGE_HZ = 10000          # same signal: within 10 kHz ...
MERGE_S = 15 * 60         # ... and within 15 min of the last sighting


class SignalStore:
    """Unexplained signal records, persisted as JSON lines (rewritten when
    a record is extended)."""

    MAX = 3000

    def __init__(self, path: str, logger: Optional[logging.Logger] = None):
        self.path = path
        self.logger = logger or logging.getLogger('SignalStore')
        self._lock = threading.Lock()
        self.records: List[dict] = []
        self._next = 1
        try:
            with open(path, 'r', encoding='utf-8') as f:
                for line in f:
                    try:
                        self.records.append(json.loads(line))
                    except ValueError:
                        continue
        except OSError:
            pass
        if self.records:
            self._next = max(int(r.get('id', 0)) for r in self.records) + 1

    def _save(self):
        try:
            os.makedirs(os.path.dirname(self.path), exist_ok=True)
            tmp = self.path + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                for r in self.records[-self.MAX:]:
                    f.write(json.dumps(r, separators=(',', ':')) + '\n')
            os.replace(tmp, self.path)
        except OSError as e:
            self.logger.warning(f'Signals: cannot write {self.path}: {e}')

    def add(self, rec: dict) -> (dict, bool):
        """Merges into a recent record of the same source and frequency;
        returns (record, is_new)."""
        with self._lock:
            for r in reversed(self.records[-200:]):
                if r['source'] == rec['source'] and abs(r['freq_hz'] - rec['freq_hz']) <= MERGE_HZ \
                        and rec['first'] - r['last'] <= MERGE_S:
                    r['last'] = max(r['last'], rec['last'])
                    r['duration_s'] = round(r['last'] - r['first'], 1)
                    r['sightings'] = r.get('sightings', 1) + 1
                    for k in ('max_snr', 'max_db', 'sync_words'):
                        if rec.get(k) is not None:
                            r[k] = max(r.get(k) or 0, rec[k])
                    self._save()
                    return r, False
            rec['id'] = self._next
            self._next += 1
            rec.setdefault('sightings', 1)
            rec['duration_s'] = round(rec['last'] - rec['first'], 1)
            self.records.append(rec)
            if len(self.records) > self.MAX + 300:
                self.records = self.records[-self.MAX:]
            self._save()
            return rec, True

    def annotate(self, freq_hz: int, first: float, last: float, **fields) -> int:
        """Adds fields to the records of this frequency (+-15 kHz) that overlap
        first..last (+-15 min), e.g. modulation='none' after an IQ analysis."""
        n = 0
        with self._lock:
            for r in self.records:
                if abs(int(r.get('freq_hz') or 0) - int(freq_hz)) <= 15000 and \
                        r['first'] - MERGE_S <= last and r['last'] + MERGE_S >= first:
                    r.update(fields)
                    n += 1
            if n:
                self._save()
        return n

    def recent_count(self, freq_hz: int, within_s: float, now: float) -> int:
        with self._lock:
            return sum(1 for r in self.records if abs(r['freq_hz'] - freq_hz) <= MERGE_HZ
                       and now - r['last'] <= within_s)

    def list(self, since: float = 0) -> List[dict]:
        with self._lock:
            return [dict(r) for r in self.records if r['last'] >= since]


class ChannelTracker:
    """owxrx channels that never decoded a frame."""

    def __init__(self, on_signal: Callable[[dict], None], min_s: float = 30.0):
        self.on_signal = on_signal
        self.min_s = min_s
        self._lock = threading.Lock()
        self._open: Dict[tuple, dict] = {}

    def update(self, device: str, channels: List[dict], now: Optional[float] = None,
               blacklist_hz: Optional[List[int]] = None):
        now = now or time.time()
        seen = set()
        closed = []
        with self._lock:
            for c in channels:
                f = int(c.get('freq') or 0)
                if not f:
                    continue
                key = (device, f)
                seen.add(key)
                st = self._open.get(key)
                if st is None:
                    st = self._open[key] = {'device': device, 'freq_hz': f, 'first': now, 'last': now,
                                            'max_snr': None, 'sync_words': 0, 'decoded': False,
                                            'family': '', 'pinned': bool(c.get('pinned')), 'offset_hz': None}
                st['last'] = now
                if c.get('decoded') or (c.get('since') is not None and c.get('since') >= 0) or c.get('serial'):
                    st['decoded'] = True
                if c.get('parked'):
                    continue
                snr = c.get('snr')
                if isinstance(snr, (int, float)):
                    st['max_snr'] = snr if st['max_snr'] is None else max(st['max_snr'], snr)
                st['sync_words'] = max(st['sync_words'], int(c.get('frames') or 0))
                if c.get('family') and c.get('family') != 'Unknown':
                    st['family'] = c['family']
                if c.get('offset') is not None:
                    st['offset_hz'] = c['offset']
            for key in [k for k in self._open if k[0] == device and k not in seen]:
                closed.append(self._open.pop(key))
        for st in closed:
            if st['decoded'] or st['last'] - st['first'] < self.min_s:
                continue
            f = st['freq_hz'] + int(st['offset_hz'] or 0)
            rec = {
                'source': 'channel', 'freq_hz': int(round(f / 1000.0) * 1000), 'channel_hz': st['freq_hz'],
                'first': round(st['first'], 1), 'last': round(st['last'], 1), 'device': st['device'],
                'max_snr': st['max_snr'], 'sync_words': st['sync_words'], 'family': st['family'],
                'pinned': st['pinned'],
                'kind': 'framing_no_decode' if st['sync_words'] > 0 else 'carrier_no_framing',
                'blacklisted': any(abs(st['freq_hz'] - b) <= MERGE_HZ for b in (blacklist_hz or [])),
            }
            self.on_signal(rec)

    def open_undecoded(self, now: Optional[float] = None, min_age: bool = True) -> List[dict]:
        now = now or time.time()
        with self._lock:
            return [dict(st, age_s=round(now - st['first'], 1)) for st in self._open.values()
                    if not st['decoded'] and (not min_age or now - st['first'] >= self.min_s)]


class SpectrumScanner:
    """Waterfall columns above the noise floor for minutes, no sonde nearby."""

    def __init__(self, on_signal: Callable[[dict], None], threshold_db: float = 10.0,
                 min_minutes: int = 5, marker_cols: int = 2):
        self.on_signal = on_signal
        self.threshold = int(threshold_db * 10)
        self.min_minutes = min_minutes
        self.marker_cols = marker_cols
        self.last_t = 0
        self._runs: Dict[int, dict] = {}            # column -> run
        self._marker_t: Dict[int, int] = {}         # column -> last sonde marker time

    def feed(self, history) -> int:
        """New minute lines of a SpectrumHistory; returns how many were read."""
        if history is None or not getattr(history, 'enabled', False):
            return 0
        from ..sdr.spectrum_history import EMPTY, flatten_row
        with history._lock:
            rows = [r for r in history._rows if r[0] > self.last_t]
        breaks = list(getattr(history, 'breaks', []) or [])
        for t, row, markers in rows:
            self.last_t = t
            for f, _typ, _s in markers:
                col = int((f - history.low) // history.step)
                for c in range(col - self.marker_cols, col + self.marker_cols + 1):
                    self._marker_t[c] = t
            flat = flatten_row(row, breaks)
            for c, v in enumerate(flat):
                if v == EMPTY:
                    continue          # no data this minute (sweep): neither hot nor cold
                run = self._runs.get(c)
                if v >= self.threshold:
                    if run is None or t - run['last'] > 15 * 60:
                        if run is not None:
                            self._close(c, run, history)
                        run = self._runs[c] = {'first': t, 'last': t, 'hot': 0, 'max': v}
                    run['last'] = t
                    run['hot'] += 1
                    run['max'] = max(run['max'], v)
                elif run is not None:
                    self._close(c, self._runs.pop(c), history)
        # Long runs are reported while still on (once per hour).
        for c, run in list(self._runs.items()):
            if run['hot'] >= 60 and run['last'] - run.get('reported', run['first']) >= 3600:
                run['reported'] = run['last']
                self._close(c, dict(run), history, ongoing=True)
        return len(rows)

    def _close(self, col: int, run: dict, history, ongoing: bool = False):
        if run['hot'] < self.min_minutes:
            return
        mt = self._marker_t.get(col)
        if mt is not None and run['first'] - 600 <= mt <= run['last'] + 600:
            return            # a decoded sonde explains it
        # Only the strongest of adjacent hot columns reports (one signal).
        for d in (-1, 1):
            n = self._runs.get(col + d)
            if n is not None and n['max'] > run['max'] and abs(n['first'] - run['first']) < 600:
                return
        f = history.low + (col + 0.5) * history.step
        self.on_signal({
            'source': 'spectrum', 'freq_hz': int(f), 'first': run['first'], 'last': run['last'] + 60,
            'minutes': run['hot'], 'max_db': round(run['max'] / 10.0, 1), 'ongoing': ongoing,
            'kind': 'carrier_no_sonde',
        })
