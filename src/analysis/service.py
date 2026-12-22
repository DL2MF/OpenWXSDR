#!/usr/bin/env python3
"""
OpenWXSDR2 - unidentified sonde detection mode (analysis service)
=================================================================

Ties the evidence layer to the running gateway without touching the live
decoders:

- live watch on decoded frames: encrypted RS41-SGM, PS-15 pilotsonde,
  first heard high and descending, aircraft-like speed (one event each);
- flight analysis of every sonde once it has gone silent (event log), and
  of the whole log history on request (dashboard / scripts/reanalyse_tracks.py);
- unexplained signals from owxrx channels and the band waterfall.

Files under data/analysis: tracks.json (analysed flights), signals.jsonl,
confirmations.json (operator verdicts). Known release windows are read from
data/campaigns.yaml (see campaigns.yaml.example).
"""

from __future__ import annotations

import glob
import json
import logging
import os
import queue
import threading
import time
from typing import Dict, List, Optional

from . import flight_analysis as fa
from .iq_store import IqStore
from .signal_monitor import ChannelTracker, SignalStore, SpectrumScanner

# Windows: OPENWXSDR_HOME (%ProgramData%\OpenWXSDR); Pi: the source tree
APP_ROOT = os.environ.get('OPENWXSDR_HOME') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

_instance: Optional['AnalysisService'] = None
_instance_lock = threading.Lock()


def reset_analysis() -> None:
    """Forget the instance (Android: gateway restart in the same process); the
    next get_analysis() reads the new config. The old worker thread ends by
    itself once its queue is empty."""
    global _instance
    with _instance_lock:
        _instance = None


def get_analysis(config: Optional[dict] = None) -> 'AnalysisService':
    global _instance
    with _instance_lock:
        if _instance is None:
            _instance = AnalysisService(config or {})
        return _instance


def _abs(p: str) -> str:
    return p if os.path.isabs(p) else os.path.join(APP_ROOT, p)


def _event(config, kind, title, text='', level='info', **data):
    try:
        from ..event_log import get_event_log
        get_event_log(config).add(kind, title, text, level, **data)
    except Exception as e:
        logging.getLogger('Analysis').debug(f'event: {e}')


