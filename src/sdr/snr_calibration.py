"""Per-SDR SNR calibration for owxrx (2.0.16.026).

The SNR OpenWXSDR shows is the sonde's spectral peak above the noise floor.
owxrx 2.0.16.026 measures it against a *learned* noise floor per sweep
segment and tuner gain (SnrMeter), so it no longer jumps from one band sweep
visit to the next. This module

- keeps that learned table per SDR in data/snr_calibration.json and hands it
  back to owxrx at every start (--snr-floors), so the reference is right from
  the first frame after a restart;
- passes the configured offsets to owxrx: one per SDR (offset_db) and one per
  sweep segment (segments: {MHz: dB});
- learns, with several SDRs, how much each SDR reads above or below the
  reference SDR for the same sonde at the same time (the frames both decode
  before one yields it) and corrects that difference (auto_offset), so a
  sonde handed from one SDR to another keeps its SNR scale.

config.yaml (sdr.snr_calibration, all optional):

    snr_calibration:
      enabled: true            # false: SNR exactly as before 2.0.16.026
      learn_floor: true        # learned floor per segment/gain (false: live floor of each spectrum)
      smoothing: 0.35          # peak averaging within a visit, 0.05-1 (1 = none)
      offset_db: 0.0           # added for every SDR
      auto_offset: true        # several SDRs: align them to the reference SDR
      reference: ''            # serial of the reference SDR ('' = the first one)
      min_pairs: 20            # simultaneous frames needed before auto_offset applies
      max_auto_db: 20.0        # limit of a learned offset
      file: data/snr_calibration.json
      devices:                 # per SDR serial
        "00000001":
          offset_db: 0.0
          segments: {400.755: 0.0, 402.255: 0.0, 403.755: 0.0, 405.255: 0.0}

A device entry under sdr.rtlsdr.devices (or sdr.airspy) may also carry
snr_offset_db and snr_segment_offsets with the same meaning.
"""

import json
import logging
import os
import threading
import time
from typing import Dict, List, Optional, Tuple

# Windows: OPENWXSDR_HOME (%ProgramData%\OpenWXSDR); Pi: the source tree
APP_ROOT = os.environ.get('OPENWXSDR_HOME') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

PAIR_WINDOW_S = 3.0        # frames of the same sonde on two SDRs this close count as simultaneous
PAIR_WEIGHT_MIN = 0.02     # EMA weight once many pairs are in
SAVE_EVERY_S = 60.0
LOG_EVERY_S = 600.0


def _abs(path) -> str:
    path = str(path)
    return path if os.path.isabs(path) else os.path.join(APP_ROOT, path)


def _float(v, default: float) -> float:
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def _hz(v) -> int:
    f = _float(v, 0.0)
    return int(round(f * 1e6)) if 0 < f < 1e4 else int(round(f))


def calibration_config(config: dict) -> dict:
    """sdr.snr_calibration (or a top-level snr_calibration), normalised."""
    sdr = (config.get('sdr', {}) or {})
    c = sdr.get('snr_calibration')
    if c is None:
        c = config.get('snr_calibration')
    if not isinstance(c, dict):
        c = {}
    devices = c.get('devices') or {}
    return {
        'enabled': bool(c.get('enabled', True)),
        'learn_floor': bool(c.get('learn_floor', True)),
        'smoothing': min(max(_float(c.get('smoothing', 0.35), 0.35), 0.05), 1.0),
        'offset_db': _float(c.get('offset_db', 0.0), 0.0),
        'auto_offset': bool(c.get('auto_offset', True)),
        'reference': str(c.get('reference', '') or '').strip(),
        'min_pairs': max(1, int(_float(c.get('min_pairs', 20), 20))),
        'max_auto_db': abs(_float(c.get('max_auto_db', 20.0), 20.0)),
        'file': _abs(c.get('file') or os.path.join('data', 'snr_calibration.json')),
        'devices': {str(k).strip(): (v if isinstance(v, dict) else {}) for k, v in devices.items()},
    }


