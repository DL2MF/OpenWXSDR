"""
Band sweep mode 'ai' (2.0.18.005): learns the busiest sonde channels per SDR
and turns them into focus centres for owxrx.

detection.band_sweep.mode:
  fixed    the sweep steps through all segments all the time (as before)
  dynamic  ai_... ignored; dynamic_focus_s (240 s) on the SDR's center_freq,
           then dynamic_sweep_s (60 s) band sweep, repeated
  ai       the first ai_learn_hours (24 h) like 'fixed' while learning which
           channels carry sondes; then ai_focus_s (600 s) on up to
           ai_max_centers learned focus centres, ai_sweep_s (300 s) band
           sweep to find new channels, repeated. The table keeps learning
           in both phases and the plan is recomputed every ai_replan_s
           (900 s, 4 times an hour); a changed plan is sent to owxrx
           ('focus' command) and taken at its next phase change.

The table counts sondes, not frames: a sonde heard for two hours in the
focus window weighs the same as one caught for a minute in the sweep phase,
so the focus does not just reinforce itself. Weights decay with
ai_half_life_days (14 days), so a launch site that stopped is forgotten.
Kept per SDR serial in data/sweep_learning.json (ai_file).

A focus centre is placed so that the learned channels fall within
FOCUS_CORE_SHARE of the sample rate (+-1.0 MHz at 2.4 Msps, as owxrx's
Receiver), none closer than DC_GUARD_HZ to the centre (the DC spike), on a
5 kHz offset from the 10 kHz raster.
"""

import json
import logging
import math
import os
import threading
import time
from typing import Dict, List, Optional

APP_ROOT = os.environ.get('OPENWXSDR_HOME') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

FOCUS_CORE_SHARE = 0.42      # owxrx receiver.h
EDGE_MARGIN_HZ = 20_000      # learned channels kept this far inside the focus core
DC_GUARD_HZ = 25_000         # no learned channel this close to a focus centre (DC spike, LO leak)
RASTER_HZ = 10_000
NEW_SONDE_AFTER_S = 6 * 3600  # the same serial again after this long counts anew
SAVE_EVERY_S = 300

MODES = ('fixed', 'dynamic', 'ai')


def _abs(path) -> str:
    path = str(path)
    return path if os.path.isabs(path) else os.path.join(APP_ROOT, path)


def _num(v, default: float) -> float:
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def sweep_mode(value) -> Optional[str]:
    """'fixed' / 'dynamic' / 'ai' from a config value, None if it is none."""
    if isinstance(value, str) and value.strip().lower() in MODES:
        return value.strip().lower()
    return None


def learner_settings(sw: dict) -> dict:
    """The ai_* keys of detection.band_sweep, normalised."""
    sw = sw if isinstance(sw, dict) else {}
    return {
        'learn_hours': max(0.0, _num(sw.get('ai_learn_hours', 24), 24)),
        'focus_s': max(10.0, _num(sw.get('ai_focus_s', 600), 600)),
        'sweep_s': max(5.0, _num(sw.get('ai_sweep_s', 300), 300)),
        'replan_s': max(60.0, _num(sw.get('ai_replan_s', 900), 900)),
        'max_centers': int(min(max(_num(sw.get('ai_max_centers', 2), 2), 1), 4)),
        'min_share': min(max(_num(sw.get('ai_min_share', 0.15), 0.15), 0.0), 1.0),
        'min_sondes': max(1.0, _num(sw.get('ai_min_sondes', 3), 3)),
        'half_life_days': max(0.5, _num(sw.get('ai_half_life_days', 14), 14)),
        'file': _abs(sw.get('ai_file') or os.path.join('data', 'sweep_learning.json')),
    }


