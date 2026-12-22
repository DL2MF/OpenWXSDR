#!/usr/bin/env python3
"""
OpenWXSDR2 - 24 h band waterfall as PNG (no Pillow needed)
==========================================================

Renders SpectrumHistory lines (newest on top) with the dashboard's palette,
sonde marker lines at the left edge of each signal, a UTC time axis and a MHz axis.
Pure Python (zlib + struct) with a small built-in 5x7 font, so it runs on
a headless Pi without extra packages. One pixel per minute, two per 10 kHz.
"""

from __future__ import annotations

import struct
import zlib
from datetime import datetime, timezone
from typing import Dict, List, Sequence, Tuple

EMPTY = -32768
X_SCALE = 2
LEFT, RIGHT, TOP, BOTTOM = 56, 16, 34, 30
BG = (11, 16, 32)
GRID = (60, 70, 95)
TEXT = (203, 213, 225)
MARKER = (255, 43, 214)
LABEL = (255, 214, 246)

_STOPS = [(0, 0, 0, 0), (0.25, 0, 0, 160), (0.5, 0, 200, 220), (0.72, 255, 230, 0),
          (0.9, 255, 40, 0), (1, 255, 255, 255)]


def _palette() -> List[bytes]:
    out = []
    for i in range(256):
        x = i / 255
        k = 0
        while k < len(_STOPS) - 2 and x > _STOPS[k + 1][0]:
            k += 1
        a, b = _STOPS[k], _STOPS[k + 1]
        f = (x - a[0]) / (b[0] - a[0])
        out.append(bytes(int(round(a[c] + f * (b[c] - a[c]))) for c in (1, 2, 3)))
    return out


PALETTE = _palette()

# 5x7 font, each glyph 7 rows of 5 bits (MSB = left).
_FONT_ROWS = {
    '0': '01110 10001 10011 10101 11001 10001 01110', '1': '00100 01100 00100 00100 00100 00100 01110',
    '2': '01110 10001 00001 00010 00100 01000 11111', '3': '11110 00001 00001 01110 00001 00001 11110',
    '4': '00010 00110 01010 10010 11111 00010 00010', '5': '11111 10000 11110 00001 00001 10001 01110',
    '6': '00110 01000 10000 11110 10001 10001 01110', '7': '11111 00001 00010 00100 01000 01000 01000',
    '8': '01110 10001 10001 01110 10001 10001 01110', '9': '01110 10001 10001 01111 00001 00010 01100',
    'A': '01110 10001 10001 11111 10001 10001 10001', 'B': '11110 10001 10001 11110 10001 10001 11110',
    'C': '01110 10001 10000 10000 10000 10001 01110', 'D': '11100 10010 10001 10001 10001 10010 11100',
    'E': '11111 10000 10000 11110 10000 10000 11111', 'F': '11111 10000 10000 11110 10000 10000 10000',
    'G': '01110 10001 10000 10111 10001 10001 01111', 'H': '10001 10001 10001 11111 10001 10001 10001',
    'I': '01110 00100 00100 00100 00100 00100 01110', 'J': '00111 00010 00010 00010 00010 10010 01100',
    'K': '10001 10010 10100 11000 10100 10010 10001', 'L': '10000 10000 10000 10000 10000 10000 11111',
    'M': '10001 11011 10101 10101 10001 10001 10001', 'N': '10001 10001 11001 10101 10011 10001 10001',
    'O': '01110 10001 10001 10001 10001 10001 01110', 'P': '11110 10001 10001 11110 10000 10000 10000',
    'Q': '01110 10001 10001 10001 10101 10010 01101', 'R': '11110 10001 10001 11110 10100 10010 10001',
    'S': '01111 10000 10000 01110 00001 00001 11110', 'T': '11111 00100 00100 00100 00100 00100 00100',
    'U': '10001 10001 10001 10001 10001 10001 01110', 'V': '10001 10001 10001 10001 10001 01010 00100',
    'W': '10001 10001 10001 10101 10101 10101 01010', 'X': '10001 10001 01010 00100 01010 10001 10001',
    'Y': '10001 10001 10001 01010 00100 00100 00100', 'Z': '11111 00001 00010 00100 01000 10000 11111',
    '-': '00000 00000 00000 11111 00000 00000 00000', '.': '00000 00000 00000 00000 00000 01100 01100',
    ':': '00000 01100 01100 00000 01100 01100 00000', '/': '00001 00010 00010 00100 01000 01000 10000',
    '(': '00010 00100 01000 01000 01000 00100 00010', ')': '01000 00100 00010 00010 00010 00100 01000',
    ',': '00000 00000 00000 00000 01100 00100 01000', ' ': '00000 00000 00000 00000 00000 00000 00000',
}
FONT = {k: [int(r, 2) for r in v.split()] for k, v in _FONT_ROWS.items()}


