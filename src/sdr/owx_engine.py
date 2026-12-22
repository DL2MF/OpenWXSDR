"""
# =============================================================================
#  OpenWX -- Open Weather Radiosonde Telemetry System
# =============================================================================
#
#  File   : owx_engine.py
#  Author : M.F. Guenther, DL2MF - DL2MF@darc.de
#  License: GNU General Public License v2.0 (GPL-2.0)
#
#  This program is free software; you can redistribute it and/or modify
#  it under the terms of the GNU General Public License as published by
#  the Free Software Foundation; version 2 of the License.
#
#  This program is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
#  GNU General Public License for more details.
#
#  You should have received a copy of the GNU General Public License
#  along with this program. If not, see <https://www.gnu.org/licenses/>.
#
# -----------------------------------------------------------------------------
#  Description
# -----------------------------------------------------------------------------
#
#  RTL-SDR and Airspy receiver backend built on owxrx (native/owxrx), the
#  OpenWXDroid receiver core with OpenWXDeck's RS41/RS92/DFM/M10/M20 decoders
#  and (2.0.16.012) an iMet-4 / iMet-1 Bell-202 AFSK decoder.
#
#  One owxrx process per SDR covers its whole window (RTL-SDR 2.4 MHz, Airspy
#  Mini 6 MHz, Airspy R2 10 MHz) and decodes every sonde in it in parallel -
#  no scan/decode switching, no dft_detect, no rtl_fm restarts. With
#  detection.band_sweep one SDR steps through 400-406 MHz in segments and
#  stays longer where sondes are. owxrx writes JSON lines (frames, channel
#  status, spectrum) and takes commands on stdin (pinned channels, gain).
#
#  Classes:
#    OwxDongle         One SDR: owxrx process, its channels, pins, spectrum
#    OwxEngineManager  All dongles; the decoder_manager interface web_server.py
#                      already uses (get_worker_status, get_spectrum_for_receiver,
#                      start_manual_decoder_on, runtime config, health)
#
#  Channels pinned (kept open whatever the scan sees) come from:
#    detection.priority_frequency, detection.fixed_channels (enabled),
#    the web UI's manual decoder, and the Import API (import_api.enabled).
#
# =============================================================================
"""

import gzip
import hashlib
import json
import logging
import math
import os
import queue
import re
import shutil
import subprocess
from ..host_os import (IS_WINDOWS, find_owxcore_library, find_owxrx_binary, kill_with_parent,
                       owxrx_mode, popen_kwargs, usb_fd)
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime, timezone
from types import SimpleNamespace
from typing import Callable, Dict, List, Optional

from .spectrum_history import SpectrumHistory
from .landing_pin import LandingPins, landing_pin_config, station_position
from .snr_calibration import SnrCalibration
from .sweep_learner import SweepLearner, learner_settings, sweep_mode
from ..event_log import get_event_log
from ..analysis.service import get_analysis
from ..decoders.models import SondeTelemetry, SondePosition, SondeVelocity, SondeEnvironment

OWXRX_VERSION = '2.0.18.009'
RS92_SERIAL = re.compile(r'^[A-Z][0-9]{7}$')
# 2.0.17.001: M10/M20 serial as printed on the sonde, AAB-C-DDDDD (year digit,
# month 01-12, one digit, five digits), e.g. 506-2-14816.
M10_SERIAL = re.compile(r'^[0-9](0[1-9]|1[0-2])-[0-9]-[0-9]{5}$')

# Two carriers closer than this are one sonde (owxrx uses the same spacing).
CHANNEL_SPACING_HZ = 12_000

# owxrx only opens channels this far from the centre (dongle filter roll-off).
USABLE_HALF_SPAN = 0.45
# Several SDRs: a sonde belongs to the SDR that decodes it nearest its window
# centre; the others leave it alone ('yield') until it was silent this long.
OWNER_TIMEOUT_S = 30.0
OWNER_TAKEOVER_HZ = 100e3     # how much more central another SDR must be to take a sonde over

SUPPORTED_TYPES = ('RS41', 'RS92', 'DFM', 'M10', 'M20', 'IMET')


def imet_serial(power_on_utc: int, frequency_hz: float) -> str:
    """radiosonde_auto_rx's iMet id (sonde_specific.imet_unique_id): the sonde
    sends no serial, so every receiver hashes its power-on time with the
    frequency rounded to 100 kHz. owxrx already subtracts the frame counter
    (halved for an iMet-1). Returns the 8 hex digits SondeHub uses as serial
    (auto_rx: 'IMET-' + these)."""
    when = datetime.fromtimestamp(int(power_on_utc), tz=timezone.utc)
    freq = round(float(frequency_hz) / 1e6 * 10.0) / 10.0
    text = when.strftime('%Y-%m-%dT%H:%M:%SZ') + ('%.3f MHz' % freq) + 'SONDE'
    return hashlib.sha256(text.encode('ascii')).hexdigest().upper()[-8:]


def imet_fix_serial(msg: dict) -> None:
    """owxrx sends an iMet frame with a provisional serial (IM + power-on time)
    and 'power_on'; replace it with the id SondeHub and other receivers use,
    before ownership, duplicates and uploads see it."""
    try:
        freq = float(msg.get('sonde_freq') or msg.get('freq') or 0)
        if freq > 0:
            msg['owx_serial'] = msg.get('serial')
            msg['serial'] = imet_serial(int(msg['power_on']), freq)
    except (TypeError, ValueError, OverflowError, OSError):
        pass


def _mhz_or_hz(value) -> int:
    v = float(value)
    return int(round(v * 1e6)) if v < 10_000 else int(round(v))


def _seconds(value, default: float) -> float:
    try:
        return max(0.0, float(value))
    except (TypeError, ValueError):
        return float(default)


def rtlsdr_devices(config: dict) -> List[dict]:
    """The RTL-SDR list from config.yaml, normalised.

    Accepts the classic form (sdr.rtlsdr.devices: [...]) the web UI's config
    editor reads and writes, and a bare list under sdr.rtlsdr. Frequencies
    may be given in Hz or MHz; gain 0 or 'auto' means tuner AGC.
    """
    rtl = (config.get('sdr', {}) or {}).get('rtlsdr', {}) or {}
    devices = rtl.get('devices', []) if isinstance(rtl, dict) else rtl
    # Overload protection: seconds between signal checks, 0 = off. A device
    # entry may override the sdr.rtlsdr default.
    default_check = rtl.get('gain_check_interval', 60) if isinstance(rtl, dict) else 60
    out = []
    for i, d in enumerate(devices or []):
        if not isinstance(d, dict):
            continue
        gain = d.get('gain', 'auto')
        if gain in (None, 0, '0', 'auto', 'AUTO'):
            gain = 'auto'
        out.append({
            'serial': str(d.get('serial', '') or '').strip(),
            'index': d.get('index', i if not d.get('serial') else None),
            'center_freq': _mhz_or_hz(d.get('center_freq', 403_500_000)),
            'sample_rate': int(d.get('sample_rate', 2_400_000)),
            'gain': gain,
            'ppm': int(d.get('ppm_error', d.get('ppm', 0)) or 0),
            'bias_tee': bool(d.get('bias_tee', False)),
            'gain_check_interval': _seconds(d.get('gain_check_interval', default_check), 60),
            'kind': 'rtlsdr',
            'band_sweep': d.get('band_sweep'),
            'sweep_gain': d.get('sweep_gain'),
            'snr_offset_db': d.get('snr_offset_db'),
            'snr_segment_offsets': d.get('snr_segment_offsets'),
        })
    return out


def band_sweep_config(config: dict) -> dict:
    """detection.band_sweep (the OpenWXSDR 1.0.62 key), normalised.

    enabled: one SDR covers band_min_hz..band_max_hz by stepping through
    segments; dwell_s (empty segment), probe_s (new carrier, waiting for a
    first frame) and hold_s (segment with a sonde, 0 = stay while heard).
    A device entry's own band_sweep: true/false overrides 'enabled'.
    max_gain (RTL-SDR, dB): tuner gain while sweeping. Tuner AGC re-settles
    on every hop and runs the R820T near full gain, so a sweeping dongle set
    to auto gets this fixed gain, a higher manual gain is capped to it;
    0 = off (device gain as configured). A device's sweep_gain wins.
    sonde_keep_s (2.0.18.006, owxrx --sonde-keep): a decoded sonde's
    decoder state, serial and carrier offset are kept this long after its
    last frame while the sweep is elsewhere (before: idle_timeout_s).

    2.0.18.005 mode: fixed (default, the sweep as before), dynamic
    (dynamic_focus_s on the SDR's center_freq, then dynamic_sweep_s sweep)
    or ai (learns the busy channels, see sweep_learner.py). 'band_sweep:
    dynamic' (a mode instead of the dict) or a device's band_sweep: 'ai'
    enable the sweep with that mode; enabled: true alone stays 'fixed'.
    """
    det = (config.get('detection', {}) or {})
    sw = det.get('band_sweep', {}) or {}
    if not isinstance(sw, dict):
        sw = {'enabled': bool(sw), 'mode': sw} if sweep_mode(sw) else {'enabled': bool(sw)}
    mode = sweep_mode(sw.get('mode')) or 'fixed'
    return {
        'enabled': bool(sw.get('enabled', False)),
        'mode': mode,
        'dynamic_focus_s': max(10.0, _seconds(sw.get('dynamic_focus_s', 240), 240)),
        'dynamic_sweep_s': max(5.0, _seconds(sw.get('dynamic_sweep_s', 60), 60)),
        'ai': learner_settings(sw),
        'low': _mhz_or_hz(sw.get('band_min_hz', 400_000_000)),
        'high': _mhz_or_hz(sw.get('band_max_hz', 406_000_000)),
        'dwell_s': _seconds(sw.get('dwell_s', 2.5), 2.5),
        'probe_s': _seconds(sw.get('probe_s', 8), 8),
        'hold_s': _seconds(sw.get('hold_s', 60), 60),
        'max_gain': _seconds(sw.get('max_gain', SWEEP_MAX_GAIN_DB), SWEEP_MAX_GAIN_DB),
        'sonde_keep_s': _seconds(sw.get('sonde_keep_s', 300), 300),
    }