class AnalysisService:
    def __init__(self, config: dict):
        self.config = config
        u = ((config.get('detection', {}) or {}).get('unidentified', {}) or {})
        self.enabled = bool(u.get('enabled', True))
        self.notify = bool(u.get('notify', True))
        self.notify_signals = bool(u.get('notify_signals', True))
        self.cfg = fa.config_of(config)
        self.dir = _abs(str(u.get('dir') or 'data/analysis'))
        self.log_dir = _abs(str(u.get('log_dir') or 'data/logs'))
        self.campaigns_file = _abs(str(u.get('campaigns_file') or 'data/campaigns.yaml'))
        self.station = config.get('station', {}) or {}
        self.logger = logging.getLogger('Analysis')
        self._lock = threading.Lock()
        self.tracks: Dict[str, dict] = {}
        self.confirmations: Dict[str, dict] = {}
        self._watched: Dict[str, set] = {}       # serial -> live events already sent
        self._queue: 'queue.Queue' = queue.Queue()
        self._worker: Optional[threading.Thread] = None
        self.job = {'running': False, 'done': 0, 'total': 0, 'finished': None, 'error': None}
        os.makedirs(self.dir, exist_ok=True)
        self._load()
        self.signals = SignalStore(os.path.join(self.dir, 'signals.jsonl'), self.logger)
        self.channels = ChannelTracker(self._on_signal, float(u.get('undecoded_min_s', 30)))
        self.scanner = SpectrumScanner(self._on_signal, float(u.get('spectrum_threshold_db', 10)),
                                       int(u.get('spectrum_min_minutes', 5)))
        self.scanner.last_t = int(time.time()) - 120     # live lines only
        self.iq = IqStore(config, self.logger)
        self.iq.known_carrier = self.is_known_carrier
        self.iq.on_plain_carrier = self._on_plain_carrier
        self.carrier_days = float(u.get('carrier_memory_days', 30))
        self._last_scan = 0.0
        self._recheck_implausible()

    # --- storage -----------------------------------------------------------------

    def _load(self):
        for name, attr in (('tracks.json', 'tracks'), ('confirmations.json', 'confirmations')):
            try:
                with open(os.path.join(self.dir, name), 'r', encoding='utf-8') as f:
                    setattr(self, attr, json.load(f) or {})
            except (OSError, ValueError):
                pass

    def _save(self, name: str, data):
        path = os.path.join(self.dir, name)
        try:
            tmp = path + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                json.dump(data, f, separators=(',', ':'))
            os.replace(tmp, path)
        except OSError as e:
            self.logger.warning(f'Analysis: cannot write {path}: {e}')

    def campaigns(self) -> List[dict]:
        try:
            import yaml
            with open(self.campaigns_file, 'r', encoding='utf-8') as f:
                data = yaml.safe_load(f) or {}
            return list(data.get('campaigns') or [])
        except OSError:
            return []
        except Exception as e:
            self.logger.warning(f'Analysis: {self.campaigns_file}: {e}')
            return []

    # --- live watch ------------------------------------------------------------------

    def on_frame(self, serial: str, sonde_type: str, subtype: str, freq_hz: float,
                 alt=None, vel_v=None, vel_h=None, encrypted: bool = False, device: str = ''):
        if not self.enabled or not serial:
            return
        self._device = device
        seen = self._watched.setdefault(serial, set())
        label = (subtype or sonde_type or '').upper().replace('-', '')
        f = f'{freq_hz/1e6:.3f} MHz' if freq_hz else ''
        if (encrypted or 'SGM' in label) and 'sgm' not in seen:
            seen.add('sgm')
            self._live(serial, 'Encrypted RS41-SGM', f'{serial} on {f}: status metadata only, position encrypted',
                       'warning', reason='rs41_sgm', freq_hz=int(freq_hz or 0))
        if 'PS15' in label and 'ps15' not in seen:
            seen.add('ps15')
            self._live(serial, 'PS-15 pilotsonde', f'{serial} on {f} (Graw wind sonde)', 'info',
                       reason='ps15', freq_hz=int(freq_hz or 0))
        if isinstance(alt, (int, float)) and 'first' not in seen:
            seen.add('first')
            if alt >= self.cfg['high_first_alt_m'] and isinstance(vel_v, (int, float)) and vel_v < -5 \
                    and not self._heard_before(serial):
                self._live(serial, f'{sonde_type} {serial} first heard descending',
                           f'{f}, {alt:.0f} m, {vel_v:.1f} m/s - watching (dropsonde or after burst?)',
                           'info', reason='high_first_descending', freq_hz=int(freq_hz or 0), alt=alt)
        if isinstance(vel_h, (int, float)) and vel_h >= self.cfg['aircraft_speed_mps'] \
                and isinstance(alt, (int, float)) and alt > 1000 and 'fast' not in seen:
            seen.add('fast')
            self._live(serial, f'{sonde_type} {serial} aircraft-like speed',
                       f'{f}, {vel_h:.0f} m/s at {alt:.0f} m', 'warning', reason='aircraft_speed',
                       freq_hz=int(freq_hz or 0), alt=alt)
        if len(self._watched) > 2000:
            for k in list(self._watched)[:1000]:
                self._watched.pop(k, None)

    def _heard_before(self, serial: str) -> bool:
        """The sonde already has a log started more than 2 min ago within
        flight_gap_s + 12 h: a service restart or a sonde back in range, not a
        first reception (W3961115 was IQ-recorded again after every restart)."""
        now = time.time()
        for p in self._logs_for(serial):
            parts = os.path.basename(p)[:-4].rsplit('-', 2)
            try:
                t0 = time.mktime(time.strptime(parts[1] + parts[2], '%Y%m%d%H%M%S'))
            except (IndexError, ValueError, OverflowError):
                continue
            if 120 < now - t0 and os.path.getmtime(p) >= now - self.cfg['flight_gap_s'] - 43200:
                return True
        return False

    def _live(self, serial, title, text, level, **data):
        # Evidence first: the channel's IQ (with the minute before) is kept.
        try:
            self.iq.candidate(data.get('freq_hz') or 0, str(data.get('reason') or 'candidate'),
                              getattr(self, '_device', '') or None)
        except Exception as e:
            self.logger.debug(f'IQ candidate: {e}')
        if self.notify:
            _event(self.config, 'candidate', title, text, level, serial=serial, **data)
        else:
            self.logger.info(f'[CANDIDATE] {title} - {text}')

    # --- flight analysis -----------------------------------------------------------

    def _logs_for(self, serial: str) -> List[str]:
        return sorted(glob.glob(os.path.join(self.log_dir, f'{glob.escape(serial)}-*.log')))

    def _recheck_implausible(self):
        """tracks.json written before the plausibility filter can hold flights
        with absurd altitudes (DFM17 'max 34 906 992 m'). Re-analyse their logs
        once in the background; the cleaned result replaces the stored entry."""
        if not self.enabled:
            return
        pc = self.cfg.get('plausibility') or {}
        if not pc.get('enabled', True):
            return
        lo, hi = pc.get('min_alt_m', -500.0), pc.get('max_alt_m', 50000.0)
        files = set()
        with self._lock:
            for r in self.tracks.values():
                for k in ('first_alt', 'max_alt', 'last_alt'):
                    v = r.get(k)
                    if isinstance(v, (int, float)) and not (lo <= v <= hi) and r.get('file'):
                        files.add(r['file'])
        for name in sorted(files):
            path = os.path.join(self.log_dir, os.path.basename(name))
            if os.path.isfile(path):
                self._queue.put(('file', path))
        if files:
            self.logger.info(f'Analysis: re-checking {len(files)} logs with implausible altitudes')
            self._start_worker()

    def _analyse_file(self, path: str):
        mine = fa.analyse_log(path, self.cfg, self.station)
        if not mine:
            return
        name = os.path.basename(path)
        ids = {r['id'] for r in mine}
        with self._lock:      # entries of this log that no longer exist (all frames rejected)
            for k in [k for k, r in self.tracks.items() if r.get('file') == name and k not in ids]:
                self.tracks.pop(k, None)
        others = [r for r in self._neighbours(mine[-1]['first_t']) if r['id'] not in ids]
        self._finish(mine + others, notify=False)

    def track_ended(self, serial: str):
        """From the event log: the sonde has been silent for sonde_timeout_s."""
        if self.enabled and serial:
            self._queue.put(('track', serial))
            self._start_worker()

    def rescan(self, days: Optional[float] = None) -> bool:
        if self.job['running']:
            return False
        self.job = {'running': True, 'done': 0, 'total': 0, 'finished': None, 'error': None}
        self._queue.put(('all', days))
        self._start_worker()
        return True

    def _start_worker(self):
        if self._worker and self._worker.is_alive():
            return
        self._worker = threading.Thread(target=self._run, name='Analysis', daemon=True)
        self._worker.start()

    def _run(self):
        while True:
            try:
                what, arg = self._queue.get(timeout=60)
            except queue.Empty:
                return
            try:
                if what == 'track':
                    self._analyse_serial(arg)
                elif what == 'file':
                    self._analyse_file(arg)
                else:
                    self._analyse_all(arg)
            except Exception as e:
                self.logger.error(f'Analysis: {e}', exc_info=True)
                if what == 'all':
                    self.job.update(running=False, error=str(e), finished=time.time())

    def _neighbours(self, first_t: float) -> List[dict]:
        w = self.cfg['group_window_s']
        with self._lock:
            return [dict(r, indicators=dict(r['indicators'])) for r in self.tracks.values()
                    if abs(r['first_t'] - first_t) <= w]

    def _finish(self, results: List[dict], notify: bool):
        campaigns = self.campaigns()
        fa.find_groups(results, self.cfg)
        fa.match_campaigns(results, campaigns)
        for r in results:
            c = self.confirmations.get(r['id']) or self.confirmations.get(r['serial'])
            if c:
                r['confirmation'] = c.get('status', r['confirmation'])
                r['note'] = c.get('note', '')
        new_flags = []
        with self._lock:
            for r in results:
                old = self.tracks.get(r['id'])
                if notify and r['deployment'] == 'possible_dropsonde' and \
                        (old is None or old.get('deployment') != 'possible_dropsonde'):
                    new_flags.append(r)
                r['analysed'] = round(time.time())
                self.tracks[r['id']] = r
            self._save('tracks.json', self.tracks)
        for r in new_flags:
            why = '; '.join(v for k, v in r['indicators'].items() if k != 'high_first_alt')
            _event(self.config, 'candidate', f"Possible dropsonde {r['serial']}",
                   f"{r['variant']['subtype'] or r['variant']['family']}, confidence {r['confidence']}: {why}",
                   'warning', serial=r['serial'], track=r['id'], reason='possible_dropsonde')

    def _analyse_serial(self, serial: str):
        logs = self._logs_for(serial)
        if not logs:
            return
        mine = fa.analyse_log(logs[-1], self.cfg, self.station)
        if not mine:
            return
        ids = {r['id'] for r in mine}
        others = [r for r in self._neighbours(mine[-1]['first_t']) if r['id'] not in ids]
        self._finish(mine + others, notify=self.notify)
        last = mine[-1]
        self.logger.info(f"Analysis {serial}: {last['deployment']} "
                         f"(first {last['first_alt']} m, max {last['max_alt']} m, "
                         f"indicators {', '.join(last['indicators']) or 'none'})")

    def _analyse_all(self, days: Optional[float]):
        paths = sorted(glob.glob(os.path.join(self.log_dir, '*.log')))
        if days:
            cutoff = time.time() - float(days) * 86400
            paths = [p for p in paths if os.path.getmtime(p) >= cutoff]
        paths = [p for p in paths if os.path.basename(p).count('-') >= 2]
        self.job['total'] = len(paths)
        results: List[dict] = []
        for p in paths:
            try:
                results.extend(fa.analyse_log(p, self.cfg, self.station))
            except OSError:
                pass
            self.job['done'] += 1
        self._finish(results, notify=False)
        flagged = sum(1 for r in results if r['flagged'])
        self.job.update(running=False, finished=time.time(), flights=len(results), flagged=flagged)
        self.logger.info(f'Analysis: {len(paths)} logs, {len(results)} flights, {flagged} flagged')

    # --- views / operator --------------------------------------------------------------

    def list_tracks(self, days: Optional[float] = None, flagged_only: bool = True) -> List[dict]:
        cutoff = time.time() - float(days) * 86400 if days else 0
        with self._lock:
            out = [r for r in self.tracks.values() if r['last_t'] >= cutoff
                   and (r.get('flagged') or not flagged_only)]
        return sorted(out, key=lambda r: r['first_t'], reverse=True)

    def confirm(self, key: str, status: str, note: str = '') -> bool:
        if status not in ('confirmed', 'rejected', 'unconfirmed'):
            return False
        with self._lock:
            if status == 'unconfirmed':
                self.confirmations.pop(key, None)
            else:
                self.confirmations[key] = {'status': status, 'note': note[:500], 'ts': round(time.time())}
            self._save('confirmations.json', self.confirmations)
            for r in self.tracks.values():
                if r['id'] == key or r['serial'] == key:
                    r['confirmation'] = status if status != 'unconfirmed' else (
                        'campaign_match' if 'campaign_match' in r['indicators'] else 'unconfirmed')
                    r['note'] = note[:500]
            self._save('tracks.json', self.tracks)
        return True

    # --- unexplained signals -----------------------------------------------------------

    def on_status(self, device: str, channels: List[dict], blacklist_hz=None):
        if self.enabled:
            self.channels.update(device, channels, blacklist_hz=blacklist_hz)

    def tick(self, history):
        """Housekeeping (every few seconds): new waterfall lines once a minute."""
        if time.time() - getattr(self, '_last_iq_hk', 0) >= 60:
            self._last_iq_hk = time.time()
            try:
                self.iq.housekeeping()
            except Exception as e:
                self.logger.warning(f'IQ housekeeping: {e}')
        if not self.enabled or time.time() - self._last_scan < 60:
            return
        self._last_scan = time.time()
        try:
            self.scanner.feed(history)
        except Exception as e:
            self.logger.debug(f'Spectrum scan: {e}')

    def _on_signal(self, rec: dict):
        rec, new = self.signals.add(rec)
        if not new:
            return
        recent = self.signals.recent_count(rec['freq_hz'], 86400, time.time())
        rec['recurring'] = recent > 2
        f = f"{rec['freq_hz']/1e6:.3f} MHz"
        mins = (rec['last'] - rec['first']) / 60
        if rec['source'] == 'channel':
            title = (f'Undecoded {rec["family"] or "sonde"} framing on {f}' if rec['kind'] == 'framing_no_decode'
                     else f'Undecoded carrier on {f}')
            text = (f"{mins:.0f} min, SNR {rec.get('max_snr') or 0:.1f} dB, sync words {rec['sync_words']}, "
                    f"{rec['device']}")
        else:
            title = f'Unexplained signal on {f}'
            text = f"{rec['minutes']} min in the waterfall, {rec['max_db']} dB above noise, no sonde decoded"
        self.logger.info(f'[SIGNAL] {title} - {text}')
        # Plain carriers (no sync words, or a waterfall column without a sonde)
        # are listed in the Signal Intelligence view only, no events bell entry.
        if self.notify_signals and rec['kind'] == 'framing_no_decode' \
                and not rec.get('blacklisted') and recent <= 2:
            _event(self.config, 'signal', title, text,
                   'warning' if rec['kind'] == 'framing_no_decode' else 'info',
                   freq_hz=rec['freq_hz'], signal=rec['id'], source=rec['source'])

    def _on_plain_carrier(self, freq_hz: int, first: float, last: float, res: dict):
        """IQ analysis: the automatic recording was an unmodulated carrier (removed).
        The signal records get modulation 'none' (listed, no event); with no record
        yet a carrier record is added so the next sighting is not recorded again."""
        n = self.signals.annotate(freq_hz, first, last, modulation='none', iq_discarded=True)
        if not n:
            self.signals.add({'source': 'channel', 'freq_hz': int(round(freq_hz / 1000.0) * 1000),
                              'first': round(first, 1), 'last': round(max(last, first), 1),
                              'device': '', 'max_snr': None, 'sync_words': 0, 'family': '',
                              'kind': 'carrier_no_framing', 'modulation': 'none', 'iq_discarded': True})

    def is_known_carrier(self, freq_hz: int, device: str = '') -> bool:
        """True when this frequency was seen before as a plain carrier (owxrx
        channel without any sync word, or a waterfall carrier without a sonde)
        within carrier_memory_days, never with framing of a known family, and
        the channel open now has no sync words either."""
        since = time.time() - self.carrier_days * 86400
        carrier = framing = False
        for r in self.signals.list(since):
            if abs(int(r.get('freq_hz') or 0) - int(freq_hz)) > 15000:
                continue
            if r.get('kind') == 'framing_no_decode' or (r.get('sync_words') or 0) > 0:
                framing = True
            elif r.get('kind') in ('carrier_no_framing', 'carrier_no_sonde'):
                carrier = True
        if not carrier or framing:
            return False
        for st in self.channels.open_undecoded(min_age=False):
            if (not device or st['device'] == device) and abs(st['freq_hz'] - int(freq_hz)) <= 15000 \
                    and st['sync_words'] > 0:
                return False
        return True

    def list_signals(self, days: Optional[float] = 1) -> dict:
        since = time.time() - float(days) * 86400 if days else 0
        recs = self.signals.list(since)
        recs.sort(key=lambda r: r['last'], reverse=True)
        return {'signals': recs, 'open': self.channels.open_undecoded()}
