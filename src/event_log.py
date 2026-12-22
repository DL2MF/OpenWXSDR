#!/usr/bin/env python3
"""
OpenWXSDR2 - operator event log (notifications)
================================================

Major events for the gateway operator, shown in the web UI's events panel
(top right) and kept in data/events/events.jsonl across restarts:

    service    service started / stopped
    sonde      sonde decoding started / landed
    manual     frequency entered manually
    waterfall  24 h waterfall PNG saved

One instance per process: get_event_log(). A sonde silent for
sonde_timeout_s (default 180 s) below landing_alt_m (default 500 m above
the station) after its descent is reported as landed; other losses are
not reported, and a sonde heard again within REPEAT_S of its last frame
gets no second 'decoding' event.
"""

from __future__ import annotations

import csv
import io
import json
import logging
import os
import threading
import time
from datetime import datetime, timezone
from typing import Dict, List, Optional

# Windows: OPENWXSDR_HOME (%ProgramData%\OpenWXSDR); Pi: the source tree
APP_ROOT = os.environ.get('OPENWXSDR_HOME') or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAX_EVENTS = 5000
REPEAT_S = 3 * 3600      # a sonde reappearing within this time is not announced again

_instance: Optional['EventLog'] = None
_instance_lock = threading.Lock()


def get_event_log(config: Optional[dict] = None) -> 'EventLog':
    global _instance
    with _instance_lock:
        if _instance is None:
            _instance = EventLog(config or {})
        return _instance


def _utc(ts: float) -> str:
    return datetime.fromtimestamp(ts, tz=timezone.utc).strftime('%Y-%m-%d %H:%M:%S')


