#!/usr/bin/env python3
"""
OpenWXSDR2 - triggered IQ preservation (unidentified sonde detection, WP B)
==========================================================================

owxrx keeps the last pre_s seconds of every open channel's baseband in RAM
and, on a trigger, writes them and what follows as SigMF data
(data/iq/<device>_<UTC>_<Hz>.sigmf-data). This module is the Python side:

- owxrx command line (--iq-*), with the ring length fitted to the RAM;
- triggers OpenWXSDR decides: candidate sondes (encrypted RS41-SGM, PS-15,
  first heard high and descending, aircraft speed), the operator (dashboard),
  while owxrx triggers carriers without any decoded frame itself (--iq-auto);
- <base>.sigmf-meta (SigMF 1.0: UTC, frequency, rate, gain, receiver,
  antenna, ppm, trigger, software version, gaps as captures) and
  <base>.frames.jsonl (every frame caught on the channel during the
  recording: raw hex from owxrx, decoded or not, and the decoder JSON);
- data/iq/index.jsonl for the dashboard, and a disk quota (oldest first,
  recordings marked 'keep' are never removed).

Recordings replay through owxrx (see 'openwxsdr:replay' in the meta file).
"""

from __future__ import annotations

import json
import logging
import os
import shutil
import threading
import time
from datetime import datetime, timezone
from typing import Dict, List, Optional

# Windows: OPENWXSDR_HOME (%ProgramData%\OpenWXSDR); Pi: the source tree
APP_ROOT = os.environ.get('OPENWXSDR_HOME') or os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

DEFAULTS = {
    'enabled': True,
    'dir': 'data/iq',
    'pre_s': 60,             # ring per channel (reduced to fit the RAM budget)
    'format': 'ci8',         # ci8 | ci16
    'wide': False,           # ~240 kHz instead of the ~96 kHz channel baseband
    'auto_undecoded_s': 10,  # owxrx records a carrier without any frame after this long, 0 = off
                             # (below decoding idle 20 s, after which owxrx closes such a channel)
    'auto_repeat_s': 21600,  # the same carrier is auto-recorded at most this often
    'record_all': False,     # every channel (to test the recording path with known sondes)
    'max_s': 900,            # longest single recording
    'post_s': 120,           # an 'undecoded' recording ends this long after a decoder starts
    'candidate_s': 600,      # recording length for a candidate sonde
    'max_disk_mb': 2000,     # quota for data/iq (oldest removed first, 'keep' never)
    'min_free_mb': 1000,     # keep this much free on the disk: oldest recordings are removed,
                             # new ones refused / stopped below it (2.0.16.021)
    'ram_share': 0.15,       # share of the RAM the rings may take together
    'discard_plain_carriers': True,   # 2.0.16.024: automatic 'undecoded' recordings that turn out
                                      # to be an unmodulated carrier are removed after the analysis
}

ITEM_RE = r'[\w\-.]+'


def iq_config(config: dict) -> dict:
    u = (((config or {}).get('detection', {}) or {}).get('unidentified', {}) or {})
    cfg = dict(DEFAULTS)
    cfg.update({k: v for k, v in (u.get('iq', {}) or {}).items() if v is not None})
    if not bool(u.get('enabled', True)):
        cfg['enabled'] = False
    d = str(cfg['dir'])
    cfg['dir'] = os.path.normpath(d if os.path.isabs(d) else os.path.join(APP_ROOT, d))
    return cfg


def _mem_total_bytes() -> Optional[int]:
    if os.name == 'nt':
        from ..host_os import memory_total_bytes
        return memory_total_bytes()
    try:
        with open('/proc/meminfo', 'r') as f:
            for line in f:
                if line.startswith('MemTotal:'):
                    return int(line.split()[1]) * 1024
    except (OSError, ValueError, IndexError):
        pass
    return None