class _Canvas:
    def __init__(self, w: int, h: int, bg: Tuple[int, int, int]):
        self.w, self.h = w, h
        self.px = bytearray(bytes(bg) * (w * h))

    def set(self, x: int, y: int, c, alpha: float = 1.0):
        if 0 <= x < self.w and 0 <= y < self.h:
            o = (y * self.w + x) * 3
            if alpha >= 1.0:
                self.px[o:o + 3] = bytes(c)
            else:
                for k in range(3):
                    self.px[o + k] = int(self.px[o + k] * (1 - alpha) + c[k] * alpha)

    def rect(self, x0: int, y0: int, x1: int, y1: int, c, alpha: float = 1.0):
        for y in range(max(0, y0), min(self.h, y1)):
            for x in range(max(0, x0), min(self.w, x1)):
                self.set(x, y, c, alpha)

    def text(self, x: int, y: int, s: str, c, bg=None):
        s = s.upper()
        if bg is not None:
            self.rect(x - 2, y - 2, x + 6 * len(s) + 1, y + 9, bg, 0.75)
        for ch in s:
            g = FONT.get(ch, FONT[' '])
            for r, bits in enumerate(g):
                for b in range(5):
                    if bits & (0x10 >> b):
                        self.set(x + b, y + r, c)
            x += 6

    def png(self) -> bytes:
        raw = bytearray()
        stride = self.w * 3
        for y in range(self.h):
            raw.append(0)
            raw += self.px[y * stride:(y + 1) * stride]

        def chunk(tag: bytes, data: bytes) -> bytes:
            return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xffffffff)

        return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', self.w, self.h, 8, 2, 0, 0, 0))
                + chunk(b'IDAT', zlib.compress(bytes(raw), 6)) + chunk(b'IEND', b''))


REL_LO_DB = -7.0      # dB above noise shown black (as the dashboard and the network waterfall)