SWEEP_MAX_GAIN_DB = 32.8    # R820T notch; noise floor well above the ADC's, no LNA overload


def sweep_gain(device_gain, max_gain, own=None):
    """The RTL-SDR gain for a sweeping dongle (see band_sweep_config)."""
    if own not in (None, ''):
        return 'auto' if own in (0, '0', 'auto', 'AUTO') else own
    try:
        cap = float(max_gain or 0)
    except (TypeError, ValueError):
        cap = 0.0
    if cap <= 0:
        return device_gain
    if device_gain == 'auto':
        return f'{cap:g}'
    try:
        return f'{min(float(device_gain), cap):g}'
    except (TypeError, ValueError):
        return f'{cap:g}'


def airspy_devices(config: dict) -> List[dict]:
    """sdr.airspy as an owxrx device (sdr.type 'airspy', decode_mode 'owxrx').

    gain: one value 0-15 sets LNA (max 14), mixer and VGA like the 1.0.62
    Airspy backend; lna_gain / mixer_gain / vga_gain override it each.
    """
    a = (config.get('sdr', {}) or {}).get('airspy', {}) or {}
    g = int(a.get('gain', 14) or 0)
    lna = int(a.get('lna_gain', g))
    mixer = int(a.get('mixer_gain', g))
    vga = int(a.get('vga_gain', g))
    serial = str(a.get('serial', '') or '').strip()
    return [{
        'kind': 'airspy',
        'serial': serial,
        'index': None,
        'center_freq': _mhz_or_hz(a.get('center_freq', 403_000_000)),
        'sample_rate': int(a.get('sample_rate', 6_000_000)),
        'gain': f'{min(max(lna, 0), 14)},{min(max(mixer, 0), 15)},{min(max(vga, 0), 15)}',
        'ppm': int(a.get('ppm_correction', a.get('ppm_error', 0)) or 0),
        'bias_tee': bool(a.get('bias_tee', False)),
        'gain_check_interval': _seconds(a.get('gain_check_interval', 60), 60),
        'band_sweep': a.get('band_sweep'),
        'snr_offset_db': a.get('snr_offset_db'),
        'snr_segment_offsets': a.get('snr_segment_offsets'),
    }]


def owx_devices(config: dict) -> List[dict]:
    """The SDRs owxrx serves for the configured sdr.type."""
    if str((config.get('sdr', {}) or {}).get('type', 'rtlsdr')).lower() == 'airspy':
        return airspy_devices(config)
    return rtlsdr_devices(config)


def find_owxrx(config: dict) -> Optional[str]:
    """Path of the owxrx binary: decoding.owxrx_path, the in-tree build, PATH."""
    configured = (config.get('decoding', {}) or {}).get('owxrx_path')
    if IS_WINDOWS:
        return find_owxrx_binary(configured)   # bin\owxrx.exe next to the program
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.abspath(os.path.join(here, '..', '..'))
    candidates = [configured] if configured else []
    candidates += [
        os.path.join(root, 'native', 'owxrx', 'build', 'owxrx'),
        os.path.join(root, 'bin', 'owxrx'),
    ]
    for c in candidates:
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    return shutil.which('owxrx')


def rinex3_to_rinex2_gps(src: str, dst: str) -> bool:
    """Write the GPS records of a RINEX 3 navigation file as RINEX 2.

    The RS92 decoder in owxrx (rs92_nav, from rs1729) reads RINEX 2 GPS
    navigation files only; OpenWXSDR's downloader fetches BKG's RINEX 3
    mixed file. RINEX 2 files are copied as they are.
    """
    opener = gzip.open if src.endswith('.gz') else open
    with opener(src, 'rt', errors='replace') as f:
        lines = f.read().splitlines()
    if not lines:
        return False
    version = lines[0][:9].strip()
    if version.startswith('2'):
        with open(dst, 'w') as f:
            f.write('\n'.join(lines) + '\n')
        return True

    out = ['     2.11           N: GPS NAV DATA                         RINEX VERSION / TYPE',
           'OpenWXSDR           converted from RINEX 3                  PGM / RUN BY / DATE',
           '                                                            END OF HEADER']
    i = 0
    while i < len(lines) and 'END OF HEADER' not in lines[i]:
        i += 1
    i += 1
    records = 0
    while i < len(lines):
        line = lines[i]
        if line[:1] == 'G' and len(line) >= 23:
            try:
                prn = int(line[1:3])
                yyyy, mm, dd, hh, mi, ss = (int(line[4:8]), int(line[9:11]), int(line[12:14]),
                                            int(line[15:17]), int(line[18:20]), int(line[21:23]))
            except ValueError:
                i += 1
                continue
            body = [f"{prn:2d} {yyyy % 100:02d} {mm:2d} {dd:2d} {hh:2d} {mi:2d}{float(ss):5.1f}" + line[23:]]
            for k in range(1, 8):
                if i + k < len(lines):
                    body.append(lines[i + k][1:])   # RINEX 3 indents by 4, RINEX 2 by 3
            out.extend(b.replace('e', 'D').replace('E', 'D') for b in body)
            records += 1
            i += 8
        else:
            i += 1
    if records == 0:
        return False
    with open(dst, 'w') as f:
        f.write('\n'.join(out) + '\n')
    return True


# Equivalent noise bandwidth of owxrx's Hann window, in FFT bins.
HANN_ENBW_BINS = 1.5


@dataclass
class _Pin:
    frequency: int                 # Hz
    sonde_type: str
    source: str                    # 'fixed_channel', 'priority', 'manual', 'import_api', 'landing'
    expires: Optional[float]       # time.time(), None = until removed
    serial: str = ''               # import_api: the sonde we were told about
    created: float = field(default_factory=time.time)