def fitted_pre_s(cfg: dict, sdrs: int, channels: int, mem: Optional[int] = None) -> float:
    """The ring length that keeps all rings within ram_share of the RAM."""
    want = float(cfg['pre_s'])
    mem = mem if mem is not None else _mem_total_bytes()
    if not mem:
        return want
    rate = 240000.0 if cfg.get('wide') else 96000.0
    per_s = rate * (4 if str(cfg.get('format')) == 'ci16' else 2)
    budget = mem * float(cfg.get('ram_share', 0.15))
    fit = budget / max(1, sdrs * channels) / per_s
    return max(10.0, min(want, round(fit)))


def _iso(ts: float) -> str:
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime('%Y-%m-%dT%H:%M:%S.%f')[:-3] + 'Z'


class IqStore:
    def __init__(self, config: dict, logger: Optional[logging.Logger] = None):
        self.config = config
        self.cfg = iq_config(config)
        self.enabled = bool(self.cfg['enabled'])
        self.dir = self.cfg['dir']
        self.logger = logger or logging.getLogger('IqStore')
        self._lock = threading.Lock()
        self._active: Dict[str, dict] = {}       # file -> recording info
        self.engine = None                      # OwxEngineManager (record commands)
        # AnalysisService: freq_hz, device -> True when the frequency is a known,
        # recurring plain carrier (no sync words ever) - not auto-recorded again.
        self.known_carrier = None
        self._suppressed: set = set()           # files stopped at start, removed when owxrx ends them
        # AnalysisService: freq_hz, first, last, result -> marks the signal as a plain carrier.
        self.on_plain_carrier = None
        self._classified: Dict[str, dict] = {}
        self._cls_queue: List[str] = []
        self._cls_thread: Optional[threading.Thread] = None
        self._replay_jobs: Dict[str, dict] = {}
        self._audio_lock = threading.Lock()
        self.pre_s = float(self.cfg['pre_s'])
        if self.enabled:
            try:
                os.makedirs(self.dir, exist_ok=True)
            except OSError as e:
                self.logger.warning(f'IQ: cannot create {self.dir}: {e}')
                self.enabled = False
        try:
            with open(os.path.join(self.dir, 'classified.json'), 'r', encoding='utf-8') as f:
                self._classified = json.load(f) or {}
        except (OSError, ValueError):
            self._classified = {}

    # --- owxrx ---------------------------------------------------------------------

    def owxrx_args(self, sdrs: int, channels: int) -> List[str]:
        if not self.enabled:
            return []
        c = self.cfg
        self.pre_s = fitted_pre_s(c, sdrs, channels)
        args = ['--iq-dir', self.dir, '--iq-pre', f'{self.pre_s:g}', '--iq-max', f"{float(c['max_s']):g}",
                '--iq-post', f"{float(c['post_s']):g}", '--iq-format', 'ci16' if str(c['format']) == 'ci16' else 'ci8',
                '--iq-auto', f"{float(c['auto_undecoded_s']):g}", '--iq-repeat', f"{float(c['auto_repeat_s']):g}"]
        if c.get('wide'):
            args.append('--iq-wide')
        if c.get('record_all'):
            args.append('--iq-all')
        return args

    def on_event(self, worker, msg: dict):
        """owxrx {"type":"iq"}: started / stopped / error."""
        ev, path = msg.get('event'), str(msg.get('file') or '')
        if ev == 'error':
            self.logger.warning(f"IQ {worker.device_serial}: {msg.get('msg')} ({path})")
            return
        if ev == 'started':
            freq = int(msg.get('freq') or 0)
            if (msg.get('reason') or '') == 'undecoded' and self.known_carrier is not None:
                try:
                    carrier = bool(self.known_carrier(freq, worker.device_serial))
                except Exception:
                    carrier = False
                if carrier:
                    with self._lock:
                        self._suppressed.add(path)
                    self.logger.info(f"IQ: {freq/1e6:.3f} MHz is a recurring plain carrier "
                                     f"(no sync words), not recorded again")
                    try:
                        worker.send(f'record_stop {freq}')
                    except Exception:
                        pass
                    return
            if self._low_disk(make_room=True):
                # Disk (nearly) full: owxrx started on its own (--iq-auto), stop it at once.
                self.logger.warning(f"IQ: only {self._free_mb():.0f} MB free (< min_free_mb "
                                    f"{self.cfg['min_free_mb']} MB), recording on "
                                    f"{int(msg.get('freq') or 0)/1e6:.3f} MHz stopped")
                try:
                    worker.send(f"record_stop {int(msg.get('freq') or 0)}")
                except Exception:
                    pass
            info = {'file': path, 'device': worker.device_serial, 'label': worker.label, 'freq': int(msg.get('freq') or 0),
                    'reason': msg.get('reason') or '', 'started': float(msg.get('time') or time.time()),
                    'pre_s': msg.get('pre_s'), 'serials': {}, 'gain': worker.tuner_gain(),
                    'ppm': (worker.device_config or {}).get('ppm', 0), 'kind': worker.kind,
                    'sample_rate': getattr(worker, 'sample_rate', None), 'sweep': bool(worker.sweep)}
            with self._lock:
                self._active[path] = info
            self.logger.info(f"IQ recording {os.path.basename(path)} started ({info['reason']}, "
                             f"{info['pre_s']} s before the trigger)")
            # A meta file right away: should the service stop before owxrx
            # reports the end, the recording is still usable (length = file size).
            try:
                t0 = info['started'] - float(msg.get('pre_s') or 0)
                self._finish(info, dict(msg, samples=0, why='incomplete', segments=[[0, t0]]), final=False)
            except Exception as e:
                self.logger.debug(f'IQ: preliminary meta: {e}')
            return
        if ev == 'stopped':
            with self._lock:
                suppressed = path in self._suppressed
                self._suppressed.discard(path)
            if suppressed:
                base = path[:-len('.sigmf-data')] if path.endswith('.sigmf-data') else path
                for f in {path, base + '.sigmf-meta', base + '.frames.jsonl'}:
                    try:
                        os.remove(f)
                    except OSError:
                        pass
                return
            with self._lock:
                info = self._active.pop(path, None) or {'file': path, 'device': worker.device_serial,
                                                        'freq': int(msg.get('freq') or 0), 'serials': {},
                                                        'reason': msg.get('reason') or ''}
            try:
                self._finish(info, msg)
            except Exception as e:
                self.logger.error(f'IQ: {path}: {e}', exc_info=True)

    def _frames_path(self, data_path: str) -> str:
        return data_path[:-len('.sigmf-data')] + '.frames.jsonl' if data_path.endswith('.sigmf-data') else data_path + '.frames.jsonl'

    def _active_for(self, device: str, freq: int) -> Optional[dict]:
        with self._lock:
            for info in self._active.values():
                if info['device'] == device and abs(info['freq'] - int(freq or 0)) <= 15000:
                    return info
        return None

    def on_raw(self, worker, msg: dict):
        info = self._active_for(worker.device_serial, msg.get('freq'))
        if info:
            self._append(info['file'], msg)

    def on_frame(self, worker, msg: dict):
        """A decoded frame (decoder JSON): kept with the recording of its channel."""
        info = self._active_for(worker.device_serial, msg.get('freq'))
        if not info:
            return
        serial = str(msg.get('serial') or '')
        if serial:
            s = info['serials'].setdefault(serial, {'type': msg.get('subtype') or msg.get('sonde_type'),
                                                    'first': msg.get('time'), 'frames': 0})
            s['last'] = msg.get('time')
            s['frames'] += 1
        self._append(info['file'], msg)

    def _append(self, data_path: str, msg: dict):
        try:
            with open(self._frames_path(data_path), 'a', encoding='utf-8') as f:
                f.write(json.dumps(msg, separators=(',', ':')) + '\n')
        except OSError:
            pass

    # --- SigMF ---------------------------------------------------------------------

    def _finish(self, info: dict, msg: dict, final: bool = True):
        from .. import __version__
        path = info['file']
        rate = float(msg.get('rate') or 0)
        scale = float(msg.get('scale') or 1)
        fmt = 'ci16_le' if msg.get('format') == 'ci16_le' else 'ci8'
        samples = int(msg.get('samples') or 0)
        segs = msg.get('segments') or [[0, info.get('started', time.time())]]
        st = (self.config.get('station', {}) or {})
        freq = int(msg.get('freq') or info['freq'])
        captures = [{'core:sample_start': int(i), 'core:frequency': freq, 'core:datetime': _iso(float(t))}
                    for i, t in segs]
        annotations = []
        t0 = float(segs[0][1]) if segs else 0.0
        for serial, s in info.get('serials', {}).items():
            try:
                a = max(0, int((float(s['first']) - t0) * rate))
                b = min(samples, int((float(s['last']) - t0) * rate) + 1)
            except (TypeError, ValueError):
                continue
            annotations.append({'core:sample_start': a, 'core:sample_count': max(1, b - a),
                                'core:label': f"{s.get('type') or ''} {serial}".strip(),
                                'core:comment': f"{s['frames']} decoded frames"})
        replay = (f"owxrx --stdin --format {'ci16' if fmt == 'ci16_le' else 'ci8'} --rate {rate:g} "
                  f"--iq-scale {scale:g} --freq {freq} --pin {freq} --no-scan < {os.path.basename(path)}")
        meta = {
            'global': {
                'core:datatype': fmt,
                'core:sample_rate': rate,
                'core:version': '1.0.0',
                'core:recorder': f'OpenWXSDR {__version__} owxrx',
                'core:hw': f"{info.get('label', '')} {info.get('device', '')}, gain {info.get('gain')}",
                'core:description': f"Channel {freq/1e6:.3f} MHz, trigger {info.get('reason')}",
                'core:geolocation': ({'type': 'Point', 'coordinates': [st.get('lon'), st.get('lat'), st.get('alt', 0)]}
                                     if st.get('lat') is not None and st.get('lon') is not None else None),
                'openwxsdr:trigger': info.get('reason'),
                'openwxsdr:stopped': msg.get('why'),
                'openwxsdr:pre_trigger_s': msg.get('pre_s'),
                'openwxsdr:scale': scale,
                'openwxsdr:scale_note': 'stored value = baseband sample (1.0 = SDR full scale) x scale',
                'openwxsdr:channel_hz': freq,
                'openwxsdr:baseband': 'wide (first decimation stage)' if self.cfg.get('wide') else 'channel (+-24 kHz filter)',
                'openwxsdr:device': info.get('device'),
                'openwxsdr:sdr_kind': info.get('kind'),
                'openwxsdr:sdr_sample_rate': info.get('sample_rate'),
                'openwxsdr:gain': info.get('gain'),
                'openwxsdr:ppm': info.get('ppm'),
                'openwxsdr:band_sweep': info.get('sweep'),
                'openwxsdr:station': st.get('callsign'),
                'openwxsdr:antenna': st.get('antenna') or (self.config.get('sdr', {}) or {}).get('antenna'),
                'openwxsdr:software': f'OpenWXSDR {__version__}',
                'openwxsdr:decoded': info.get('serials', {}),
                'openwxsdr:replay': replay,
            },
            'captures': captures,
            'annotations': annotations,
        }
        meta['global'] = {k: v for k, v in meta['global'].items() if v is not None}
        base = path[:-len('.sigmf-data')] if path.endswith('.sigmf-data') else path
        with open(base + '.sigmf-meta', 'w', encoding='utf-8') as f:
            json.dump(meta, f, indent=1)
        size = os.path.getsize(path) if os.path.exists(path) else 0
        rec = {'name': os.path.basename(base), 'device': info.get('device'), 'freq_hz': freq,
               'reason': info.get('reason'), 'why': msg.get('why'), 'start': t0,
               'duration_s': round(samples / rate, 1) if rate else 0, 'pre_s': msg.get('pre_s'),
               'gaps': max(0, len(segs) - 1), 'bytes': size, 'rate': rate, 'format': fmt,
               'serials': sorted(info.get('serials', {}).keys())}
        if not final:
            rec['incomplete'] = True
        with open(os.path.join(self.dir, 'index.jsonl'), 'a', encoding='utf-8') as f:
            f.write(json.dumps(rec, separators=(',', ':')) + '\n')
        if not final:
            return
        self.logger.info(f"IQ recording {rec['name']} saved: {rec['duration_s']} s, {size/1e6:.1f} MB, "
                         f"stopped ({msg.get('why')})")
        if self._plain_candidate(rec):
            # Automatic recording of a carrier without any frame: analysed first;
            # a plain carrier is removed and raises no event (2.0.16.024).
            self.classify_later(rec['name'])
            self.enforce_quota()
            return
        try:
            from ..event_log import get_event_log
            get_event_log(self.config).add('iq', f"IQ recording {freq/1e6:.3f} MHz saved",
                                           f"{rec['duration_s']:.0f} s, {size/1e6:.1f} MB, trigger {rec['reason']}"
                                           + (f", {', '.join(rec['serials'])}" if rec['serials'] else ''),
                                           'info', file=rec['name'], freq_hz=freq)
        except Exception:
            pass
        self.enforce_quota()

    # --- triggers ------------------------------------------------------------------

    def record(self, freq_hz: float, seconds: float, reason: str, device: Optional[str] = None) -> bool:
        if not self.enabled or self.engine is None:
            return False
        if self._low_disk(make_room=True):
            self.logger.warning(f'IQ: only {self._free_mb():.0f} MB free, no recording ({reason})')
            return False
        return bool(self.engine.record_iq(freq_hz, seconds, reason, device))

    def candidate(self, freq_hz: float, reason: str, device: Optional[str] = None):
        if self.enabled and freq_hz:
            ok = self.record(freq_hz, float(self.cfg['candidate_s']), 'candidate:' + reason, device)
            if not ok:
                self.logger.info(f'IQ: no channel for candidate {reason} on {freq_hz/1e6:.3f} MHz')

    # --- listing, quota ------------------------------------------------------------

    def recordings(self) -> List[dict]:
        out: Dict[str, dict] = {}
        try:
            with open(os.path.join(self.dir, 'index.jsonl'), 'r', encoding='utf-8') as f:
                for line in f:
                    try:
                        r = json.loads(line)
                        out[r['name']] = r
                    except (ValueError, KeyError):
                        continue
        except OSError:
            pass
        res = []
        with self._lock:
            # owxrx gone without reporting the end (killed): not 'recording' forever.
            stale = time.time() - float(self.cfg['max_s']) - 120
            for k in [k for k, i in self._active.items() if i['started'] < stale]:
                del self._active[k]
            active = {os.path.basename(i['file'])[:-len('.sigmf-data')] for i in self._active.values()}
        for name, r in out.items():
            if name in active:
                continue
            data = os.path.join(self.dir, name + '.sigmf-data')
            if not os.path.exists(data):
                continue
            r['keep'] = os.path.exists(os.path.join(self.dir, name + '.keep'))
            r['bytes'] = os.path.getsize(data)
            if r.get('incomplete') and r.get('rate'):
                # The service stopped during the recording: length from the file.
                r['duration_s'] = round(r['bytes'] / (4 if r.get('format') == 'ci16_le' else 2) / r['rate'], 1)
                r['why'] = 'incomplete (service stopped)'
            r['frames_file'] = os.path.exists(os.path.join(self.dir, name + '.frames.jsonl'))
            c = self._classified.get(name)
            if c:
                r['modulation'] = c.get('class')
            rp = os.path.join(self.dir, name + '.replay.json')
            if os.path.exists(rp):
                r['replayed'] = True
            res.append(r)
        with self._lock:
            for info in self._active.values():
                res.append({'name': os.path.basename(info['file'])[:-len('.sigmf-data')], 'device': info['device'],
                            'freq_hz': info['freq'], 'reason': info['reason'], 'start': info['started'],
                            'recording': True, 'serials': sorted(info['serials'])})
        res.sort(key=lambda r: r.get('start') or 0, reverse=True)
        return res

    def set_keep(self, name: str, keep: bool) -> bool:
        p = os.path.join(self.dir, os.path.basename(name) + '.keep')
        if not os.path.exists(os.path.join(self.dir, os.path.basename(name) + '.sigmf-data')):
            return False
        try:
            if keep:
                open(p, 'a').close()
            elif os.path.exists(p):
                os.remove(p)
        except OSError:
            return False
        return True

    # --- disk space ---------------------------------------------------------------

    def _free_mb(self) -> float:
        try:
            return shutil.disk_usage(self.dir).free / 1e6
        except OSError:
            return float('inf')

    def _low_disk(self, make_room: bool = False) -> bool:
        need = float(self.cfg.get('min_free_mb') or 0)
        if need <= 0:
            return False
        if make_room and self._free_mb() < need:
            self.enforce_quota()
        return self._free_mb() < need

    def _all_recordings(self) -> List[dict]:
        """Indexed recordings plus .sigmf-data files the index does not know
        (index write failed on a full disk, service killed): those were never
        removed by the quota before."""
        recs = [r for r in self.recordings() if not r.get('recording')]
        known = {r['name'] for r in recs}
        with self._lock:
            active = {os.path.basename(i['file']) for i in self._active.values()}
        try:
            names = os.listdir(self.dir)
        except OSError:
            names = []
        for n in names:
            if not n.endswith('.sigmf-data') or n in active or n[:-len('.sigmf-data')] in known:
                continue
            path = os.path.join(self.dir, n)
            try:
                st = os.stat(path)
            except OSError:
                continue
            if time.time() - st.st_mtime < 120:      # still being written
                continue
            base = n[:-len('.sigmf-data')]
            recs.append({'name': base, 'bytes': st.st_size, 'start': st.st_mtime,
                         'keep': os.path.exists(os.path.join(self.dir, base + '.keep'))})
        return recs

    def housekeeping(self):
        """Every minute: quota + free space; running recordings are stopped when
        the disk is (nearly) full; older automatic recordings not analysed yet are
        checked for plain carriers."""
        if not self.enabled:
            return
        self.enforce_quota()
        try:
            pending = [r['name'] for r in self.recordings()
                       if not r.get('recording') and self._plain_candidate(r) and r['name'] not in self._classified]
            for name in pending[:5]:
                self.classify_later(name)
        except Exception as e:
            self.logger.debug(f'IQ: classification scan: {e}')
        if not self._low_disk() or self.engine is None:
            return
        with self._lock:
            running = [(i['device'], i['freq']) for i in self._active.values()]
        for device, freq in running:
            for w in getattr(self.engine, '_workers', []):
                if w.device_serial == device:
                    try:
                        w.send(f'record_stop {int(freq)}')
                    except Exception:
                        pass
        if running:
            self.logger.warning(f'IQ: only {self._free_mb():.0f} MB free, {len(running)} recording(s) stopped')

    def enforce_quota(self):
        limit = float(self.cfg.get('max_disk_mb') or 0) * 1e6
        need = float(self.cfg.get('min_free_mb') or 0)
        if limit <= 0 and need <= 0:
            return
        recs = self._all_recordings()
        total = sum(r['bytes'] for r in recs)
        for r in sorted(recs, key=lambda r: r.get('start') or 0):
            over = limit > 0 and total > limit
            if not over and not (need > 0 and self._free_mb() < need):
                break
            if r.get('keep'):
                continue
            for ext in ('.sigmf-data', '.sigmf-meta', '.frames.jsonl', '.spectrum.json', '.wav', '.replay.json'):
                try:
                    os.remove(os.path.join(self.dir, r['name'] + ext))
                except OSError:
                    pass
            total -= r['bytes']
            self.logger.info(f"IQ quota ({limit/1e6:.0f} MB, min free {need:.0f} MB): removed {r['name']}")

    # --- plain carriers (2.0.16.024) ------------------------------------------------

    def _plain_candidate(self, rec: dict) -> bool:
        """An automatic 'undecoded' recording with no decoded frame and no raw
        (sync-word) frame, not marked keep."""
        if (rec.get('reason') or '') != 'undecoded' or rec.get('serials'):
            return False
        if not self.cfg.get('discard_plain_carriers', True):
            return False
        name = rec.get('name') or ''
        if os.path.exists(os.path.join(self.dir, name + '.keep')):
            return False
        try:
            with open(os.path.join(self.dir, name + '.frames.jsonl'), 'r', encoding='utf-8') as f:
                for line in f:
                    if '"raw"' in line or '"frame"' in line or '"serial"' in line:
                        return False
        except OSError:
            pass
        return True

    def classify_later(self, name: str):
        with self._lock:
            if name in self._cls_queue:
                return
            self._cls_queue.append(name)
            if self._cls_thread and self._cls_thread.is_alive():
                return
            self._cls_thread = threading.Thread(target=self._classify_worker, name='IqClassify', daemon=True)
            self._cls_thread.start()

    def _classify_worker(self):
        while True:
            with self._lock:
                if not self._cls_queue:
                    return
                name = self._cls_queue.pop(0)
            try:
                self.classify(name)
            except Exception as e:
                self.logger.warning(f'IQ: analysis of {name} failed: {e}')
                self._classified[name] = {'class': 'error', 'error': str(e), 't': round(time.time())}
                self._save_classified()

    def _meta(self, name: str) -> dict:
        try:
            with open(os.path.join(self.dir, name + '.sigmf-meta'), 'r', encoding='utf-8') as f:
                return json.load(f).get('global', {})
        except (OSError, ValueError):
            return {}

    def _save_classified(self):
        try:
            # Forget recordings that are gone.
            for k in [k for k in self._classified
                      if not os.path.exists(os.path.join(self.dir, k + '.sigmf-data'))
                      and not self._classified[k].get('discarded')]:
                del self._classified[k]
            if len(self._classified) > 5000:
                for k in sorted(self._classified, key=lambda k: self._classified[k].get('t', 0))[:1000]:
                    del self._classified[k]
            tmp = os.path.join(self.dir, 'classified.json.tmp')
            with open(tmp, 'w', encoding='utf-8') as f:
                json.dump(self._classified, f, separators=(',', ':'))
            os.replace(tmp, os.path.join(self.dir, 'classified.json'))
        except OSError:
            pass

    def classify(self, name: str) -> dict:
        from .iq_tools import classify_modulation
        data = os.path.join(self.dir, name + '.sigmf-data')
        g = self._meta(name)
        rate = float(g.get('core:sample_rate') or 0)
        if not os.path.exists(data) or rate <= 0:
            return {}
        res = classify_modulation(data, g.get('core:datatype') or 'ci8', rate, float(g.get('openwxsdr:scale') or 1.0))
        res['t'] = round(time.time())
        freq = int(g.get('openwxsdr:channel_hz') or 0)
        size = os.path.getsize(data)
        rec = next((r for r in self.recordings() if r.get('name') == name), {})
        if res['class'] == 'unmodulated' and self._plain_candidate(dict(rec, name=name, reason='undecoded')):
            for ext in ('.sigmf-data', '.sigmf-meta', '.frames.jsonl', '.spectrum.json', '.wav', '.replay.json'):
                try:
                    os.remove(os.path.join(self.dir, name + ext))
                except OSError:
                    pass
            res.update(discarded=True, freq_hz=freq, bytes=size)
            self.logger.info(f'IQ: {name} is an unmodulated carrier ({freq/1e6:.3f} MHz, '
                             f'{res.get("plain_share")} of the pieces CW-like) - removed, {size/1e6:.1f} MB freed')
            if self.on_plain_carrier:
                try:
                    start = float(rec.get('start') or time.time())
                    self.on_plain_carrier(freq, start, start + float(rec.get('duration_s') or 0), res)
                except Exception as e:
                    self.logger.debug(f'IQ: plain carrier note: {e}')
        elif res['class'] == 'modulated':
            self.logger.info(f'IQ: {name} carries modulation without a decode - kept')
            try:
                from ..event_log import get_event_log
                get_event_log(self.config).add('iq', f"IQ recording {freq/1e6:.3f} MHz saved",
                                               f"modulated signal, no decode, {size/1e6:.1f} MB", 'info',
                                               file=name, freq_hz=freq)
            except Exception:
                pass
        self._classified[name] = res
        self._save_classified()
        return res

    # --- replay / listen (2.0.16.024) ---------------------------------------------------

    def _check_name(self, name: str) -> Optional[str]:
        import re
        if not re.fullmatch(ITEM_RE, name or '') or '..' in name:
            return None
        data = os.path.join(self.dir, name + '.sigmf-data')
        return data if os.path.exists(data) else None

    def replay_status(self, name: str) -> dict:
        job = self._replay_jobs.get(name)
        if job and job.get('running'):
            return {'running': True, 'started': job['started']}
        try:
            with open(os.path.join(self.dir, name + '.replay.json'), 'r', encoding='utf-8') as f:
                return dict(json.load(f), running=False)
        except (OSError, ValueError):
            return {'running': False, 'error': (job or {}).get('error')}

    def replay_async(self, name: str, owxrx: Optional[str]) -> dict:
        data = self._check_name(name)
        if not data:
            return {'success': False, 'message': 'recording not found'}
        if not owxrx:
            return {'success': False, 'message': 'owxrx binary not found (native/owxrx/build/owxrx)'}
        if any(j.get('running') for j in self._replay_jobs.values()):
            return {'success': False, 'message': 'another replay is running'}
        g = self._meta(name)
        rate = float(g.get('core:sample_rate') or 0)
        if rate <= 0:
            return {'success': False, 'message': 'no sample rate in the meta file (recording not finished?)'}
        job = self._replay_jobs[name] = {'running': True, 'started': time.time()}

        def run():
            from .iq_tools import replay
            try:
                res = replay(owxrx, data, g.get('core:datatype') or 'ci8', rate, float(g.get('openwxsdr:scale') or 1.0),
                             int(g.get('openwxsdr:channel_hz') or 0))
                with open(os.path.join(self.dir, name + '.replay.json'), 'w', encoding='utf-8') as f:
                    json.dump(res, f, separators=(',', ':'))
                self.logger.info(f"IQ replay {name}: {res['frames']} frames, "
                                 f"{', '.join(s['serial'] or '?' for s in res['sondes']) or 'no sonde'}")
                job['running'] = False
            except Exception as e:
                self.logger.warning(f'IQ replay {name}: {e}')
                job.update(running=False, error=str(e))
        threading.Thread(target=run, name='IqReplay', daemon=True).start()
        return {'success': True}

    def audio_path(self, name: str, max_s: float = 600.0) -> Optional[str]:
        """FM-demodulated audio as WAV (made once, removed with the recording)."""
        from .iq_tools import fm_audio_wav
        data = self._check_name(name)
        if not data:
            return None
        wav = os.path.join(self.dir, name + '.wav')
        with self._audio_lock:
            if os.path.exists(wav) and os.path.getmtime(wav) >= os.path.getmtime(data):
                return wav
            g = self._meta(name)
            rate = float(g.get('core:sample_rate') or 0)
            if rate <= 0:
                return None
            fm_audio_wav(data, g.get('core:datatype') or 'ci8', rate, float(g.get('openwxsdr:scale') or 1.0),
                         wav, max_s=max_s)
        return wav
