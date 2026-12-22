#!/usr/bin/env python3
"""
OpenWXSDR2 - IQ recording tools (2.0.16.024)
============================================

- classify_modulation: is the recorded channel an unmodulated (plain) FM
  carrier? Short FFTs (~12 Hz bins) spread over the whole recording; in every
  piece with a clear carrier the share of the signal power within +-400 Hz of
  the strongest bin is measured. A CW carrier keeps nearly all its power
  there (drift does not matter, each piece is only ~85 ms long); a sonde
  (GFSK/FSK 2.4-4.8 kHz deviation, AFSK) spreads it over several kHz. Used to
  discard automatic 'undecoded' recordings of plain carriers after the fact.
- fm_audio_wav: FM-demodulated audio of a recording as 16 bit WAV (listen in
  the browser: AFSK tones, data bursts, a silent carrier).
- replay: decode a recording again with owxrx (--stdin), as fast as the CPU
  allows, and summarise the frames.
"""

from __future__ import annotations

import json
import os
import subprocess
import time
import wave
from typing import Optional

SEG_NFFT = 8192
SEGMENTS = 40
CONC_HZ = 400.0
SIGNAL_SPAN_HZ = 12000.0
MIN_SNR_DB = 15.0
PLAIN_RATIO = 0.7
PLAIN_SHARE = 0.9
MIN_USABLE = 5


def _open(path: str, fmt: str):
    import numpy as np
    dtype = np.int16 if str(fmt).startswith('ci16') else np.int8
    raw = np.memmap(path, dtype=dtype, mode='r')
    full = 32768.0 if dtype == np.int16 else 128.0
    return raw, full