class SnrCalibration:
    """Calibration table and offsets of all owxrx SDRs."""

    def __init__(self, config: dict, logger: Optional[logging.Logger] = None):
        self.logger = logger or logging.getLogger('SnrCalibration')
        self._lock = threading.Lock()
        self.settings = calibration_config(config)
        self.reference = self.settings['reference']
        # serial -> {'floors': {(seg, gain): [floor, n]}, 'pairs': {other: [mean, n]}}
        self._data: Dict[str, dict] = {}
        self._recent: Dict[str, Dict[str, Tuple[float, float]]] = {}   # sonde -> sdr -> (time, snr)
        self._dirty = False
        self._last_save = time.time()
        self._last_log = 0.0
        self._load()

    # --- persistence ------------------------------------------------------

    def _load(self):
        path = self.settings['file']
        try:
            with open(path, 'r', encoding='utf-8') as f:
                raw = json.load(f)
        except FileNotFoundError:
            return
        except Exception as e:
            self.logger.warning(f'SNR calibration: cannot read {path}: {e}')
            return
        for serial, d in (raw.get('sdrs') or {}).items():
            floors = {}
            for row in d.get('floors', []):
                try:
                    floors[(int(row['seg']), int(row['gain']))] = [float(row['floor']), int(row.get('n', 0))]
                except (KeyError, TypeError, ValueError):
                    continue
            pairs = {str(k): [float(v[0]), int(v[1])] for k, v in (d.get('pairs') or {}).items()
                     if isinstance(v, (list, tuple)) and len(v) == 2}
            self._data[str(serial)] = {'floors': floors, 'pairs': pairs}

    def save(self, force: bool = False):
        now = time.time()
        with self._lock:
            if not self._dirty or (not force and now - self._last_save < SAVE_EVERY_S):
                return
            out = {'version': 1, 'updated': int(now), 'reference': self.reference, 'sdrs': {}}
            for serial, d in self._data.items():
                out['sdrs'][serial] = {
                    'floors': [{'seg': k[0], 'gain': k[1], 'floor': round(v[0], 2), 'n': v[1]}
                               for k, v in sorted(d['floors'].items())],
                    'pairs': {o: [round(p[0], 2), p[1]] for o, p in d['pairs'].items()},
                    'auto_offset_db': round(self._auto_offset_locked(serial), 2),
                }
            self._dirty = False
            self._last_save = now
        path = self.settings['file']
        try:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            tmp = path + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                json.dump(out, f, indent=1)
            os.replace(tmp, path)
        except Exception as e:
            self.logger.warning(f'SNR calibration: cannot write {path}: {e}')

    # --- owxrx arguments ----------------------------------------------------

    def set_reference_default(self, serial: str):
        if not self.reference:
            self.reference = serial

    def device_offsets(self, serial: str, device: Optional[dict] = None) -> Tuple[float, List[Tuple[int, float]]]:
        """Configured offset of an SDR and its per-segment offsets (Hz, dB)."""
        s = self.settings
        own = s['devices'].get(serial, {})
        dev = device or {}
        offset = s['offset_db'] + _float(own.get('offset_db', dev.get('snr_offset_db', 0.0)), 0.0)
        segs = own.get('segments', dev.get('snr_segment_offsets')) or {}
        out = []
        if isinstance(segs, dict):
            for k, v in segs.items():
                hz = _hz(k)
                if hz > 0:
                    out.append((hz, _float(v, 0.0)))
        return offset, out

    def owxrx_args(self, serial: str, device: Optional[dict] = None) -> List[str]:
        s = self.settings
        if not s['enabled']:
            return ['--snr-legacy']
        args: List[str] = []
        if not s['learn_floor']:
            args.append('--snr-live')
        if abs(s['smoothing'] - 0.35) > 1e-6:
            args += ['--snr-smoothing', f"{s['smoothing']:g}"]
        offset, segs = self.device_offsets(serial, device)
        if offset:
            args += ['--snr-offset', f'{offset:g}']
        if segs:
            args += ['--snr-segment-offsets', ','.join(f'{hz / 1e6:.3f}:{db:g}' for hz, db in segs)]
        if s['learn_floor']:
            with self._lock:
                floors = (self._data.get(serial) or {}).get('floors', {})
                rows = [f'{seg}:{gain}:{v[0]:.2f}:{v[1]}' for (seg, gain), v in sorted(floors.items()) if v[1] > 0]
            if rows:
                args += ['--snr-floors', ','.join(rows[:64])]
        return args

    # --- from owxrx ---------------------------------------------------------------

    def on_status(self, serial: str, msg: dict):
        """A status line: keep the calibration table when it carries one."""
        table = msg.get('snr_cal')
        if not isinstance(table, list):
            return
        with self._lock:
            d = self._data.setdefault(serial, {'floors': {}, 'pairs': {}})
            for row in table:
                try:
                    key = (int(row['seg']), int(row['gain']))
                    d['floors'][key] = [float(row['floor']), int(row.get('n', 0))]
                    self._dirty = True
                except (KeyError, TypeError, ValueError):
                    continue
        self._maybe_log(serial)
        self.save()

    def _maybe_log(self, serial: str):
        now = time.time()
        if now - self._last_log < LOG_EVERY_S:
            return
        self._last_log = now
        for line in self.summary_lines():
            self.logger.info(line)

    def summary_lines(self) -> List[str]:
        out = []
        with self._lock:
            for serial, d in sorted(self._data.items()):
                parts = [f'{seg / 1e6:.3f} MHz {v[0]:.1f} dBFS' for (seg, gain), v in sorted(d['floors'].items())]
                auto = self._auto_offset_locked(serial)
                pairs = d['pairs'].get(self.reference, [0.0, 0])[1] if serial != self.reference else 0
                out.append(f'SNR calibration {serial}: noise floor ' + (', '.join(parts) or 'not learned yet')
                           + (f'; auto offset {auto:+.1f} dB ({pairs} frames vs {self.reference})'
                              if serial != self.reference and pairs else ''))
        return out

    # --- several SDRs: align them --------------------------------------------------------

    def observe_frame(self, serial: str, msg: dict):
        """Every frame of every SDR (before ownership drops duplicates): the
        same sonde on two SDRs at the same time gives their SNR difference."""
        s = self.settings
        if not s['enabled'] or not s['auto_offset']:
            return
        sonde = str(msg.get('serial') or '').strip()
        snr = msg.get('snr')
        if not sonde or snr is None:
            return
        try:
            snr = float(snr)
        except (TypeError, ValueError):
            return
        now = time.time()
        with self._lock:
            seen = self._recent.setdefault(sonde, {})
            seen[serial] = (now, snr)
            for other, (t, other_snr) in list(seen.items()):
                if other == serial:
                    continue
                if now - t > PAIR_WINDOW_S:
                    if now - t > 120.0:
                        del seen[other]
                    continue
                self._add_pair(serial, other, snr - other_snr)
                self._add_pair(other, serial, other_snr - snr)
                self._dirty = True
            if len(self._recent) > 200:
                for k in [k for k, v in self._recent.items() if all(now - t > 120.0 for t, _ in v.values())]:
                    del self._recent[k]

    def _add_pair(self, serial: str, other: str, diff: float):
        d = self._data.setdefault(serial, {'floors': {}, 'pairs': {}})
        mean, n = d['pairs'].get(other, [0.0, 0])
        w = max(1.0 / (n + 1), PAIR_WEIGHT_MIN)
        d['pairs'][other] = [mean + w * (diff - mean), n + 1]

    def _auto_offset_locked(self, serial: str) -> float:
        s = self.settings
        if not s['enabled'] or not s['auto_offset'] or not self.reference or serial == self.reference:
            return 0.0
        mean, n = (self._data.get(serial) or {}).get('pairs', {}).get(self.reference, [0.0, 0])
        if n < s['min_pairs']:
            return 0.0
        return max(-s['max_auto_db'], min(s['max_auto_db'], -mean))

    def auto_offset(self, serial: str) -> float:
        """dB to add to this SDR's SNR so it reads like the reference SDR."""
        with self._lock:
            return self._auto_offset_locked(serial)

    def status(self) -> dict:
        """For the API / diagnostics."""
        with self._lock:
            return {
                'enabled': self.settings['enabled'],
                'reference': self.reference,
                'sdrs': {serial: {
                    'floors': [{'segment_mhz': k[0] / 1e6, 'gain': k[1], 'floor_db': round(v[0], 1), 'spectra': v[1]}
                               for k, v in sorted(d['floors'].items())],
                    'auto_offset_db': round(self._auto_offset_locked(serial), 2),
                    'pairs': {o: {'mean_db': round(p[0], 2), 'frames': p[1]} for o, p in d['pairs'].items()},
                } for serial, d in self._data.items()},
            }