class SweepLearner:
    """Learned channel table of all SDRs in mode 'ai'."""

    def __init__(self, settings: dict, logger: Optional[logging.Logger] = None):
        self.settings = settings
        self.logger = logger or logging.getLogger('SweepLearner')
        self._lock = threading.Lock()
        self._tables: Dict[str, dict] = {}
        self._dirty = False
        self._saved_at = 0.0
        self._load()

    # --- persistence -----------------------------------------------------------

    def _load(self):
        path = self.settings['file']
        try:
            with open(path, 'r', encoding='utf-8') as f:
                data = json.load(f)
            for sdr, t in (data.get('sdrs') or {}).items():
                if isinstance(t, dict):
                    t.setdefault('channels', {})
                    t.setdefault('recent', {})
                    self._tables[str(sdr)] = t
            if self._tables:
                self.logger.info(f'Sweep learning table loaded ({path}): ' + ', '.join(
                    f"{sdr} {len(t['channels'])} channels" for sdr, t in self._tables.items()))
        except FileNotFoundError:
            pass
        except Exception as e:
            self.logger.warning(f'Sweep learning table {path} not read: {e}')

    def save(self, force: bool = False):
        now = time.time()
        with self._lock:
            if not self._dirty or (not force and now - self._saved_at < SAVE_EVERY_S):
                return
            data = {'version': 1, 'saved': now, 'sdrs': self._tables}
            text = json.dumps(data, indent=1, sort_keys=True)
            self._dirty = False
            self._saved_at = now
        path = self.settings['file']
        try:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            tmp = path + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                f.write(text)
            os.replace(tmp, path)
        except Exception as e:
            self.logger.warning(f'Sweep learning table {path} not saved: {e}')

    # --- learning ----------------------------------------------------------------

    def _table(self, sdr: str, now: float) -> dict:
        t = self._tables.get(sdr)
        if t is None:
            t = self._tables[sdr] = {'started': now, 'updated': now, 'channels': {}, 'recent': {}}
            self._dirty = True
        return t

    def start(self, sdr: str, now: Optional[float] = None):
        """The SDR runs in mode 'ai': its learning time starts (once)."""
        with self._lock:
            self._table(sdr, time.time() if now is None else now)

    def _decay(self, w: float, since: float, now: float) -> float:
        dt = max(0.0, now - since)
        return w * math.pow(0.5, dt / (self.settings['half_life_days'] * 86400.0))

    def observe(self, sdr: str, sonde_serial: str, frequency_hz: float, now: Optional[float] = None):
        """A frame of `sonde_serial` decoded on `frequency_hz` by this SDR."""
        if not frequency_hz or not sonde_serial:
            return
        now = time.time() if now is None else now
        hz = int(round(float(frequency_hz) / RASTER_HZ) * RASTER_HZ)
        key = str(hz)
        with self._lock:
            t = self._table(sdr, now)
            ch = t['channels'].setdefault(key, {'w': 0.0, 'sondes': 0, 'frames': 0, 'last': now, 'since': now})
            ch['frames'] += 1
            rkey = f'{sonde_serial}@{key}'
            last = t['recent'].get(rkey)
            if last is None or now - last > NEW_SONDE_AFTER_S:
                ch['w'] = self._decay(ch['w'], ch.get('since', now), now) + 1.0
                ch['since'] = now
                ch['sondes'] += 1
                self.logger.debug(f'Sweep learning {sdr}: {sonde_serial} on {hz/1e6:.3f} MHz '
                                  f'(channel weight {ch["w"]:.2f})')
            t['recent'][rkey] = now
            ch['last'] = now
            t['updated'] = now
            if len(t['recent']) > 200:
                t['recent'] = {k: v for k, v in t['recent'].items() if now - v <= NEW_SONDE_AFTER_S}
            self._dirty = True

    def learning_left_s(self, sdr: str, now: Optional[float] = None) -> float:
        now = time.time() if now is None else now
        with self._lock:
            t = self._tables.get(sdr)
            started = t['started'] if t else now
        return max(0.0, self.settings['learn_hours'] * 3600.0 - (now - started))

    def weights(self, sdr: str, low: int, high: int, now: Optional[float] = None) -> Dict[int, float]:
        now = time.time() if now is None else now
        with self._lock:
            t = self._tables.get(sdr) or {'channels': {}}
            out = {}
            for key, ch in t['channels'].items():
                hz = int(key)
                if low <= hz <= high:
                    w = self._decay(float(ch.get('w', 0.0)), ch.get('since', now), now)
                    if w > 0.01:
                        out[hz] = w
        return out

    # --- plan --------------------------------------------------------------------

    def plan(self, sdr: str, sample_rate: float, low: int, high: int,
             now: Optional[float] = None) -> Optional[List[dict]]:
        """Focus centres for this SDR, [{'center', 'weight', 'share', 'channels'}],
        or None while it is still learning (or has seen too few sondes)."""
        now = time.time() if now is None else now
        if self.learning_left_s(sdr, now) > 0:
            return None
        weights = self.weights(sdr, low, high, now)
        total = sum(weights.values())
        if total < self.settings['min_sondes']:
            return None
        return focus_centers(weights, sample_rate, low, high, self.settings['max_centers'],
                             self.settings['min_share'])

    def snapshot(self, sdr: str, sample_rate: float, low: int, high: int) -> dict:
        """For the API / log: the table, learning state and plan."""
        now = time.time()
        weights = self.weights(sdr, low, high, now)
        with self._lock:
            t = self._tables.get(sdr) or {'channels': {}}
            channels = [{'freq_mhz': int(k) / 1e6, 'weight': round(weights.get(int(k), 0.0), 2),
                         'sondes': c.get('sondes', 0), 'frames': c.get('frames', 0),
                         'last': c.get('last')} for k, c in t['channels'].items()]
            started = t.get('started')
        channels.sort(key=lambda c: -c['weight'])
        plan = self.plan(sdr, sample_rate, low, high, now)
        return {
            'started': started,
            'learning_left_s': round(self.learning_left_s(sdr, now)),
            'channels': channels,
            'plan': [{'center_mhz': p['center'] / 1e6, 'share': round(p['share'], 3),
                      'channels_mhz': [f / 1e6 for f in p['channels']]} for p in (plan or [])],
        }


