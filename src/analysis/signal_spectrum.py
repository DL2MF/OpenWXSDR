"""
Spectrum views of one signal (unidentified sonde detection mode, 2.0.16.015).

The dashboard's "Unexplained signals" and "IQ recordings" lists open a popup
with up to three views of a frequency:

  history   the 24 h band waterfall (spectrum_history, one line a minute,
            10 kHz columns) cut to +-span around the frequency and to the
            signal's time (with some minutes before and after), plus the
            mean level per column while the signal was on. Always there
            while the waterfall has the minutes (archive_days).
  live      the newest owxrx spectrum of every SDR whose window covers the
            frequency (~2.3 kHz bins), +-span. Only while the signal is in
            view (band sweep: the segment that holds it).
  iq        an IQ recording of the channel (phase 2): averaged spectrum at
            ~100 Hz resolution, a spectrogram, and the spectrum of the FM
            discriminator output (the modulation: AFSK tones such as
            1200/2200 Hz for iMet, a data spectrum for GFSK sondes). Worked
            out once per recording with numpy and cached next to it
            (<name>.spectrum.json).
"""

import json
import os
import time
from typing import List, Optional

HISTORY_SPAN_HZ = 150000
HISTORY_MARGIN_S = 20 * 60
HISTORY_MAX_ROWS = 360
LIVE_SPAN_HZ = 100000

IQ_NFFT = 1024
IQ_ROWS = 240                 # spectrogram lines
IQ_COLS = 256                 # spectrogram columns (bins merged)
IQ_FRAMES_PER_ROW = 24        # FFTs averaged per spectrogram line (spread over its time)
AUDIO_RATE = 24000.0          # discriminator output brought down to about this
AUDIO_NFFT = 1024             # ~23 Hz bins at 24 kHz
AUDIO_SECONDS = 0.25          # discriminator piece per spectrogram line
AUDIO_MAX_HZ = 12000.0
TONE_SEP_HZ = 300.0
TONE_DB = 10.0
CACHE_VERSION = 2


# --- band history -----------------------------------------------------------------

