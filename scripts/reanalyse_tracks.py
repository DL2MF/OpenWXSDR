#!/usr/bin/env python3
"""
OpenWXSDR2 - re-analyse sonde logs for dropsonde / unidentified candidates
(unidentified sonde detection mode, work package A).

Reads data/logs/<serial>-*.log and prints one line per flight, flagged ones
first. Does not touch the running service (read-only) unless --store is
given, which writes data/analysis/tracks.json like the dashboard's
"Re-analyse logs" button.

    python3 scripts/reanalyse_tracks.py [--days 30] [--all] [--csv out.csv] [--json out.json]
"""

import argparse
import csv
import glob
import json
import os
import sys
import time
from datetime import datetime, timezone

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

from src.analysis import flight_analysis as fa  # noqa: E402


def load_config():
    try:
        import yaml
        with open(os.path.join(ROOT, 'config.yaml'), 'r', encoding='utf-8') as f:
            return yaml.safe_load(f) or {}
    except Exception:
        return {}


def load_campaigns(path):
    try:
        import yaml
        with open(path, 'r', encoding='utf-8') as f:
            return list((yaml.safe_load(f) or {}).get('campaigns') or [])
    except OSError:
        return []


def utc(t):
    return datetime.fromtimestamp(t, tz=timezone.utc).strftime('%Y-%m-%d %H:%M')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--logs', default=os.path.join(ROOT, 'data', 'logs'))
    ap.add_argument('--days', type=float, default=0, help='only logs changed in the last N days')
    ap.add_argument('--all', action='store_true', help='list every flight, not only flagged ones')
    ap.add_argument('--campaigns', default=os.path.join(ROOT, 'data', 'campaigns.yaml'))
    ap.add_argument('--csv')
    ap.add_argument('--json')
    ap.add_argument('--store', action='store_true', help='write data/analysis/tracks.json')
    a = ap.parse_args()

    config = load_config()
    cfg = fa.config_of(config)
    paths = [p for p in sorted(glob.glob(os.path.join(a.logs, '*.log'))) if os.path.basename(p).count('-') >= 2]
    if a.days:
        cutoff = time.time() - a.days * 86400
        paths = [p for p in paths if os.path.getmtime(p) >= cutoff]
    results = fa.analyse_logs(paths, cfg, config.get('station', {}), load_campaigns(a.campaigns))
    shown = results if a.all else [r for r in results if r['flagged']]
    order = {'possible_dropsonde': 0, 'descent_only': 1, 'unknown': 2, 'balloon': 3}
    shown.sort(key=lambda r: (order.get(r['deployment'], 9), -r['first_t']))
    print(f'{len(paths)} logs, {len(results)} flights, {sum(r["flagged"] for r in results)} flagged')
    for r in shown:
        v = r['variant']
        print(f"{utc(r['first_t'])}  {r['serial']:<12} {(v['subtype'] or v['family'] or '?'):<10} "
              f"first {r['first_alt'] if r['first_alt'] is not None else '-':>7} m  "
              f"max {r['max_alt'] if r['max_alt'] is not None else '-':>7} m  "
              f"{r['deployment']:<18} {r['confidence'] or '':<6} {', '.join(r['indicators'])}")
    if a.csv:
        with open(a.csv, 'w', newline='', encoding='utf-8') as f:
            w = csv.writer(f)
            w.writerow(['first_utc', 'last_utc', 'serial', 'family', 'subtype', 'frames', 'first_alt', 'max_alt',
                        'last_alt', 'ascent_m', 'descent_m', 'descent_rate', 'max_vel_h', 'deployment',
                        'confidence', 'confirmation', 'group', 'campaign', 'indicators', 'notes', 'file'])
            for r in results:
                v = r['variant']
                w.writerow([utc(r['first_t']), utc(r['last_t']), r['serial'], v['family'], v['subtype'],
                            r['frames'], r['first_alt'], r['max_alt'], r['last_alt'], r['ascent_m'],
                            r['descent_m'], r['descent_rate_mps'], r['max_vel_h'], r['deployment'],
                            r['confidence'], r['confirmation'], ' '.join(r['group']), r['campaign'] or '',
                            '; '.join(r['indicators'].values()), '; '.join(v['notes']), r['file']])
        print(f'CSV: {a.csv}')
    if a.json:
        with open(a.json, 'w', encoding='utf-8') as f:
            json.dump(results, f, indent=1)
        print(f'JSON: {a.json}')
    if a.store:
        out = os.path.join(ROOT, 'data', 'analysis')
        os.makedirs(out, exist_ok=True)
        with open(os.path.join(out, 'tracks.json'), 'w', encoding='utf-8') as f:
            json.dump({r['id']: dict(r, analysed=round(time.time())) for r in results}, f, separators=(',', ':'))
        print(f'Stored {len(results)} flights in data/analysis/tracks.json')


if __name__ == '__main__':
    main()