def focus_centers(weights: Dict[int, float], sample_rate: float, low: int, high: int,
                  max_centers: int = 2, min_share: float = 0.15) -> List[dict]:
    """Greedy cover of the weighted channels with up to max_centers windows of
    +-FOCUS_CORE_SHARE * sample_rate. A further centre only when it adds at
    least min_share of the total weight."""
    total = sum(weights.values())
    if total <= 0:
        return []
    half = sample_rate * FOCUS_CORE_SHARE - EDGE_MARGIN_HZ
    remaining = dict(weights)
    centers: List[dict] = []
    # Candidates on the 5 kHz offset between raster points, the window kept
    # over the band where it can be.
    a = low + half if high - low > 2 * half else (low + high) / 2
    b = high - half if high - low > 2 * half else (low + high) / 2
    lo_c = int(math.floor(min(a, b) / RASTER_HZ) * RASTER_HZ) - 10 * RASTER_HZ
    hi_c = int(math.ceil(max(a, b) / RASTER_HZ) * RASTER_HZ) + 10 * RASTER_HZ
    cands = list(range(lo_c + RASTER_HZ // 2, hi_c + 1, RASTER_HZ))
    for _ in range(max_centers):
        best = None
        for c in cands:
            if any(abs(c - p['center']) < 2 * half for p in centers):
                continue                       # no overlap with a chosen window
            covered = [f for f in remaining if abs(f - c) <= half]
            if any(abs(f - c) < DC_GUARD_HZ for f in covered):
                continue                       # a busy channel on the DC spike
            score = sum(remaining[f] for f in covered)
            if score <= 0:
                continue
            spread = sum(remaining[f] * abs(f - c) for f in covered) / score
            key = (round(score, 6), -spread)
            if best is None or key > best[0]:
                best = (key, c, covered, score)
        if best is None:
            break
        _, c, covered, score = best
        if centers and score < min_share * total:
            break
        centers.append({'center': int(c), 'weight': score, 'share': score / total,
                        'channels': sorted(covered)})
        for f in covered:
            remaining.pop(f, None)
        if not remaining:
            break
    return centers