def history_excerpt(history, freq_hz: float, t0: float, t1: float,
                    span_hz: float = HISTORY_SPAN_HZ, max_rows: int = HISTORY_MAX_ROWS) -> Optional[dict]:
    """The waterfall around freq_hz from t0 - margin to t1 + margin: dB above
    the line's local noise floor per 10 kHz column (None = no data)."""
    if history is None or not getattr(history, 'enabled', False):
        return None
    from ..sdr.spectrum_history import EMPTY, ROLLING_S, flatten_row, _day_of
    a, b = float(t0) - HISTORY_MARGIN_S, float(t1) + HISTORY_MARGIN_S
    c0 = max(0, int((freq_hz - span_hz - history.low) // history.step))
    c1 = min(history.columns, int((freq_hz + span_hz - history.low) // history.step) + 1)
    if c1 <= c0:
        return None
    if a >= time.time() - ROLLING_S + 60:
        with history._lock:
            rows = [r for r in history._rows if a <= r[0] <= b]
    else:
        rows = []
        days = sorted({_day_of(t) for t in range(int(a), int(b) + 1, 3600)} | {_day_of(b)})
        for d in days:
            rows += [r for r in history._read_day(d) if a <= r[0] <= b]
    breaks = list(getattr(history, 'breaks', []) or [])
    lines = []
    for t, row, markers in rows:
        flat = flatten_row(row, breaks)
        vals = [None if flat[c] == EMPTY else round(flat[c] / 10.0, 1) for c in range(c0, c1)]
        ms = [{'freq_hz': f, 'type': typ, 'serial': s} for f, typ, s in markers
              if abs(f - freq_hz) <= span_hz]
        lines.append((t, vals, ms))
    # Long signals: merge neighbouring minutes (strongest value) to max_rows lines.
    group = max(1, -(-len(lines) // max_rows))
    times, cells, markers = [], [], []
    for i in range(0, len(lines), group):
        part = lines[i:i + group]
        times.append(part[0][0])
        merged = []
        for c in range(c1 - c0):
            vs = [p[1][c] for p in part if p[1][c] is not None]
            merged.append(max(vs) if vs else None)
        cells.append(merged)
        for p in part:
            for m in p[2]:
                markers.append(dict(m, t=p[0]))
    # Mean level per column while the signal was on (t0..t1).
    on = [l[1] for l in lines if t0 <= l[0] <= t1] or [l[1] for l in lines]
    profile, peak = [], []
    for c in range(c1 - c0):
        vs = [v[c] for v in on if v[c] is not None]
        profile.append(round(sum(vs) / len(vs), 1) if vs else None)
        peak.append(max(vs) if vs else None)
    return {
        'f0_hz': history.low + c0 * history.step,
        'step_hz': history.step,
        'columns': c1 - c0,
        'times': times,
        'minutes_per_line': group,
        'cells': cells,
        'profile': profile,
        'peak': peak,
        'markers': markers[:200],
        'signal_t0': t0,
        'signal_t1': t1,
    }


# --- live spectrum ------------------------------------------------------------------

def live_zoom(workers, freq_hz: float, span_hz: float = LIVE_SPAN_HZ) -> List[dict]:
    """The newest spectrum of each SDR that sees freq_hz, cut to +-span_hz."""
    out = []
    for w in workers or []:
        try:
            spec = w.get_spectrum() or {}
        except Exception:
            continue
        freqs = spec.get('freqs_mhz') or []
        power = spec.get('power_db') or []
        win = spec.get('window_mhz') or []
        if not freqs or len(win) != 2 or not (win[0] * 1e6 <= freq_hz <= win[1] * 1e6):
            continue
        pts = [(f, p) for f, p in zip(freqs, power) if abs(f * 1e6 - freq_hz) <= span_hz]
        if not pts:
            continue
        out.append({
            'receiver': spec.get('receiver_name') or spec.get('receiver_id'),
            'freqs_mhz': [p[0] for p in pts],
            'power_db': [p[1] for p in pts],
            'noise_floor': spec.get('noise_floor'),
            'threshold_db': spec.get('threshold_db'),
            'channels': [s for s in spec.get('signals') or [] if abs(s['freq_mhz'] * 1e6 - freq_hz) <= span_hz],
            'timestamp': spec.get('timestamp'),
        })
    return out


# --- IQ recording -------------------------------------------------------------------

def recordings_near(recordings: List[dict], freq_hz: float, t0: float, t1: float,
                    tol_hz: float = 15000) -> List[dict]:
    """Finished recordings of the frequency that overlap t0..t1 (+-10 min)."""
    out = []
    for r in recordings or []:
        if r.get('recording') or abs(float(r.get('freq_hz') or 0) - freq_hz) > tol_hz:
            continue
        s = float(r.get('start') or 0)
        e = s + float(r.get('duration_s') or 0)
        if e >= t0 - 600 and s <= t1 + 600:
            out.append({k: r.get(k) for k in ('name', 'freq_hz', 'start', 'duration_s', 'device', 'reason', 'serials')})
    return out


def _read_meta(base: str) -> dict:
    try:
        with open(base + '.sigmf-meta', 'r', encoding='utf-8') as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def iq_spectrum(iq_dir: str, name: str) -> dict:
    """Spectrum, spectrogram and discriminator spectrum of a recording (cached)."""
    base = os.path.join(iq_dir, os.path.basename(name))
    data = base + '.sigmf-data'
    cache = base + '.spectrum.json'
    if not os.path.exists(data):
        return {'error': 'recording not found'}
    try:
        if os.path.getmtime(cache) >= os.path.getmtime(data):
            with open(cache, 'r', encoding='utf-8') as f:
                c = json.load(f)
            if c.get('version') == CACHE_VERSION:
                return c
    except (OSError, ValueError):
        pass
    g = _read_meta(base).get('global', {})
    rate = float(g.get('core:sample_rate') or 0)
    fmt = g.get('core:datatype') or 'ci8'
    scale = float(g.get('openwxsdr:scale') or 1.0) or 1.0
    freq = int(g.get('openwxsdr:channel_hz') or 0)
    if rate <= 0:
        # Preliminary meta (still recording / service stopped): from the index.
        return {'error': 'no sample rate in the meta file (recording not finished?)'}
    res = compute_iq_spectrum(data, fmt, rate, scale)
    res.update({'version': CACHE_VERSION, 'name': os.path.basename(name), 'freq_hz': freq,
                'start': _capture_start(_read_meta(base))})
    try:
        with open(cache, 'w', encoding='utf-8') as f:
            json.dump(res, f, separators=(',', ':'))
    except OSError:
        pass
    return res


def _capture_start(meta: dict) -> Optional[str]:
    caps = meta.get('captures') or []
    return caps[0].get('core:datetime') if caps else None


def compute_iq_spectrum(path: str, fmt: str, rate: float, scale: float = 1.0) -> dict:
    import numpy as np
    dtype = np.int16 if fmt.startswith('ci16') else np.int8
    raw = np.memmap(path, dtype=dtype, mode='r')
    n = len(raw) // 2
    if n < IQ_NFFT * 4:
        return {'error': 'recording too short'}
    full = 32768.0 if dtype == np.int16 else 128.0
    norm = 1.0 / (full * scale)
    win = np.hanning(IQ_NFFT).astype(np.float32)
    wpow = float(np.sum(win ** 2))
    rows = min(IQ_ROWS, n // IQ_NFFT)
    per_row = n // rows
    spec_rows = []
    psd = np.zeros(IQ_NFFT, dtype=np.float64)
    count = 0
    dec = max(1, int(rate // AUDIO_RATE))
    arate = rate / dec
    audio = np.zeros(AUDIO_NFFT // 2 + 1, dtype=np.float64)
    audio_count = 0
    awin = np.hanning(AUDIO_NFFT)
    for r in range(rows):
        start = r * per_row
        frames = max(1, min(IQ_FRAMES_PER_ROW, per_row // IQ_NFFT))
        hop = max(IQ_NFFT, (per_row - IQ_NFFT) // frames)
        acc = np.zeros(IQ_NFFT, dtype=np.float64)
        for k in range(frames):
            a = start + k * hop
            if a + IQ_NFFT > n:
                break
            seg = np.asarray(raw[2 * a:2 * (a + IQ_NFFT)], dtype=np.float32) * norm
            x = (seg[0::2] + 1j * seg[1::2]) * win
            acc += np.abs(np.fft.fft(x)) ** 2
        acc /= frames * wpow
        psd += acc
        count += 1
        spec_rows.append(acc)
        # FM discriminator output of a longer piece of this line, brought
        # down to ~24 kHz and averaged over AUDIO_NFFT windows.
        m = min(per_row, int(rate * AUDIO_SECONDS)) + 1
        if start + m <= n and dec > 0:
            seg = np.asarray(raw[2 * start:2 * (start + m)], dtype=np.float32)
            z = seg[0::2] + 1j * seg[1::2]
            d = np.angle(z[1:] * np.conj(z[:-1])) * rate / (2 * np.pi)   # Hz
            d = d[:len(d) // dec * dec].reshape(-1, dec).mean(axis=1)
            d = d - np.mean(d)
            for k in range(0, len(d) - AUDIO_NFFT + 1, AUDIO_NFFT // 2):
                audio += np.abs(np.fft.rfft(d[k:k + AUDIO_NFFT] * awin)) ** 2
                audio_count += 1
    psd /= max(1, count)
    shift = np.fft.fftshift
    psd_db = 10 * np.log10(shift(psd) + 1e-20)
    floor = float(np.percentile(psd_db, 20))
    # Spectrogram: IQ_COLS columns (strongest of the merged bins), dB.
    merge = max(1, IQ_NFFT // IQ_COLS)
    sg = []
    for row in spec_rows:
        db = 10 * np.log10(shift(row) + 1e-20)
        sg.append([round(float(v), 1) for v in db.reshape(-1, merge).max(axis=1)])
    freqs = (np.arange(IQ_NFFT) - IQ_NFFT // 2) * rate / IQ_NFFT
    # Occupied bandwidth: 99 % of the power above the floor.
    lin = np.maximum(shift(psd) - 10 ** (floor / 10), 0)
    occ = None
    peak_off = float(freqs[int(np.argmax(psd_db))])
    if lin.sum() > 0:
        cum = np.cumsum(lin) / lin.sum()
        lo = freqs[int(np.searchsorted(cum, 0.005))]
        hi = freqs[min(len(freqs) - 1, int(np.searchsorted(cum, 0.995)))]
        occ = round(float(hi - lo))
    audio_db = None
    afreq = None
    tones = []
    if audio_count:
        audio /= audio_count
        af = np.fft.rfftfreq(AUDIO_NFFT, 1.0 / arate)
        keep = af <= min(AUDIO_MAX_HZ, arate / 2)
        adb = 10 * np.log10(audio[keep] + 1e-12)
        afreq = [round(float(f), 1) for f in af[keep]]
        audio_db = [round(float(v), 1) for v in adb]
        # Tones: maxima of the smoothed spectrum well above its median,
        # at least TONE_SEP_HZ apart, strongest first (AFSK, pilot tones).
        sm = np.convolve(adb, np.ones(5) / 5, mode='same')
        med = float(np.median(sm))
        sep = max(1, int(TONE_SEP_HZ / (arate / AUDIO_NFFT)))
        idx = [i for i in range(sep, len(sm) - sep)
               if sm[i] >= sm[i - sep:i + sep + 1].max() and sm[i] > med + TONE_DB and af[i] >= 300]
        idx.sort(key=lambda i: -sm[i])
        tones = [round(float(af[i])) for i in idx[:6]]
    return {
        'rate': rate,
        'duration_s': round(n / rate, 1),
        'nfft': IQ_NFFT,
        'bin_hz': rate / IQ_NFFT,
        'freqs_hz': [round(float(f)) for f in freqs],
        'psd_db': [round(float(v), 1) for v in psd_db],
        'floor_db': round(floor, 1),
        'peak_offset_hz': round(peak_off),
        'occupied_hz': occ,
        'spectrogram': sg,
        'spectrogram_bin_hz': rate / IQ_NFFT * merge,
        'seconds_per_line': round(per_row / rate, 2),
        'audio_freqs_hz': afreq,
        'audio_db': audio_db,
        'audio_tones_hz': tones,
    }