class EventLog:
    def __init__(self, config: dict):
        cfg = ((config.get('webui', {}) or {}).get('events', {}) or {})
        self.dir = str(cfg.get('dir') or os.path.join(APP_ROOT, 'data', 'events'))
        self.path = os.path.join(self.dir, 'events.jsonl')
        self.reconfigure(config)
        self.logger = logging.getLogger('EventLog')
        self._lock = threading.Lock()
        self._events: List[dict] = []
        self._next_id = 1
        self._active: Dict[str, dict] = {}     # serial -> last frame info
        self._recent: Dict[str, dict] = {}     # serial -> info when it went silent (no repeat events)
        self._watcher: Optional[threading.Thread] = None
        self.on_sonde_silent = None            # callback(serial): flight analysis
        try:
            os.makedirs(self.dir, exist_ok=True)
        except OSError as e:
            self.logger.warning(f'Events: cannot create {self.dir}: {e}')
        self._load()

    def reconfigure(self, config: dict):
        """Settings from config (also after an in-process gateway restart on
        Android; the events file and the watcher stay)."""
        cfg = ((config.get('webui', {}) or {}).get('events', {}) or {})
        self.sonde_timeout_s = float(cfg.get('sonde_timeout_s', 180))
        self.landing_alt_m = float(cfg.get('landing_alt_m', 500))
        station = config.get('station', {}) or {}
        try:
            self.station_alt = float(station.get('alt', 0) or 0)
        except (TypeError, ValueError):
            self.station_alt = 0.0

    # --- storage ------------------------------------------------------------------

    def _load(self):
        try:
            with open(self.path, 'r', encoding='utf-8') as f:
                for line in f:
                    try:
                        self._events.append(json.loads(line))
                    except ValueError:
                        continue
        except OSError:
            pass
        if len(self._events) > MAX_EVENTS:
            self._events = self._events[-MAX_EVENTS:]
            self._rewrite()
        if self._events:
            self._next_id = int(self._events[-1].get('id', 0)) + 1

    def _rewrite(self):
        try:
            tmp = self.path + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                for e in self._events:
                    f.write(json.dumps(e, separators=(',', ':')) + '\n')
            os.replace(tmp, self.path)
        except OSError as e:
            self.logger.warning(f'Events: cannot write {self.path}: {e}')

    # --- events -------------------------------------------------------------------

    def add(self, kind: str, title: str, text: str = '', level: str = 'info', **data) -> dict:
        with self._lock:
            ev = {'id': self._next_id, 'ts': round(time.time(), 1), 'kind': kind, 'level': level,
                  'title': title, 'text': text}
            if data:
                ev['data'] = data
            self._next_id += 1
            self._events.append(ev)
            try:
                with open(self.path, 'a', encoding='utf-8') as f:
                    f.write(json.dumps(ev, separators=(',', ':')) + '\n')
            except OSError as e:
                self.logger.warning(f'Events: cannot write {self.path}: {e}')
            if len(self._events) > MAX_EVENTS + 500:
                self._events = self._events[-MAX_EVENTS:]
                self._rewrite()
        self.logger.info(f'[EVENT] {title}{" - " + text if text else ""}')
        return ev

    def list(self, since_id: int = 0, limit: int = 500) -> dict:
        with self._lock:
            out = [e for e in self._events if e['id'] > since_id]
            last = self._events[-1]['id'] if self._events else 0
        return {'events': out[-limit:], 'last_id': last, 'total': len(self._events),
                'active_sondes': len(self._active)}

    def clear(self):
        with self._lock:
            self._events = []
            self._rewrite()
        self.logger.info('Events cleared from the web UI')

    def export_csv(self) -> str:
        buf = io.StringIO()
        w = csv.writer(buf)
        w.writerow(['id', 'time_utc', 'kind', 'level', 'title', 'text'])
        with self._lock:
            for e in self._events:
                w.writerow([e['id'], _utc(e['ts']), e['kind'], e['level'], e['title'], e.get('text', '')])
        return buf.getvalue()

    # --- service ------------------------------------------------------------------

    def service_started(self, version: str, sdr_type: str):
        self.add('service', 'Service started', f'OpenWXSDR {version}, SDR {sdr_type}', 'success',
                 version=version, sdr=sdr_type)
        self._start_watcher()

    def service_stopped(self):
        self.add('service', 'Service stopped', '', 'warning')

    def manual_frequency(self, freq_hz: float, sonde_type: str, device: str, ok: bool, duration_min: int = 0):
        dur = 'until Start Scan' if not duration_min else f'{duration_min} min'
        if ok:
            self.add('manual', f'Manual frequency {freq_hz/1e6:.3f} MHz',
                     f'{sonde_type or "auto"}, {device or "auto SDR"}, {dur}', 'info',
                     freq_hz=int(freq_hz), sonde_type=sonde_type, device=device)
        else:
            self.add('manual', f'Manual frequency {freq_hz/1e6:.3f} MHz failed',
                     f'{sonde_type or "auto"}: outside every SDR window or decoder busy', 'warning',
                     freq_hz=int(freq_hz))

    def waterfall_saved(self, filename: str, auto: bool):
        self.add('waterfall', '24 h waterfall saved' + (' (daily)' if auto else ''), filename, 'info',
                 file=filename)

    # --- sondes -------------------------------------------------------------------

    def sonde_frame(self, serial: str, sonde_type: str, freq_hz: float, alt=None, vel_v=None,
                    lat=None, lon=None, device: str = ''):
        """Every decoded frame: the first one of a serial starts it."""
        if not serial:
            return
        now = time.time()
        with self._lock:
            info = self._active.get(serial)
            new = info is None
            if new:
                # Heard again after a gap (out of RX, other SDR): same flight, no new event.
                old = self._recent.pop(serial, None)
                if old is not None and now - old['last'] < REPEAT_S:
                    info, new = old, False
                else:
                    info = {'serial': serial, 'type': sonde_type, 'freq': freq_hz, 'first': now,
                            'frames': 0, 'max_alt': None, 'device': device}
                self._active[serial] = info
            info.update(last=now, alt=alt, vel_v=vel_v, lat=lat, lon=lon)
            info['frames'] += 1
            if freq_hz:
                info['freq'] = freq_hz
            if alt is not None and (info['max_alt'] is None or alt > info['max_alt']):
                info['max_alt'] = alt
        if new:
            extra = f', {alt:.0f} m' if isinstance(alt, (int, float)) else ''
            self.add('sonde', f'{sonde_type} {serial} decoding',
                     f'{freq_hz/1e6:.3f} MHz{extra}' + (f', {device}' if device else ''), 'success',
                     serial=serial, sonde_type=sonde_type, freq_hz=int(freq_hz or 0), alt=alt,
                     device=device)

    def check_lost(self, now: Optional[float] = None):
        """Sondes silent for sonde_timeout_s: 'landed' when low after the
        descent, otherwise kept quietly in case they are heard again."""
        now = now or time.time()
        with self._lock:
            gone = [i for i in self._active.values() if now - i['last'] > self.sonde_timeout_s]
            for i in gone:
                self._active.pop(i['serial'], None)
                self._recent[i['serial']] = i      # landed or not: no repeat events
            for serial in [s for s, i in self._recent.items() if now - i['last'] > REPEAT_S]:
                del self._recent[serial]
        for i in gone:
            if self.on_sonde_silent is not None:
                try:
                    self.on_sonde_silent(i['serial'])
                except Exception as e:
                    self.logger.debug(f'Events: analysis hook: {e}')
            if i.get('landed') or not self._is_landed(i):
                continue
            i['landed'] = True
            alt, lat, lon = i.get('alt'), i.get('lat'), i.get('lon')
            parts = [f'{i["freq"]/1e6:.3f} MHz', f'last {alt:.0f} m']
            if isinstance(lat, (int, float)) and isinstance(lon, (int, float)):
                parts.append(f'{lat:.5f}, {lon:.5f}')
            if isinstance(i.get('max_alt'), (int, float)):
                parts.append(f'max {i["max_alt"]:.0f} m')
            mins = (i['last'] - i['first']) / 60
            parts.append(f'{mins:.0f} min, {i["frames"]} frames')
            self.add('sonde', f'{i["type"]} {i["serial"]} landed', ', '.join(parts), 'info',
                     serial=i['serial'], sonde_type=i['type'], freq_hz=int(i['freq'] or 0),
                     alt=alt, lat=lat, lon=lon, max_alt=i.get('max_alt'))

    def _is_landed(self, i: dict) -> bool:
        """Last height below landing_alt_m above the station, after a descent."""
        alt, vel, top = i.get('alt'), i.get('vel_v'), i.get('max_alt')
        if not isinstance(alt, (int, float)) or alt - self.station_alt >= self.landing_alt_m:
            return False
        descending = isinstance(vel, (int, float)) and vel < -1
        came_down = isinstance(top, (int, float)) and top - alt > 1000
        return descending or came_down

    def _start_watcher(self):
        if self._watcher and self._watcher.is_alive():
            return

        def loop():
            while True:
                try:
                    self.check_lost()
                except Exception as e:
                    self.logger.debug(f'Events watcher: {e}')
                time.sleep(10)

        self._watcher = threading.Thread(target=loop, name='EventLog', daemon=True)
        self._watcher.start()