def levels(vals: Sequence[float], relative: bool = False, range_db: float = 25.0) -> Tuple[float, float]:
    """Colour range (dB). Relative (dB above noise, 2.0.16.037): fixed
    -7 dB .. range_db, the same for every SDR and gain. Absolute: from a few
    dB under the median (noise floor) up by range_db + 7 dB."""
    if relative:
        return REL_LO_DB, float(range_db)
    vals = sorted(vals)
    if not vals:
        return 0.0, 1.0
    p5 = vals[int(len(vals) * 0.05)]
    p50 = vals[len(vals) // 2]
    lo = max(p5, p50 - 6.0)
    return lo, lo + float(range_db) - REL_LO_DB


def _levels(rows: Sequence[tuple], relative: bool = False, range_db: float = 25.0) -> Tuple[float, float]:
    if relative:
        return levels((), True, range_db)
    return levels([v / 10.0 for _, row, _ in rows for v in row[::3] if v != EMPTY], relative, range_db)


def render(rows: Sequence[tuple], low_hz: int, high_hz: int, step_hz: int, top_t: int,
           title: str, bandwidth_of, markers: bool = True, gap_hold_min: int = 10,
           relative: bool = False, range_db: float = 25.0) -> bytes:
    """rows: (t, array('h') tenth-dB, [[freq, type, serial], ...]) oldest first;
    top_t: unix time of the top edge (newest end), 24 h downwards;
    relative: values are dB above the noise floor (flattened sweep lines)."""
    cols = len(rows[0][1]) if rows else max(1, (high_hz - low_hz) // step_hz)
    minutes = 1440
    pw, ph = cols * X_SCALE, minutes
    cv = _Canvas(LEFT + pw + RIGHT, TOP + ph + BOTTOM, BG)
    lo, hi = _levels(rows, relative, range_db)
    scale = 255.0 / (hi - lo)
    by_t: Dict[int, tuple] = {r[0]: r for r in rows}

    held = [EMPTY] * cols
    age = [10 ** 6] * cols
    for r in range(minutes - 1, -1, -1):             # oldest (bottom) first, for the gap hold
        t = top_t - 60 * (r + 1)
        row = by_t.get(t)
        line = bytearray()
        for c in range(cols):
            v = row[1][c] if row else EMPTY
            if v != EMPTY:
                held[c], age[c] = v, 0
            elif age[c] < gap_hold_min:
                v = held[c]
            age[c] += 1
            if v == EMPTY:
                px = bytes(BG)
            else:
                i = int((v / 10.0 - lo) * scale)
                px = PALETTE[0 if i < 0 else 255 if i > 255 else i]
            line += px * X_SCALE
        o = ((TOP + r) * cv.w + LEFT) * 3
        cv.px[o:o + len(line)] = line

    def x_of(hz: float) -> int:
        return LEFT + int(round((hz - low_hz) / step_hz * X_SCALE))

    if markers:
        newest: Dict[str, tuple] = {}
        for t, _, ms in rows:
            y = TOP + (top_t - t) // 60 - 1
            if not TOP <= y < TOP + ph:
                continue
            for f, typ, serial in ms:
                x = x_of(f - bandwidth_of(typ) / 2) - 3
                cv.rect(x, y, x + 2, y + 1, MARKER)
                key = serial or str(f)
                if key not in newest or newest[key][0] < t:
                    newest[key] = (t, f, typ, serial)
        placed: List[Tuple[int, int, int, int]] = []
        for t, f, typ, serial in sorted(newest.values(), key=lambda m: -m[0]):
            label = f'{typ} {serial} {f / 1e6:.3f}'.strip()
            w = 6 * len(label)
            x = x_of(f + bandwidth_of(typ)) + 4
            if x + w > LEFT + pw:
                x = x_of(f - bandwidth_of(typ) / 2) - 7 - w
            y = max(TOP + 2, TOP + (top_t - t) // 60 - 4)
            for _ in range(20):
                if not any(x < a + c and a < x + w and y < b + d and b < y + 11 for a, b, c, d in placed):
                    break
                y += 11
            placed.append((x, y, w, 11))
            cv.text(x, y, label, LABEL, BG)

    # Axes: MHz every 0.5 (labels every 1 MHz when narrow), UTC every 2 h.
    f = ((low_hz + 499_999) // 500_000) * 500_000
    while f <= high_hz:
        x = x_of(f)
        cv.rect(x, TOP + ph, x + 1, TOP + ph + 5, TEXT)
        s = f'{f / 1e6:.1f}'
        if pw >= 700 or f % 1_000_000 == 0:
            cv.text(x - 3 * len(s), TOP + ph + 9, s, TEXT)
        f += 500_000
    first = ((top_t - 86400 + 7199) // 7200) * 7200
    for t in range(first, top_t + 1, 7200):
        y = TOP + (top_t - t) // 60
        if TOP <= y < TOP + ph:
            for x in range(LEFT, LEFT + pw, 4):
                cv.set(x, y, GRID, 0.6)
            cv.rect(LEFT - 5, y, LEFT, y + 1, TEXT)
            hh = datetime.fromtimestamp(t, tz=timezone.utc).strftime('%H:%M')
            cv.text(LEFT - 8 - 30, y - 3, hh, TEXT)
    unit = 'DB ABOVE NOISE' if relative else 'DB'
    cv.text(LEFT, 10, f'{title}   {lo:.0f}..{hi:.0f} {unit}   TIMES UTC', TEXT)
    cv.text(LEFT + pw - 18, TOP + ph + 20, 'MHZ', TEXT)
    return cv.png()