class OwxDongle:
    """One SDR (RTL-SDR or Airspy) and the owxrx process that serves it."""

    STATE_IDLE = 'idle'
    STATE_SCANNING = 'scanning'
    STATE_DECODING = 'decoding'

    # A channel counts as decoding while its last good frame is this recent.
    DECODING_WINDOW_S = 30.0

    def __init__(self, manager: 'OwxEngineManager', device: dict):
        self.manager = manager
        self.device_config = device
        self.kind = device.get('kind', 'rtlsdr')
        if self.kind == 'airspy':
            self.device_serial = device['serial'] or 'airspy0'
        else:
            self.device_serial = device['serial'] or f"rtl{device.get('index') or 0}"
        self.logger = logging.getLogger(f'OwxRx[{self.device_serial}]')

        self.process: Optional[subprocess.Popen] = None
        self._threads: List[threading.Thread] = []
        self._lock = threading.Lock()
        self._stdin_lock = threading.Lock()
        self._restart = threading.Event()
        self.running = False

        self.channels: List[dict] = []         # last status line
        self.noise_db: Optional[float] = None
        self.dropped = 0
        self._dropped_reported = 0                  # dropped value of the last warning
        self._dropped_warned_at = 0.0
        self._backlog_warned_at = 0.0
        self.last_status = 0.0
        self.last_frame = 0.0
        self._spectrum: dict = {}
        self._known_channels: set = set()
        self._channel_info: Dict[int, dict] = {}  # freq -> type/serial seen in frames
        self.pins: Dict[int, _Pin] = {}
        self.decode_source: Optional[str] = None
        self.error: Optional[str] = None
        self.live_center: Optional[int] = None     # where owxrx is tuned now (band sweep)
        self._last_pin_log = time.time()           # pinned-channel diagnostics, every 30 s
        self.sweep_state: Optional[dict] = None    # {'segment', 'segments', 'low', 'high'}
        self._yield_sent: Optional[List[int]] = None   # sondes another SDR has, as sent to owxrx
        self._dropped_logged: set = set()           # (serial) dropped here as another SDR's sonde

        self.sweep: Optional[dict] = None
        self._update_sweep()
        # 2.0.17.001 landing pin: sondes coming down near the station keep a
        # sweeping SDR on their segment ('lock') until landed or lost.
        self.landing = LandingPins(manager.landing_pin, station_position(manager.config))
        self._lock_sent: Optional[List[int]] = None
        # 2.0.18.005 sweep focus as last given to owxrx: (centres, focus_s, sweep_s)
        self._focus_sent: Optional[tuple] = None
        self._ai_planned_at = 0.0
        self._mode_warned = False

    @property
    def sweep_mode(self) -> Optional[str]:
        """'fixed' / 'dynamic' / 'ai' while this SDR sweeps, else None."""
        return self.sweep.get('mode', 'fixed') if self.sweep else None

    def focus_plan(self) -> Optional[tuple]:
        """2.0.18.005 the owxrx focus schedule for this SDR's sweep mode:
        (centres Hz, focus s, sweep s, learned channels Hz); empty centres =
        fixed sweep. Mode ai: the learned channels open 3 dB below
        scan_threshold_db and are retried every minute (weak sondes)."""
        mode = self.sweep_mode
        if mode in (None, 'fixed'):
            return None
        if not self.manager.owxrx_has_focus:
            if not self._mode_warned:
                self._mode_warned = True
                self.logger.warning(f"band_sweep mode '{mode}' needs owxrx 2.0.18.005+: rebuild owxrx "
                                    f"(install.sh / owxrx.exe); sweeping as mode 'fixed'")
            return None
        s = self.sweep
        if mode == 'dynamic':
            center = int(self.device_config['center_freq'])
            half = self.sample_rate * USABLE_HALF_SPAN
            if not (s['low'] - half < center < s['high'] + half):
                center = int((s['low'] + s['high']) // 2 // 10000 * 10000 + 5000)
                if not self._mode_warned:
                    self._mode_warned = True
                    self.logger.warning(f'band_sweep mode dynamic: center_freq outside the band, '
                                        f'focus on {center/1e6:.3f} MHz')
            return ([center], s['dynamic_focus_s'], s['dynamic_sweep_s'], [])
        # ai
        ai = s['ai']
        learner = self.manager.sweep_learner
        learner.start(self.device_serial)
        plan = learner.plan(self.device_serial, self.sample_rate, s['low'], s['high'])
        self._ai_planned_at = time.time()
        channels = sorted(f for p in (plan or []) for f in p['channels'])[:32]
        return ([p['center'] for p in plan] if plan else [], ai['focus_s'], ai['sweep_s'], channels)

    def update_focus(self, now: Optional[float] = None):
        """Housekeeping, mode 'ai': recompute the plan every ai_replan_s and
        send it to owxrx when it changed (taken at its next phase change)."""
        if self.sweep_mode != 'ai' or not self.manager.owxrx_has_focus:
            return
        now = time.time() if now is None else now
        if now - self._ai_planned_at < self.sweep['ai']['replan_s']:
            return
        plan = self.focus_plan()
        if plan is None or plan == self._focus_sent:
            return
        p = self.process
        if not p or p.poll() is not None:
            return
        old = self._focus_sent
        self._focus_sent = plan
        self.send(f'focus {plan[1]:g} {plan[2]:g} ' + ' '.join(str(c) for c in plan[0]))
        self.send('channels ' + ' '.join(str(c) for c in plan[3]))
        if plan[0]:
            snap = self.manager.sweep_learner.plan(self.device_serial, self.sample_rate,
                                                   self.sweep['low'], self.sweep['high']) or []
            self.logger.info('AI band sweep: focus ' + ', '.join(
                f"{q['center']/1e6:.3f} MHz ({q['share']*100:.0f}% of the learned sondes)" for q in snap)
                + f", {plan[1]:g} s focus / {plan[2]:g} s sweep"
                + (' (new plan)' if old and old[0] else ''))
        else:
            self.logger.info('AI band sweep: no focus (still learning or too few sondes), sweeping all segments')

    def learn_frame(self, msg: dict):
        """Mode 'ai': every decoded sonde frame teaches the channel table."""
        if self.sweep_mode != 'ai':
            return
        serial = str(msg.get('serial') or '')
        freq = msg.get('sonde_freq') or msg.get('freq') or 0
        if serial and freq and self.in_band(float(freq)):
            self.manager.sweep_learner.observe(self.device_serial, serial, float(freq))

    def _update_sweep(self):
        """detection.band_sweep for this SDR (re-read at every owxrx start)."""
        sw = self.manager.band_sweep
        own = self.device_config.get('band_sweep')
        # 2.0.18.005: a device's band_sweep may be a mode ('dynamic', 'ai',
        # 'fixed'), which also enables the sweep for it.
        own_mode = sweep_mode(own)
        enabled = sw['enabled'] if own is None else (True if own_mode else bool(own))
        # Only worth it when the band is wider than the window.
        wide = (sw['high'] - sw['low']) > self.sample_rate * 2 * USABLE_HALF_SPAN
        self.sweep = dict(sw) if enabled and wide else None
        if self.sweep:
            self.sweep['mode'] = own_mode or sw.get('mode', 'fixed')
        # 2.0.16.016: with band_sweep enabled its band_min_hz/band_max_hz
        # also limit what the scan opens on an SDR that covers the band
        # without sweeping (owxrx --band); while sweeping --sweep does it.
        self.band = (sw['low'], sw['high']) if enabled and sw['high'] > sw['low'] else None

    def in_band(self, frequency_hz: float, slack_hz: float = 5000) -> bool:
        """Inside the configured band (always True without band limits)."""
        if not getattr(self, 'band', None):
            return True
        return self.band[0] - slack_hz <= frequency_hz <= self.band[1] + slack_hz

    def tuner_gain(self):
        """The RTL-SDR gain owxrx runs with: the device gain, or while
        sweeping band_sweep.max_gain / sweep_gain (see sweep_gain())."""
        d = self.device_config
        if self.kind == 'airspy' or not self.sweep:
            return d['gain']
        return sweep_gain(d['gain'], self.sweep.get('max_gain'), d.get('sweep_gain'))

    # --- window -----------------------------------------------------------

    @property
    def center_freq(self) -> int:
        return self.live_center or self.device_config['center_freq']

    @property
    def sample_rate(self) -> int:
        return self.device_config['sample_rate']

    @property
    def label(self) -> str:
        return 'Airspy' if self.kind == 'airspy' else 'RTL-SDR'

    def covers(self, frequency_hz: float) -> bool:
        if self.sweep:
            return self.sweep['low'] <= frequency_hz <= self.sweep['high']
        return abs(frequency_hz - self.device_config['center_freq']) <= self.sample_rate * USABLE_HALF_SPAN

    def distance(self, frequency_hz: float) -> float:
        """How well this SDR suits a frequency: a fixed window beats a sweep."""
        if self.sweep:
            return 1e9 + abs(frequency_hz - (self.sweep['low'] + self.sweep['high']) / 2)
        return abs(frequency_hz - self.device_config['center_freq'])

    def window_label(self) -> str:
        if self.sweep:
            seg = self.sweep_state or {}
            where = f" {seg['segment'] + 1}/{seg['segments']}" if seg.get('segments') else ''
            mode = self.sweep_mode
            if mode != 'fixed' and self.manager.owxrx_has_focus:
                if seg.get('phase') == 'focus' and seg.get('focus_high'):
                    c = (seg['focus_low'] + seg['focus_high']) / 2
                    return (f"{self.sweep['low']/1e6:.1f}-{self.sweep['high']/1e6:.1f} MHz sweep {mode}, "
                            f"focus {c/1e6:.3f}")
                return f"{self.sweep['low']/1e6:.1f}-{self.sweep['high']/1e6:.1f} MHz sweep {mode}{where}"
            return f"{self.sweep['low']/1e6:.1f}-{self.sweep['high']/1e6:.1f} MHz sweep{where}"
        lo = (self.center_freq - self.sample_rate / 2) / 1e6
        hi = (self.center_freq + self.sample_rate / 2) / 1e6
        return f'{lo:.1f}-{hi:.1f} MHz'

    # --- process ------------------------------------------------------------

    def _args(self) -> List[str]:
        cfg = self.manager.decoding
        d = self.device_config
        self._update_sweep()
        args = [self.manager.binary, '--freq', str(d['center_freq']), '--rate', str(d['sample_rate']),
                '--name', self.device_serial]
        if self.kind == 'airspy':
            args += ['--airspy', '--airspy-gains', str(d['gain'])]
            fd = usb_fd(d['serial'], 'airspy') if self.manager.mode == 'library' else None
            if fd is not None:
                args += ['--fd', str(fd)]          # Android: opened by the app
            elif d['serial']:
                args += ['--serial', d['serial']]
        else:
            args += ['--gain', str(self.tuner_gain())]
            fd = usb_fd(d['serial'], 'rtlsdr') if self.manager.mode == 'library' else None
            if fd is not None:
                args += ['--fd', str(fd)]          # Android: opened by the app
            elif d['serial']:
                args += ['--serial', d['serial']]
            elif d.get('index') is not None:
                args += ['--index', str(d['index'])]
        if self.sweep:
            s = self.sweep
            args += ['--sweep', f"{s['low']}-{s['high']}", '--sweep-dwell', f"{s['dwell_s']:g}",
                     '--sweep-probe', f"{s['probe_s']:g}", '--sweep-hold', f"{s['hold_s']:g}"]
            focus = self.focus_plan()
            self._focus_sent = focus
            if focus and focus[0]:
                args += ['--focus', ','.join(str(c) for c in focus[0]),
                         '--focus-time', f'{focus[1]:g}', '--focus-sweep', f'{focus[2]:g}']
            if focus and len(focus) > 3 and focus[3]:
                args += ['--focus-channels', ','.join(str(c) for c in focus[3])]
            if self.manager.owxrx_has_keep:
                # 2.0.18.006: decoded sondes kept for the sweep's return
                args += ['--sonde-keep', f"{s['sonde_keep_s']:g}"]
        elif self.band and self.manager.owxrx_has_band:
            args += ['--band', f"{self.band[0]}-{self.band[1]}"]
        if d['ppm']:
            args += ['--ppm', str(d['ppm'])]
        if d['bias_tee']:
            args.append('--bias-tee')
        args += ['--gain-check', f"{d.get('gain_check_interval', 60):g}"]
        types = self.manager.sonde_types
        if types:
            args += ['--types', ','.join(types)]
        args += ['--max-channels', str(cfg['max_sondes']),
                 '--threshold', str(cfg['scan_threshold_db']),
                 '--hold', str(cfg['idle_timeout_s']),
                 '--threads', str(self.manager.threads_per_dongle)]
        blocked = [f for f in self.manager.blacklist_hz if self.covers(f)]
        if blocked:
            args += ['--block', ','.join(str(f) for f in blocked)]
        pins = self._pin_list()
        if pins:
            args += ['--pin', ','.join(str(f) for f in pins)]
        eph = self.manager.rs92_ephemeris_file()
        if eph:
            args += ['--ephemeris', eph]
        # Unidentified sonde detection: IQ ring per channel + triggers
        # (only an owxrx built with it, 2.0.16.014+, knows the options).
        # SNR calibration (owxrx 2.0.16.026+): offsets + learned noise floors.
        if self.manager.owxrx_has_snr:
            args += self.manager.snr_calibration.owxrx_args(self.device_serial, d)
        if self.manager.owxrx_has_iq:
            args += get_analysis(self.manager.config).iq.owxrx_args(len(self.manager._workers),
                                                                    int(cfg['max_sondes']) + len(pins))
        return args

    def start(self):
        self.running = True
        t = threading.Thread(target=self._supervise, name=f'owxrx-{self.device_serial}', daemon=True)
        t.start()
        self._threads.append(t)

    def stop(self):
        self.running = False
        self._restart.set()
        self._kill()

    def restart(self):
        """Restart owxrx (new config, or the web UI's 'Start Scan')."""
        self._restart.set()
        self._kill()

    def _kill(self):
        p = self.process
        if p and p.poll() is None:
            try:
                with self._stdin_lock:
                    p.stdin.write('quit\n')
                    p.stdin.flush()
            except Exception:
                pass
            try:
                p.wait(timeout=3)
            except Exception:
                p.kill()

    def _supervise(self):
        backoff = 2.0
        while self.running:
            self._restart.clear()
            args = self._args()
            self.logger.info('Starting: ' + ' '.join(args))
            started = time.time()
            self._yield_sent = None     # a new owxrx gets the yield list again
            self._lock_sent = None      # ... and the landing lock
            try:
                self.process = self.manager.spawn(args)
            except Exception as e:
                self.error = f'cannot start owxrx: {e}'
                self.logger.error(self.error)
                self._restart.wait(10)
                continue
            if not self.running:
                # stop() came while owxrx was starting: it did not see this process.
                self._kill()
                break
            err = threading.Thread(target=self._read_stderr, args=(self.process,), daemon=True)
            err.start()
            self._read_stdout(self.process)
            code = self.process.wait()
            with self._lock:
                self.channels = []
                self._known_channels.clear()
            if not self.running:
                break
            if self._restart.is_set():
                backoff = 2.0
                continue
            # Ended by itself: dongle unplugged or busy. Retry, slower each time.
            if time.time() - started > 60:
                backoff = 2.0
            self.logger.warning(f'owxrx exited ({code}); restarting in {backoff:.0f} s')
            self._restart.wait(backoff)
            backoff = min(backoff * 2, 60.0)

    def _read_stderr(self, proc):
        for line in proc.stderr:
            line = line.rstrip()
            if line:
                self.logger.debug(line)

    DROPPED_LOG_INTERVAL_S = 60.0
    BACKLOG_WARN_LINES = 500

    def _log_dropped(self, now: Optional[float] = None):
        """WARNING when owxrx dropped sample buffers since the last warning
        (its DSP thread fell behind, e.g. blocked writing stdout), at most
        once per DROPPED_LOG_INTERVAL_S."""
        now = time.time() if now is None else now
        delta = self.dropped - self._dropped_reported
        if delta <= 0 or now - self._dropped_warned_at < self.DROPPED_LOG_INTERVAL_S:
            return
        self._dropped_reported = self.dropped
        self._dropped_warned_at = now
        self.logger.warning(f'owxrx dropped {delta} sample buffer(s) (total {self.dropped} since start)')

    def _read_stdout(self, proc):
        """Reader: only reads owxrx's stdout into a queue, so a slow frame or
        status handler never blocks owxrx's writes (and through them its DSP
        thread, which then drops samples). A worker thread handles the lines
        in order; returns when owxrx closed stdout and all lines are handled."""
        lines: 'queue.Queue[Optional[str]]' = queue.Queue()
        worker = threading.Thread(target=self._handle_lines, args=(lines,), daemon=True,
                                  name=f'owxrx-{self.device_serial}-lines')
        worker.start()
        try:
            for line in proc.stdout:
                lines.put(line)
                backlog = lines.qsize()
                if backlog > self.BACKLOG_WARN_LINES and time.time() - self._backlog_warned_at > 60:
                    self._backlog_warned_at = time.time()
                    self.logger.warning(f'owxrx output: {backlog} lines waiting to be handled')
        finally:
            lines.put(None)
            worker.join(timeout=30)

    def _handle_lines(self, lines: 'queue.Queue[Optional[str]]'):
        while True:
            line = lines.get()
            if line is None:
                return
            try:
                self._handle_line(line)
            except Exception as e:
                self.logger.error(f'owxrx output handling failed: {e}', exc_info=True)

    def _handle_line(self, line: str):
        try:
            msg = json.loads(line)
        except ValueError:
            return
        kind = msg.get('type')
        if kind == 'frame':
            self._on_frame(msg)
        elif kind == 'status':
            self._on_status(msg)
        elif kind == 'error':
            self.error = msg.get('msg')
            self.logger.error(self.error)
        elif kind == 'info':
            self.error = None
            self.logger.info(msg.get('msg', ''))
        elif kind == 'warning':
            self.logger.warning(msg.get('msg', ''))
        elif kind in ('iq', 'raw'):
            try:
                iq = get_analysis(self.manager.config).iq
                (iq.on_event if kind == 'iq' else iq.on_raw)(self, msg)
            except Exception as e:
                self.logger.warning(f'IQ: {e}')

    def send(self, command: str):
        p = self.process
        if not p or p.poll() is not None:
            return
        try:
            with self._stdin_lock:
                p.stdin.write(command + '\n')
                p.stdin.flush()
        except Exception as e:
            self.logger.debug(f'command {command!r} not sent: {e}')

    def set_yielded(self, frequencies: List[int]):
        """Sondes another SDR decodes: owxrx opens no scan channel there."""
        if frequencies == self._yield_sent:
            return
        p = self.process
        if not p or p.poll() is not None:
            return
        self._yield_sent = list(frequencies)
        self.send('yield ' + ' '.join(str(f) for f in frequencies))
        if frequencies:
            self.logger.info('Left to other SDRs: ' + ', '.join(f'{f/1e6:.3f}' for f in frequencies) + ' MHz')

    # --- landing pin (band sweep) -------------------------------------------

    def set_locked(self, frequencies: List[int]):
        """Band sweep stays on the segment of these frequencies (owxrx 'lock')."""
        if frequencies == self._lock_sent:
            return
        p = self.process
        if not p or p.poll() is not None:
            return
        self._lock_sent = list(frequencies)
        self.send('lock ' + ' '.join(str(f) for f in frequencies))

    def _landing_frame(self, telemetry: SondeTelemetry, msg: dict):
        if not self.sweep or not self.manager.owxrx_has_lock:
            return
        pos, vel = telemetry.position, telemetry.velocity
        freq = int(msg.get('sonde_freq') or msg.get('freq') or 0)
        started = self.landing.on_frame(
            telemetry.serial, telemetry.sonde_type, freq,
            pos.latitude if pos else None, pos.longitude if pos else None, pos.altitude if pos else None,
            vel.vertical_speed if vel else None)
        if started != 'pinned':
            return
        pin = self.landing.active[telemetry.serial]
        key = int(round(pin['freq'] / 1000.0) * 1000)
        pin['pin'] = key
        with self._lock:
            pin['own_pin'] = key not in self.pins     # a manual/fixed pin there stays as it is
            if pin['own_pin']:
                self.pins[key] = _Pin(key, telemetry.sonde_type, 'landing', None, telemetry.serial)
        if pin['own_pin']:
            self.send('pin ' + ' '.join(str(x) for x in self._pin_list()))
        self.set_locked(self.landing.frequencies())
        cfg = self.landing.cfg
        text = (f"{telemetry.sonde_type} {telemetry.serial} at {pos.altitude:.0f} m, "
                f"below {cfg['max_altitude_m']:.0f} m within {cfg['max_range_km']:g} km: "
                f"{key/1e6:.3f} MHz pinned, band sweep held until it has landed")
        self.logger.info('Landing pin: ' + text)
        try:
            get_event_log(self.manager.config).add('landing_pin', f'Landing pin {telemetry.serial}', text,
                                                   serial=telemetry.serial, freq_mhz=round(key / 1e6, 3))
        except Exception:
            pass

    def update_landing(self):
        """Housekeeping: release landed/lost sondes, keep owxrx's lock list current."""
        if not self.sweep or not self.landing.usable:
            released = self.landing.clear()
        else:
            released = self.landing.tick()
        for serial, pin, why in released:
            key = pin.get('pin')
            if key and pin.get('own_pin'):
                with self._lock:
                    if key in self.pins and self.pins[key].source == 'landing':
                        self.pins.pop(key)
                self.send('pin ' + ' '.join(str(x) for x in self._pin_list()))
            self.logger.info(f'Landing pin {serial} on {(key or 0)/1e6:.3f} MHz released ({why}); '
                             f'band sweep resumes')
        if self.sweep and self.manager.owxrx_has_lock:
            self.set_locked(self.landing.frequencies())

    # --- pins ---------------------------------------------------------------

    def _pin_list(self) -> List[int]:
        now = time.time()
        with self._lock:
            return sorted(p.frequency for p in self.pins.values() if p.expires is None or p.expires > now)

    def add_pin(self, frequency_hz: float, sonde_type: str, source: str,
                duration_s: Optional[float] = None, serial: str = '') -> bool:
        f = int(round(frequency_hz / 1000.0) * 1000)
        with self._lock:
            # Always pinned: owxrx turns a scan channel already on this
            # carrier into the pin, and moves a pin onto the carrier when the
            # sonde sits off the typed frequency (2.0.10). Before, a manual
            # decode next to a scan channel was not pinned at all and was
            # lost when that channel went idle.
            self.pins[f] = _Pin(f, sonde_type, source, time.time() + duration_s if duration_s else None, serial)
            self.decode_source = source
        self.send('pin ' + ' '.join(str(x) for x in self._pin_list()))
        return True

    def remove_pin(self, frequency_hz: int):
        with self._lock:
            self.pins.pop(frequency_hz, None)
        self.send('pin ' + ' '.join(str(x) for x in self._pin_list()))

    def expire_pins(self):
        now = time.time()
        with self._lock:
            gone = [f for f, p in self.pins.items() if p.expires is not None and p.expires <= now]
            for f in gone:
                self.pins.pop(f)
        if gone:
            self.logger.info('Pinned channel(s) expired: ' + ', '.join(f'{f/1e6:.3f}' for f in gone))
            self.send('pin ' + ' '.join(str(x) for x in self._pin_list()))

    # --- messages from owxrx ------------------------------------------------

    def _pin_diagnostics(self, channels: List[dict]):
        """Every 30 s, what a pinned channel that decodes nothing hears."""
        now = time.time()
        if now - self._last_pin_log < 30.0:
            return
        self._last_pin_log = now
        for c in channels:
            pin = c.get('pin')
            since = c.get('since', -1)
            if not pin or c.get('parked') or (since is not None and 0 <= since < 30):
                continue
            where = '' if c['freq'] == pin else f", moved to {c['freq']/1e6:.3f} MHz"
            self.logger.info(
                f"Pinned {pin/1e6:.3f} MHz{where}: no frame decoded - carrier offset "
                f"{(c.get('offset') or 0)/1e3:+.1f} kHz, SNR {c.get('snr', 0) or 0:.1f} dB, "
                f"power {c.get('power', 0) or 0:.1f} dBFS, sync words {c.get('frames', 0)}, "
                f"decoded {c.get('decoded', 0)}")

    def _on_status(self, msg: dict):
        channels = msg.get('channels', [])
        cal = self.manager.snr_calibration
        cal.on_status(self.device_serial, msg)
        auto = cal.auto_offset(self.device_serial)
        if auto:
            # Several SDRs: this one's SNR on the reference SDR's scale.
            for c in channels:
                if c.get('snr') is not None:
                    c['snr'] = round(float(c['snr']) + auto, 1)
        self._pin_diagnostics(channels)
        with self._lock:
            self.channels = channels
            self.live_center = msg.get('center') or self.live_center
            self.sweep_state = msg.get('sweep')
            self.noise_db = msg.get('noise_db')
            dropped = int(msg.get('dropped', 0) or 0)
            if dropped < self.dropped:          # a new owxrx counts from 0
                self._dropped_reported = 0
            self.dropped = dropped
            self.last_status = time.time()
            if 'spectrum' in msg:
                self._spectrum = msg['spectrum']
            new = [c for c in channels if c['freq'] not in self._known_channels]
            self._known_channels = {c['freq'] for c in channels}
        self._log_dropped()
        if 'spectrum' in msg:
            self.manager.record_spectrum(self, msg['spectrum'], msg.get('center'), msg.get('sweep'))
        try:
            # Unidentified mode: channels that never decode are kept as evidence.
            get_analysis(self.manager.config).on_status(self.device_serial, channels,
                                                       self.manager.blacklist_hz)
        except Exception as e:
            self.logger.debug(f'Analysis: {e}')
        for c in new:
            self.manager.on_channel_opened(self, c)

    def _on_frame(self, msg: dict):
        self.last_frame = time.time()
        try:
            get_analysis(self.manager.config).iq.on_frame(self, msg)
        except Exception as e:
            self.logger.debug(f'IQ: {e}')
        if msg.get('power_on'):
            imet_fix_serial(msg)
        cal = self.manager.snr_calibration
        cal.observe_frame(self.device_serial, msg)   # before ownership drops a duplicate
        auto = cal.auto_offset(self.device_serial)
        if auto and msg.get('snr') is not None:
            msg['snr'] = round(float(msg['snr']) + auto, 1)
        with self._lock:
            info = {
                'sonde_type': self.manager.sonde_type_of(msg), 'sonde_serial': msg.get('serial'),
                'time': self.last_frame, 'alt': msg.get('alt'), 'vel_v': msg.get('vel_v'),
            }
            freq = msg.get('freq', 0)
            self._channel_info[freq] = info
            pinned = False
            # A pinned channel that moved onto the carrier: also under the pin.
            for ch in self.channels:
                if ch.get('freq') == freq and ch.get('pinned'):
                    pinned = True
                if ch.get('freq') == freq and ch.get('pin'):
                    self._channel_info[ch['pin']] = info
        if not self.manager.claim(self, msg, pinned):
            # Another SDR decodes this sonde: not delivered twice.
            serial = str(msg.get('serial') or '')
            if serial not in self._dropped_logged:
                self._dropped_logged.add(serial)
                self.logger.info(f'{serial} on {freq/1e6:.3f} MHz is decoded by another SDR; '
                                 f'closing it here')
            return
        self._dropped_logged.discard(str(msg.get('serial') or ''))
        self.manager.record_sonde(msg)
        try:
            self.learn_frame(msg)
        except Exception as e:
            self.logger.debug(f'Sweep learning: {e}')
        telemetry = self.manager.to_telemetry(msg, self.device_serial)
        if telemetry is not None:
            self.manager.deliver(telemetry)
            try:
                self._landing_frame(telemetry, msg)
            except Exception as e:
                self.logger.debug(f'Landing pin: {e}')

    # --- views for the web UI -------------------------------------------------

    def decoding_channels(self) -> List[dict]:
        out = []
        with self._lock:
            for c in self.channels:
                since = c.get('since', -1)
                if since is None or since < 0 or since > self.DECODING_WINDOW_S:
                    continue
                info = self._channel_info.get(c['freq'], {})
                out.append({
                    'frequency': c['freq'],
                    'pin': c.get('pin'),
                    'sonde_type': info.get('sonde_type') or c.get('family'),
                    # iMet: owxrx's channel serial is provisional (IM...), the
                    # frame carries the SondeHub id.
                    'sonde_serial': (info.get('sonde_serial') if str(c.get('serial') or '').startswith('IM')
                                     and info.get('sonde_serial') else c.get('serial')
                                     ) or info.get('sonde_serial') or 'N/A',
                    'snr': c.get('snr', 0.0),
                    'pinned': c.get('pinned', False),
                    'age': since,
                })
        return out

    @property
    def state(self) -> str:
        p = self.process
        if not self.running or p is None or p.poll() is not None or time.time() - self.last_status > 10:
            return self.STATE_IDLE
        return self.STATE_DECODING if self.decoding_channels() else self.STATE_SCANNING

    def get_spectrum(self) -> dict:
        with self._lock:
            spec = dict(self._spectrum)
            channels = list(self.channels)
            noise = self.noise_db
            sweep = dict(self.sweep_state) if self.sweep_state else None
        if not spec:
            return {}
        db = spec.get('db', [])
        start, step = float(spec.get('start', 0)), float(spec.get('step', 1))
        # owxrx sends dBFS per Hann FFT bin; shown as dBFS/Hz (power density,
        # as V1.0.62's Welch scan): minus 10*log10(bin width * Hann ENBW 1.5),
        # 35.5 dB at 2.4 Msps / 1024 bins. Relative values (SNR, threshold)
        # are unchanged; spectrum_history keeps storing dBFS/bin.
        per_hz = 10.0 * math.log10(max(step, 1.0) * HANN_ENBW_BINS)
        out = {
            'freqs_mhz': [round((start + (i + 0.5) * step) / 1e6, 5) for i in range(len(db))],
            'power_db': [round(float(v) - per_hz, 1) for v in db],
            'power_unit': 'dBFS/Hz',
            'noise_floor': round(float(noise) - per_hz, 1) if noise is not None else None,
            'threshold_db': float(self.manager.decoding['scan_threshold_db']),
            'signals': [{'freq_mhz': c['freq'] / 1e6, 'snr_db': float(c.get('snr', 0.0) or 0.0)}
                        for c in channels if not c.get('parked')],
            'timestamp': datetime.utcnow().isoformat() + 'Z',
            'receiver_id': self.receiver_id,
            'receiver_name': f'{self.label} {self.device_serial}',
            'window_mhz': [round(start / 1e6, 5), round((start + len(db) * step) / 1e6, 5)],
        }
        if sweep:
            # Band sweep: the web UI keeps its axis on the whole band and
            # marks each step to the next segment in the waterfall.
            out['sweep'] = {
                'segment': int(sweep.get('segment', 0)),
                'segments': int(sweep.get('segments', 0)),
                'low_mhz': float(sweep.get('low', 0)) / 1e6,
                'high_mhz': float(sweep.get('high', 0)) / 1e6,
                'mode': self.sweep_mode or 'fixed',
            }
            if sweep.get('phase'):
                out['sweep']['phase'] = sweep['phase']
            if sweep.get('focus_high'):
                out['sweep']['focus_mhz'] = [float(sweep['focus_low']) / 1e6, float(sweep['focus_high']) / 1e6]
        return out

    @property
    def receiver_id(self) -> str:
        return f"{'airspy' if self.kind == 'airspy' else 'rtlsdr'}:{self.device_serial}"

    def force_clean_scan_restart(self):
        """web_server.py 'Start Scan': drop manual and imported pins, restart."""
        with self._lock:
            for f in [f for f, p in self.pins.items() if p.source in ('manual', 'import_api')]:
                self.pins.pop(f)
            self.decode_source = None
        self.restart()


class OwxEngineManager:
    """All owxrx SDRs, presented to the web UI like the old RTLSDRDeviceManager."""

    def __init__(self, config: dict, telemetry_callback: Callable[[SondeTelemetry], None],
                 status_output=None, frequency_repository=None):
        self.config = config
        self.telemetry_callback = telemetry_callback
        self.status_output = status_output   # UDP 'active slots' (output.channel_status)
        self.frequency_repository = frequency_repository
        self.logger = logging.getLogger('OwxEngine')
        self.lock = threading.Lock()          # web_server.py compatibility
        self.running = False
        self.binary: Optional[str] = None
        self.mode = 'process'                      # 'library': libowxcore in-process (Android)
        self.library: Optional[str] = None
        self._workers: List[OwxDongle] = []
        self._housekeeping: Optional[threading.Thread] = None
        self._api_client = None
        self._import_block: Dict[str, float] = {}   # serial -> blocked until
        self._owners: Dict[str, dict] = {}          # serial -> {'worker', 'freq', 'last'} (several SDRs)
        self._owner_lock = threading.Lock()
        self._ephemeris_src: Optional[str] = None
        self._ephemeris_rnx2: Optional[str] = None
        self.owxrx_has_iq = False
        self.owxrx_has_band = False
        self.owxrx_has_snr = False
        self.owxrx_has_lock = False
        self.owxrx_has_focus = False
        self.owxrx_has_keep = False
        self.snr_calibration = SnrCalibration(self.config, logging.getLogger('SnrCalibration'))
        self.reload_detection_config(from_disk=False)
        # 2.0.18.005 band_sweep mode 'ai': learned channel table per SDR.
        self.sweep_learner = SweepLearner(self.band_sweep['ai'], logging.getLogger('SweepLearner'))
        self.spectrum_history = SpectrumHistory(self.config, logging.getLogger('SpectrumHistory'))
        self.spectrum_history.on_png_saved = lambda name, auto: get_event_log(self.config).waterfall_saved(name, auto)
        self.spectrum_history.catch_up_autosave()

    # --- configuration --------------------------------------------------------

    def reload_detection_config(self, from_disk: bool = True) -> bool:
        """Read decoding/detection settings; with from_disk, config.yaml first
        (the web UI's 'Start Scan' doubles as apply-without-restart)."""
        if from_disk:
            try:
                import yaml
                with open('config.yaml', 'r', encoding='utf-8') as f:
                    fresh = yaml.safe_load(f) or {}
                for key in ('detection', 'decoding'):
                    if key in fresh:
                        self.config.setdefault(key, {}).update(fresh[key] or {})
            except Exception as e:
                self.logger.warning(f'Could not reload config.yaml: {e}')
                return False

        dec = self.config.get('decoding', {}) or {}
        det = self.config.get('detection', {}) or {}
        self.band_sweep = band_sweep_config(self.config)
        if getattr(self, 'sweep_learner', None) is not None:
            self.sweep_learner.settings.update({k: v for k, v in self.band_sweep['ai'].items() if k != 'file'})
        self.landing_pin = landing_pin_config(self.config)
        for w in getattr(self, '_workers', []):
            w.landing.cfg = self.landing_pin
        self.decoding = {
            'max_sondes': int(dec.get('max_sondes', 6)),
            'scan_threshold_db': float(dec.get('scan_threshold_db', 10.0)),
            'idle_timeout_s': float(dec.get('idle_timeout_s', 120)),
            'threads': int(dec.get('threads', 0) or 0),
        }
        types = dec.get('sonde_types') or det.get('sonde_types') or list(SUPPORTED_TYPES)
        # 'iMet', 'iMet-4', 'IMET4' all mean the owxrx iMet decoder (2.0.16.012).
        names = [str(x).upper().replace('-', '') for x in types]
        names = ['IMET' if n in ('IMET4', 'IMET1') else n for n in names]
        self.sonde_types = [t for t in dict.fromkeys(names)
                            if t in SUPPORTED_TYPES or t.startswith('DFM')]
        black = dec.get('frequency_blacklist', det.get('frequency_blacklist', [])) or []
        self.blacklist_hz = [_mhz_or_hz(f) for f in black]
        return True

    @property
    def threads_per_dongle(self) -> int:
        if self.decoding['threads'] > 0:
            return self.decoding['threads']
        cores = os.cpu_count() or 1
        return max(1, cores // max(1, len(self._workers)))

    # --- lifecycle --------------------------------------------------------------

    def spawn(self, args: List[str]):
        """The receiver for one SDR: an owxrx process, or (mode 'library',
        always on Android) a libowxcore session in this process with the same
        Popen interface (owx_inprocess.OwxInProcess)."""
        if self.mode == 'library':
            from .owx_inprocess import OwxInProcess
            return OwxInProcess(args, self.library)
        proc = subprocess.Popen(
            args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            # 64 KB buffer: status lines carry a ~6 KB spectrum each;
            # stdin writes are flushed explicitly (send(), _kill())
            text=True, bufsize=1 << 16, encoding='utf-8', errors='replace', **popen_kwargs())
        kill_with_parent(proc)
        return proc

    def _owxrx_usage(self) -> str:
        if self.mode == 'library':
            from .owx_inprocess import library_usage
            return library_usage(self.library)
        usage = subprocess.run([self.binary, '--help'], capture_output=True, text=True, timeout=10,
                               **popen_kwargs())
        return usage.stderr + usage.stdout

    def initialize(self) -> bool:
        self.mode = owxrx_mode((self.config.get('decoding', {}) or {}).get('owxrx_mode'))
        if self.mode == 'library':
            self.library = find_owxcore_library((self.config.get('decoding', {}) or {}).get('owxcore_path'))
            if not self.library:
                self.logger.error('libowxcore not found. Build it with: cmake -S native/owxrx -B native/owxrx/build '
                                  '&& cmake --build native/owxrx/build -j4 (or set decoding.owxcore_path)')
                return False
            try:
                from .owx_inprocess import library_version
                self.logger.info(f'owxrx in-process: {self.library} {library_version(self.library)}')
            except Exception as e:
                self.logger.error(f'libowxcore cannot be loaded ({self.library}): {e}')
                return False
            self.binary = 'owxrx'      # args[0] of a session, ignored by the library
        else:
            self.binary = find_owxrx(self.config)
            if not self.binary:
                self.logger.error('owxrx not found. Build it with: cmake -S native/owxrx -B native/owxrx/build '
                                  '&& cmake --build native/owxrx/build -j4 (or set decoding.owxrx_path)')
                return False
        try:
            usage = self._owxrx_usage()
            self.owxrx_has_iq = '--iq-dir' in usage
            self.owxrx_has_band = '--band' in usage
            self.owxrx_has_snr = '--snr-floors' in usage
            self.owxrx_has_lock = 'sweep-lock' in usage
            self.owxrx_has_focus = 'sweep-focus' in usage
            self.owxrx_has_keep = '--sonde-keep' in usage
        except Exception:
            self.owxrx_has_iq = False
            self.owxrx_has_band = False
        try:
            a = get_analysis(self.config)
            a.iq.engine = self
            if a.iq.enabled and not self.owxrx_has_iq:
                self.logger.warning('IQ preservation needs owxrx 2.0.16.014+: rebuild owxrx (install.sh)')
        except Exception as e:
            self.logger.warning(f'IQ: {e}')
        devices = owx_devices(self.config)
        if not devices:
            self.logger.error('No RTL-SDR configured (sdr.rtlsdr.devices)')
            return False
        self._workers = [OwxDongle(self, d) for d in devices]
        if len(self._workers) > 1:
            self.snr_calibration.set_reference_default(self._workers[0].device_serial)
        if self.snr_calibration.settings['enabled'] and not self.owxrx_has_snr:
            self.logger.warning('SNR calibration needs owxrx 2.0.16.026+: rebuild owxrx (install.sh)')
        self.spectrum_history.station = str((self.config.get('station', {}) or {}).get('callsign') or '')
        self.spectrum_history.receivers = self.receiver_names()
        self.spectrum_history.sweeping = any(w.sweep for w in self._workers)
        for w in self._workers:
            self.logger.info(f'{w.label} {w.device_serial}: {w.window_label()}, '
                             f'{w.sample_rate/1e6:g} Msps, gain {w.tuner_gain()}'
                             + (' (band sweep)' if w.sweep and w.tuner_gain() != w.device_config['gain'] else '')
                             + (f', band sweep mode {w.sweep_mode}' if w.sweep else ''))
            if w.sweep_mode == 'ai':
                self.sweep_learner.start(w.device_serial)
                left = self.sweep_learner.learning_left_s(w.device_serial)
                self.logger.info(f'AI band sweep {w.device_serial}: '
                                 + (f'learning, {left/3600:.1f} h left (sweeping all segments meanwhile)'
                                    if left > 0 else 'learned channel table in use'))
        self._initial_pins()
        if any(w.sweep for w in self._workers) and self.landing_pin['enabled']:
            if not self.owxrx_has_lock:
                self.logger.warning('Band sweep landing pin needs owxrx 2.0.17.001+: rebuild owxrx (install.sh)')
            elif station_position(self.config) is None:
                self.logger.warning('Band sweep landing pin needs the station position (station.lat/lon)')
            else:
                lp = self.landing_pin
                self.logger.info(f"Band sweep landing pin: below {lp['max_altitude_m']:.0f} m within "
                                 f"{lp['max_range_km']:g} km{' (descending)' if lp['descending_only'] else ''}")
        return True

    def start(self):
        self.running = True
        for w in self._workers:
            w.start()
        self._housekeeping = threading.Thread(target=self._housekeeping_loop, name='OwxEngine', daemon=True)
        self._housekeeping.start()
        self._start_import_api()

    def stop(self):
        self.running = False
        if self._api_client:
            try:
                self._api_client.stop()
            except Exception:
                pass
        for w in self._workers:
            w.stop()
        self.spectrum_history.flush()
        self.snr_calibration.save(force=True)
        self.sweep_learner.save(force=True)

    def _housekeeping_loop(self):
        loaded = self.rs92_ephemeris_file()
        while self.running:
            # One failing step must not end the loop (pins, yields and the
            # waterfall depend on it).
            try:
                for w in self._workers:
                    w.expire_pins()
                    w.update_landing()
                    w.update_focus()
                self.sweep_learner.save()
                # A new day's RS92 ephemeris is only read when owxrx starts.
                eph = self.rs92_ephemeris_file()
                if eph != loaded:
                    loaded = eph
                    self.logger.info(f'RS92 ephemeris {eph}: restarting owxrx to load it')
                    for w in self._workers:
                        w.restart()
                self._check_imported()
                self.update_yields()
                self.spectrum_history.tick()
                get_analysis(self.config).tick(self.spectrum_history)
                if self.status_output is not None and self.status_output.should_send_update():
                    self.status_output.send_status({w.device_serial: w.decoding_channels()
                                                    for w in self._workers})
            except Exception as e:
                self.logger.error(f'Housekeeping: {e}', exc_info=True)
            time.sleep(2.0)

    # --- pinned channels ----------------------------------------------------------

    def _dongle_for(self, frequency_hz: float, device_serial: Optional[str] = None) -> Optional[OwxDongle]:
        candidates = [w for w in self._workers if w.covers(frequency_hz)
                      and (not device_serial or w.device_serial == device_serial)]
        if not candidates:
            return None
        # The SDR where the frequency sits most central; a sweeping one last.
        return min(candidates, key=lambda w: w.distance(frequency_hz))

    def _initial_pins(self):
        det = self.config.get('detection', {}) or {}
        prio = det.get('priority_frequency')
        if prio:
            f = _mhz_or_hz(prio)
            w = self._dongle_for(f)
            if w:
                w.pins[f] = _Pin(f, str(det.get('priority_sonde_type') or ''), 'priority', None)
                self.logger.info(f'Priority frequency {f/1e6:.3f} MHz pinned on {w.device_serial}')
            else:
                self.logger.warning(f'Priority frequency {f/1e6:.3f} MHz is outside every RTL-SDR window')

        if det.get('fixed_channels_enable', False):
            for ch in det.get('fixed_channels', []) or []:
                if not isinstance(ch, dict) or not ch.get('enabled', True):
                    continue
                f = _mhz_or_hz(ch.get('frequency', 0))
                w = self._dongle_for(f, ch.get('receiver_device') or None) or self._dongle_for(f)
                if w:
                    w.pins[f] = _Pin(f, str(ch.get('type', '')), 'fixed_channel', None)
                    self.logger.info(f'Fixed channel {f/1e6:.3f} MHz pinned on {w.device_serial}')
                else:
                    self.logger.warning(f'Fixed channel {f/1e6:.3f} MHz is outside every RTL-SDR window')

    def start_manual_decoder(self, frequency: float, sonde_type: str,
                             duration_seconds: Optional[float] = None) -> bool:
        return self.start_manual_decoder_on(frequency, sonde_type, None, duration_seconds)

    def start_manual_decoder_on(self, frequency: float, sonde_type: str, device_serial: str = None,
                                duration_seconds: Optional[float] = None) -> bool:
        w = self._dongle_for(frequency, device_serial)
        if w is None:
            self.logger.warning(f'Manual decode {frequency/1e6:.3f} MHz: outside every SDR window '
                                '(an RTL-SDR covers center_freq +-1.08 MHz; detection.band_sweep covers the band)')
            return False
        label = 'until lost' if not duration_seconds else f'{int(duration_seconds)} s'
        self.logger.info(f'Manual {sonde_type} at {frequency/1e6:.3f} MHz ({label}) on {w.device_serial}')
        # Without a duration a manual channel stays until 'Start Scan'.
        return w.add_pin(frequency, sonde_type, 'manual', duration_seconds)

    # --- Import API ---------------------------------------------------------------

    def _start_import_api(self):
        cfg = self.config.get('import_api', {}) or {}
        if not cfg.get('enabled', False):
            return
        try:
            from ..import_api.sonde_api_client import SondeApiClient
            self._api_client = SondeApiClient(cfg)
            self._api_client.start(self._on_imported_sondes)
            self.logger.info('Import API enabled: nearby sondes are pinned on the RTL-SDR that covers them')
        except Exception as e:
            self.logger.error(f'Import API not started: {e}')

    def _on_imported_sondes(self, sondes: List[Dict]):
        cfg = self.config.get('import_api', {}) or {}
        lease = float(cfg.get('check_interval_s', 300)) * 2 + 60
        now = time.time()
        for s in sondes or []:
            serial, freq = str(s.get('serial', '')), float(s.get('frequency', 0))
            if self._import_block.get(serial, 0) > now:
                continue
            w = self._dongle_for(freq)
            if w is None:
                continue
            existing = w.pins.get(int(round(freq / 1000.0) * 1000))
            if existing and existing.source != 'import_api':
                continue
            if w.add_pin(freq, s.get('type', ''), 'import_api', lease, serial):
                self.logger.info(f'Import API: {serial} ({s.get("type")}) {freq/1e6:.3f} MHz, '
                                 f'{s.get("distance_km", 0):.0f} km -> {w.device_serial}')

    def _check_imported(self):
        """Release imported channels that went quiet or whose sonde landed."""
        cfg = self.config.get('import_api', {}) or {}
        landed_alt = float(cfg.get('landed_alt_m', 3000))
        quiet_s = float(cfg.get('reassign_cooldown_s', 600))
        now = time.time()
        for w in self._workers:
            with w._lock:
                pins = list(w.pins.items())
            for f, pin in pins:
                if pin.source != 'import_api':
                    continue
                info = w._channel_info.get(f, {})
                last = info.get('time', pin.created)
                alt, vv = info.get('alt'), info.get('vel_v')
                if alt is not None and vv is not None and alt < landed_alt and vv < -1.0 \
                        and now - last > 120:
                    self._import_block[pin.serial] = now + float(cfg.get('landed_cooldown_s', 21600))
                    self.logger.info(f'Import API: {pin.serial} landed, released {f/1e6:.3f} MHz')
                    w.remove_pin(f)
                elif now - last > quiet_s:
                    self._import_block[pin.serial] = now + quiet_s
                    self.logger.info(f'Import API: no frames from {pin.serial}, released {f/1e6:.3f} MHz')
                    w.remove_pin(f)

    # --- RS92 ephemeris -------------------------------------------------------------

    def rs92_ephemeris_file(self) -> Optional[str]:
        """Today's ephemeris as RINEX 2 for owxrx, converted once per file."""
        if 'RS92' not in self.sonde_types:
            return None
        try:
            from .ephemeris import rs92_today_file
            src = rs92_today_file()
        except Exception:
            src = None
        if not src or not os.path.isfile(src):
            return None
        if src != self._ephemeris_src:
            dst = os.path.splitext(src)[0] + '.owx.nav'
            try:
                if rinex3_to_rinex2_gps(src, dst):
                    self._ephemeris_src, self._ephemeris_rnx2 = src, dst
            except Exception as e:
                self.logger.warning(f'RS92 ephemeris conversion failed: {e}')
        return self._ephemeris_rnx2

    # --- frames -------------------------------------------------------------------------

    @staticmethod
    def sonde_type_of(msg: dict) -> str:
        t = str(msg.get('sonde_type') or msg.get('family') or '').upper()
        return 'M10' if t == 'M10/M20' else t

    def to_telemetry(self, msg: dict, device_serial: str) -> Optional[SondeTelemetry]:
        serial = str(msg.get('serial') or '').strip()
        if not serial:
            return None
        sonde_type = self.sonde_type_of(msg)
        # 2.0.16.016: an RS92 serial is one capital letter and seven digits.
        # owxrx now confirms it (CRC + consecutive frames); this guard keeps a
        # garbled one (K44332q6, 44#3216) from an older build out of the logs.
        if sonde_type == 'RS92' and not RS92_SERIAL.match(serial):
            self.logger.debug(f'{device_serial}: RS92 frame with invalid serial {serial!r} dropped')
            return None
        # 2.0.17.001: owxrx validates and confirms M10/M20 serials; this guard
        # keeps an impossible one (from an older owxrx build) out of uploads.
        if sonde_type in ('M10', 'M20') and not M10_SERIAL.match(serial):
            self.logger.debug(f'{device_serial}: {sonde_type} frame with invalid serial {serial!r} dropped')
            return None

        # Subtype as the rs1729 path reported it: RS41-SGP, DFM17, PS15; none for M10/M20.
        label = str(msg.get('subtype') or '')
        subtype = None
        if sonde_type == 'DFM' and (label.startswith('DFM-') or label == 'PS-15'):
            subtype = label.replace('-', '')   # DFM17, PS15 (Graw dropsonde)
        elif sonde_type in ('RS41', 'RS92') and label and label != sonde_type:
            subtype = label
        if sonde_type == 'RS41' and msg.get('encrypted') and not (subtype or '').startswith('RS41-SGM'):
            subtype = 'RS41-SGM'    # owxrx 2.0.16.013: encrypted block seen
        elif sonde_type == 'IMET':
            subtype = label if label.startswith('iMet') else 'iMet-4'

        # The sonde's own time, as sent (owxrx 2.0.18.007: GPS time is not
        # converted to UTC, milliseconds kept; time_ref GPS/UTC). SondeHub
        # wants exactly that; a frame without it gets the receiver clock here
        # but sonde_time=False, and the SondeHub upload skips it.
        when = datetime.utcnow()
        sonde_time = False
        if msg.get('utc'):
            try:
                when = datetime.fromtimestamp(float(msg['utc']), tz=timezone.utc).replace(tzinfo=None)
                sonde_time = True
            except (ValueError, TypeError, OverflowError, OSError):
                pass
        time_ref = msg.get('time_ref') if sonde_time and msg.get('time_ref') in ('GPS', 'UTC') else None

        position = None
        lat, lon = msg.get('lat'), msg.get('lon')
        if msg.get('position_valid') and lat is not None and lon is not None:
            if -90 <= lat <= 90 and -180 <= lon <= 180 and not (lat == 0.0 and lon == 0.0):
                position = SondePosition(latitude=lat, longitude=lon, altitude=msg.get('alt', 0.0), datetime=when)

        velocity = None
        if position is not None and msg.get('vel_h') is not None:
            velocity = SondeVelocity(horizontal_speed=msg['vel_h'], vertical_speed=msg.get('vel_v', 0.0),
                                     heading=msg.get('heading', 0.0))

        environment = None
        temp, hum, pres = msg.get('temp'), msg.get('humidity'), msg.get('pressure')
        if temp is not None or hum is not None or pres is not None:
            environment = SondeEnvironment(temperature=temp, humidity=hum, pressure=pres)

        batt = msg.get('batt')
        return SondeTelemetry(
            sonde_type=sonde_type,
            serial=serial,
            frame_number=int(msg.get('frame', 0) or 0),
            satellites=msg.get('sats'),
            subtype=subtype,
            position=position,
            velocity=velocity,
            environment=environment,
            # owxrx 2.0.8+: the sonde's own frequency on the 10 kHz raster
            # (band-checked); older owxrx only sends the channel frequency.
            frequency=float(msg.get('sonde_freq') or msg.get('freq', 0)),
            snr=float(msg.get('snr', 0.0) or 0.0),
            rssi=float(msg.get('rssi', 0.0) or 0.0),
            battery=batt if batt else None,
            # owxrx 2.0.16.028: RS41 burst/kill timer countdown (s), when active.
            burst_timer=int(msg['burst_timer']) if msg.get('burst_timer') is not None else None,
            receiver_device=device_serial,
            timestamp=datetime.utcnow(),
            decoder_name='owxrx',
            decoder_version=OWXRX_VERSION,
            ref_datetime=time_ref,
            # Position from the sonde's GPS (WGS84 ellipsoid), as rs1729/auto_rx
            # state it for RS41/RS92/M10/M20; DFM/iMet left unstated.
            ref_position='GPS' if time_ref and sonde_type in ('RS41', 'RS92', 'M10', 'M20') else None,
            sonde_time=sonde_time,
        )

    # --- several SDRs: one sonde, one SDR -------------------------------------

    def claim(self, worker: 'OwxDongle', msg: dict, pinned: bool = False) -> bool:
        """True when this SDR's frame is delivered. A sonde belongs to the SDR
        that decodes it nearest its window centre (a pinned channel wins);
        the others yield it, so it is neither decoded nor uploaded twice."""
        if len(self._workers) < 2:
            return True
        serial = str(msg.get('serial') or '').strip()
        if not serial:
            return True
        f = int(msg.get('sonde_freq') or msg.get('freq') or 0)
        now = time.time()
        changed = False
        with self._owner_lock:
            o = self._owners.get(serial)
            if o is None or now - o['last'] > OWNER_TIMEOUT_S or o['worker'] is worker:
                changed = o is None or o['worker'] is not worker or o['freq'] != f
                mine = True
            elif (pinned and not o['pinned']) or \
                    (pinned == o['pinned'] and worker.distance(f) + OWNER_TAKEOVER_HZ < o['worker'].distance(f)):
                self.logger.info(f'{serial} {f/1e6:.3f} MHz: {worker.device_serial} takes over from '
                                 f'{o["worker"].device_serial} ({"pinned" if pinned else "nearer its centre"})')
                changed = mine = True
            else:
                mine = False
            if mine:
                self._owners[serial] = {'worker': worker, 'freq': f, 'last': now, 'pinned': pinned}
        if changed:
            self.update_yields()
        return mine

    def record_iq(self, freq_hz: float, seconds: float, reason: str, device: Optional[str] = None) -> bool:
        """IQ preservation: the owxrx with a channel on this frequency records it."""
        if not self.owxrx_has_iq:
            return False
        sent = False
        for w in self._workers:
            if device and w.device_serial != device:
                continue
            if not any(abs(int(c.get('freq') or 0) - freq_hz) <= 15000 for c in w.channels):
                continue
            w.send(f'record {int(freq_hz)} {max(0.0, float(seconds)):g} {reason}')
            sent = True
        return sent

    def update_yields(self):
        """Tell each SDR which sondes the others decode."""
        if len(self._workers) < 2:
            return
        now = time.time()
        with self._owner_lock:
            for serial in [s for s, o in self._owners.items() if now - o['last'] > OWNER_TIMEOUT_S]:
                del self._owners[serial]
            live = [(o['worker'], o['freq']) for o in self._owners.values() if o['freq']]
        for w in self._workers:
            w.set_yielded(sorted({f for owner, f in live if owner is not w and w.covers(f)}))

    def deliver(self, telemetry: SondeTelemetry):
        try:
            self.telemetry_callback(telemetry)
        except Exception as e:
            self.logger.error(f'Telemetry callback failed: {e}', exc_info=True)

    # --- 24 h band waterfall ------------------------------------------------------

    def record_spectrum(self, worker: OwxDongle, spectrum: dict, center_hz=None, sweep=None):
        try:
            self.spectrum_history.add_spectrum(worker.receiver_id, spectrum, center_hz, sweep=sweep)
        except Exception as e:
            self.logger.debug(f'Spectrum history: {e}')

    def record_sonde(self, msg: dict):
        try:
            freq = msg.get('sonde_freq') or msg.get('freq') or 0
            self.spectrum_history.add_sonde(freq, self.sonde_type_of(msg), str(msg.get('serial') or ''))
        except Exception as e:
            self.logger.debug(f'Spectrum history: {e}')

    def get_spectrum_history(self, day: Optional[str] = None, since: Optional[int] = None) -> dict:
        out = self.spectrum_history.query(day, since)
        out['station'] = self.spectrum_history.station
        out['receivers'] = self.receiver_names()
        return out

    def get_sweep_learning(self) -> dict:
        """/api/sweep_learning: sweep mode per SDR, the AI table and plan."""
        out = []
        for w in self._workers:
            e = {'serial': w.device_serial, 'sweep': bool(w.sweep), 'mode': w.sweep_mode,
                 'state': dict(w.sweep_state) if w.sweep_state else None,
                 'focus_sent': None}
            if w._focus_sent:
                e['focus_sent'] = {'centers_mhz': [c / 1e6 for c in w._focus_sent[0]],
                                   'focus_s': w._focus_sent[1], 'sweep_s': w._focus_sent[2],
                                   'channels_mhz': [c / 1e6 for c in w._focus_sent[3]]}
            if w.sweep_mode == 'ai':
                e['ai'] = self.sweep_learner.snapshot(w.device_serial, w.sample_rate,
                                                      w.sweep['low'], w.sweep['high'])
            out.append(e)
        return {'sdrs': out, 'owxrx_has_focus': self.owxrx_has_focus}

    def receiver_names(self) -> List[str]:
        # Display names: first letter capital ('airspy0' -> 'Airspy0').
        return [w.device_serial[:1].upper() + w.device_serial[1:] + (' (sweep)' if w.sweep else '')
                for w in self._workers]

    def save_spectrum_png(self, day: Optional[str] = None, range_db=None) -> str:
        return self.spectrum_history.save_png(day, range_db=range_db)

    def set_spectrum_autosave(self, on: bool):
        self.spectrum_history.set_autosave(on)

    def on_channel_opened(self, worker: OwxDongle, channel: dict):
        # Outside band_min_hz/band_max_hz (an owxrx older than 2.0.16.016
        # opens those): not a detection, not logged as one.
        if not channel.get('pinned') and not worker.in_band(channel['freq']):
            self.logger.debug(f'{worker.device_serial}: channel {channel["freq"]/1e6:.3f} MHz '
                              f'outside the configured band, ignored')
            return
        if self.frequency_repository is not None and not channel.get('pinned'):
            self.frequency_repository.record_detected(channel['freq'], snr=channel.get('snr'),
                                                      device=worker.device_serial)
        self.logger.info(f'{worker.device_serial}: channel {channel["freq"]/1e6:.3f} MHz opened'
                         f'{" (pinned)" if channel.get("pinned") else ""}, SNR {channel.get("snr", 0):.1f} dB')

    # --- web_server.py interface --------------------------------------------------------

    @property
    def active_decoders(self) -> Dict[float, object]:
        out = {}
        for w in self._workers:
            for c in w.decoding_channels():
                out[float(c['frequency'])] = SimpleNamespace(
                    decoder=SimpleNamespace(running=True, sonde_type=c['sonde_type'],
                                            sonde_serial=c['sonde_serial']),
                    signal=SimpleNamespace(frequency=float(c['frequency'])),
                    device_serial=w.device_serial)
        return out

    def get_worker_status(self) -> List[dict]:
        """One entry per decoded sonde, or one 'scanning' entry for a dongle
        with nothing decoding, so the existing device list shows every sonde."""
        result = []
        for w in self._workers:
            state = w.state
            decoding = w.decoding_channels() if state != OwxDongle.STATE_IDLE else []
            common = {
                'serial': w.device_serial,
                'gain': 0 if w.tuner_gain() == 'auto' else w.tuner_gain(),   # 0 = auto
                'decoder_mode': 'owxrx',
                'active_channels': decoding,
                'max_channels': self.decoding['max_sondes'],
                'scan_return_eta_s': None,
                'sweep_enabled': bool(w.sweep),
                'sweep_mode': w.sweep_mode,
                'dropped': w.dropped,       # owxrx sample buffers dropped since its start
            }
            if not decoding:
                result.append(dict(common, state=state,
                                   frequency=w.center_freq / 1e6 if state == OwxDongle.STATE_SCANNING else None,
                                   freq_label=w.window_label() if state == OwxDongle.STATE_SCANNING
                                   else (w.error or None),
                                   sonde_type=None, sonde_serial=None, decode_source=None))
                continue
            for c in decoding:
                pin = w.pins.get(c.get('pin') or c['frequency'])
                result.append(dict(common, state=OwxDongle.STATE_DECODING,
                                   frequency=c['frequency'] / 1e6,
                                   freq_label=f"{c['frequency']/1e6:.3f} MHz",
                                   sonde_type=c['sonde_type'], sonde_serial=c['sonde_serial'],
                                   decode_source=pin.source if pin else 'auto'))
        return result

    def get_active_decoders(self) -> List[Dict]:
        return [{'frequency': f, 'device': a.device_serial, 'sonde_type': a.decoder.sonde_type}
                for f, a in self.active_decoders.items()]

    def get_spectrum_receivers(self) -> List[dict]:
        return [{'id': w.receiver_id, 'name': f'{w.label} {w.device_serial}'} for w in self._workers]

    def get_spectrum_for_receiver(self, receiver_id: str) -> dict:
        serial = receiver_id.split(':', 1)[1] if receiver_id and ':' in receiver_id else ''
        for w in self._workers:
            if not serial or w.device_serial == serial:
                return w.get_spectrum() or {
                    'receiver_id': w.receiver_id, 'receiver_name': f'{w.label} {w.device_serial}',
                    'freqs_mhz': [], 'power_db': [], 'signals': [],
                    'timestamp': datetime.utcnow().isoformat() + 'Z'}
        return {}

    def set_debug_mode(self, enabled: bool):
        pass   # owxrx logs to stderr at DEBUG; the logging level is set by web_server.py

    def set_snr_threshold(self, threshold_db: float):
        self.decoding['scan_threshold_db'] = float(threshold_db)
        self.logger.info(f'Scan threshold {threshold_db} dB (applies at the next Start Scan)')

    def set_scan_interval(self, seconds: float):
        self.logger.info('Scan interval is not used: owxrx scans continuously')

    def set_fixed_channel_scantime(self, seconds: int):
        self.logger.info('Fixed channel scan time is not used: fixed channels decode in parallel')

    def get_runtime_config(self) -> dict:
        log_cfg = self.config.get('logging', {}) or {}
        return {
            'debug_mode': bool(log_cfg.get('debug_mode', False)),
            'debug_level': str(log_cfg.get('debug_level', 'basic')),
            'snr_threshold': float(self.decoding['scan_threshold_db']),
            'scan_interval': 0,
            'fixed_channel_scantime': 0,
        }