def classify_modulation(path: str, fmt: str, rate: float, scale: float = 1.0) -> dict:
    """{'class': 'unmodulated' | 'modulated' | 'no_signal', 'usable', 'segments',
    'median_ratio', 'snr_db'}"""
    import numpy as np
    raw, full = _open(path, fmt)
    n = len(raw) // 2
    if n < SEG_NFFT * 2 or rate <= 0:
        return {'class': 'no_signal', 'usable': 0, 'segments': 0, 'note': 'too short'}
    norm = 1.0 / (full * (scale or 1.0))
    win = np.hanning(SEG_NFFT).astype(np.float32)
    bin_hz = rate / SEG_NFFT
    conc = max(1, int(CONC_HZ / bin_hz))
    span = max(conc + 1, int(SIGNAL_SPAN_HZ / bin_hz))
    starts = np.linspace(0, n - SEG_NFFT, num=min(SEGMENTS, max(1, n // SEG_NFFT))).astype(int)
    ratios, snrs = [], []
    for a in starts:
        seg = np.asarray(raw[2 * a:2 * (a + SEG_NFFT)], dtype=np.float32) * norm
        x = (seg[0::2] + 1j * seg[1::2]) * win
        p = np.fft.fftshift(np.abs(np.fft.fft(x)) ** 2)
        floor = float(np.median(p)) + 1e-20
        mean_noise = floor / 0.693          # noise bins are exponential: mean = median / ln 2
        k = int(np.argmax(p))
        snr = 10 * np.log10(p[k] / floor)
        if snr < MIN_SNR_DB:
            continue
        lo, hi = max(0, k - span), min(len(p), k + span + 1)
        total = float(p[lo:hi].sum()) - mean_noise * (hi - lo)
        clo, chi = max(0, k - conc), min(len(p), k + conc + 1)
        c = float(p[clo:chi].sum()) - mean_noise * (chi - clo)
        if total <= 0 or c <= 0:
            continue
        ratios.append(min(1.0, c / total))
        snrs.append(snr)
    res = {'segments': int(len(starts)), 'usable': len(ratios)}
    if len(ratios) < min(MIN_USABLE, len(starts)):
        res['class'] = 'no_signal'
        return res
    r = np.array(ratios)
    res['median_ratio'] = round(float(np.median(r)), 3)
    res['snr_db'] = round(float(np.median(snrs)), 1)
    res['plain_share'] = round(float(np.mean(r >= PLAIN_RATIO)), 3)
    res['class'] = 'unmodulated' if res['plain_share'] >= PLAIN_SHARE else 'modulated'
    return res


def fm_audio_wav(path: str, fmt: str, rate: float, scale: float, out_path: str,
                 max_s: float = 600.0, audio_rate: float = 16000.0) -> dict:
    """FM discriminator output, low-passed and decimated, as mono 16 bit WAV.
    Processed in blocks (a Pi Zero has little RAM)."""
    import numpy as np
    raw, full = _open(path, fmt)
    n = min(len(raw) // 2, int(max_s * rate))
    dec = max(1, int(round(rate / audio_rate)))
    arate = int(round(rate / dec))
    block = dec * 16384
    prev = None
    tmp = out_path + '.tmp'
    peak_dev = 0.0
    # Scale: +-6 kHz deviation = full scale (sondes use 2.4-4.8 kHz).
    k = 32767.0 / 6000.0
    with wave.open(tmp, 'wb') as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(arate)
        a = 0
        while a < n:
            b = min(n, a + block)
            seg = np.asarray(raw[2 * a:2 * b], dtype=np.float32)
            z = seg[0::2] + 1j * seg[1::2]
            if prev is not None:
                z = np.concatenate(([prev], z))
            prev = z[-1]
            d = np.angle(z[1:] * np.conj(z[:-1])) * rate / (2 * np.pi)
            m = len(d) // dec * dec
            if m == 0:
                break
            d = d[:m].reshape(-1, dec).mean(axis=1)
            d -= np.median(d)
            peak_dev = max(peak_dev, float(np.percentile(np.abs(d), 99)) if len(d) else 0.0)
            w.writeframes(np.clip(d * k, -32767, 32767).astype('<i2').tobytes())
            a = b
    os.replace(tmp, out_path)
    return {'audio_rate': arate, 'seconds': round(n / rate, 1), 'deviation_hz_p99': round(peak_dev)}


def replay(owxrx: str, path: str, fmt: str, rate: float, scale: float, freq: int,
           timeout_s: float = 300.0) -> dict:
    """owxrx --stdin over the recording (no IQ dir, nothing is written)."""
    args = [owxrx, '--stdin', '--format', 'ci16' if str(fmt).startswith('ci16') else 'ci8',
            '--rate', f'{rate:g}', '--iq-scale', f'{scale:g}', '--freq', str(int(freq)),
            '--pin', str(int(freq)), '--no-scan', '--name', 'replay']
    t0 = time.time()
    frames, raw, msgs = [], 0, []
    status = None
    with open(path, 'rb') as fin:
        from ..host_os import popen_kwargs
        proc = subprocess.Popen(['nice', '-n', '10'] + args if _has_nice() else args, stdin=fin,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
                                encoding='utf-8', errors='replace', **popen_kwargs(low_priority=True))
        try:
            for line in proc.stdout:
                if time.time() - t0 > timeout_s:
                    proc.kill()
                    msgs.append('timeout')
                    break
                try:
                    m = json.loads(line)
                except ValueError:
                    continue
                t = m.get('type')
                if t == 'frame':
                    frames.append(m)
                elif t == 'raw':
                    raw += 1
                elif t == 'status':
                    status = m
                elif t in ('info', 'warning', 'error') and m.get('msg'):
                    msgs.append(f"{t}: {m['msg']}")
            proc.wait(timeout=10)
        except Exception as e:
            proc.kill()
            msgs.append(f'error: {e}')
    sondes = {}
    for f in frames:
        s = sondes.setdefault(f.get('serial') or '?', {'serial': f.get('serial'), 'type': f.get('subtype') or f.get('sonde_type'),
                                                    'frames': 0, 'valid': 0, 'first_frame': f.get('frame'),
                                                    'encrypted': bool(f.get('encrypted'))})
        s['frames'] += 1
        s['last_frame'] = f.get('frame')
        if f.get('position_valid'):
            s['valid'] += 1
            for k in ('lat', 'lon', 'alt', 'vel_v', 'vel_h'):
                if f.get(k) is not None:
                    s[k] = f[k]
        for k in ('temp', 'humidity', 'pressure', 'snr', 'freq', 'sonde_freq'):
            if f.get(k) is not None:
                s[k] = f[k]
    channels = []
    for c in (status or {}).get('channels') or []:
        channels.append({k: c.get(k) for k in ('freq', 'family', 'frames', 'decoded', 'serial', 'snr') if k in c})
    return {'finished': round(time.time()), 'seconds': round(time.time() - t0, 1), 'frames': len(frames),
            'raw_frames': raw, 'sondes': list(sondes.values()), 'channels': channels,
            'messages': msgs[-10:], 'command': ' '.join(args[1:]) + ' < ' + os.path.basename(path)}


def _has_nice() -> bool:
    return os.name == 'posix' and (os.path.exists('/usr/bin/nice') or os.path.exists('/bin/nice'))
