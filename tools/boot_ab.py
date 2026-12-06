#!/usr/bin/env python3
"""Boot A/B (log141, LSWTCS_BOOTAB=1): one row per launch, then the two ways of reading the saved programs compared.

  python tools/boot_ab.py <launch folder or folder of launch folders> ... [--seconds 25]

Each launch folder holds the stdout.log and frames.log of one launch. Per launch:
  - how the saved programs were read ([BOOTAB], [GLPROG] "read from the pack" / "read from N files") and the reader's time;
  - the title menu's hitches, from frames.log over the first --seconds of replays: frames more than 100 and 250 ms after the
    previous one, the time lost (each gap's excess over 33 ms, summed) and the longest gap;
  - GPU submit time by replay 300 and 600 ([HEAPGL] "GPU submits ... ms"), the stall that run 130 had in the menu;
  - the first load that ends in a named level ([LOADEP]): the card's rate and its file-call span.
The comparison gives each measure's mean by way and the difference with a 90 % Welch interval; a difference counts only when
its interval does not cross 0. A launch that wrote a new pack ([GLPROG] "saved-program pack written") is listed but left out of
the comparison: writing it is card work the other launches do not have. Reads only those files.
"""
import argparse
import math
import re
import statistics
from pathlib import Path

T90 = {1: 6.314, 2: 2.920, 3: 2.353, 4: 2.132, 5: 2.015, 6: 1.943, 7: 1.895, 8: 1.860, 9: 1.833, 10: 1.812, 12: 1.782, 15: 1.753,
       20: 1.725, 30: 1.697}


def t90(dof):
    keys = sorted(T90)
    for k in keys:
        if dof <= k:
            return T90[k]
    return 1.645


def launch_dirs(paths):
    out = []
    for p in paths:
        p = Path(p)
        if (p / 'stdout.log').exists():
            out.append(p)
        else:
            out.extend(sorted(d for d in p.iterdir() if (d / 'stdout.log').exists()))
    return out


def read_launch(d, seconds):
    r = {'dir': d.name, 'way': '?', 'wrote': False, 'reader_ms': None, 'programs': None, 'submit300': None, 'submit600': None, 'load_mbs': None,
         'load_span_s': None}
    for line in open(d / 'stdout.log', encoding='utf-8', errors='replace'):
        if 'saved-program pack written' in line:
            r['wrote'] = True
        elif '[BOOTAB]' in line:
            r['way'] = 'files' if 'their files' in line else 'pack'
        elif '[GLPROG]' in line:
            m = re.search(r'(\d+) saved programs queued for background compile in (\d+) ms', line)
            if m:
                r['programs'], r['reader_ms'] = int(m.group(1)), int(m.group(2))
            if 'read from the pack:' in line:
                r['read'] = 'pack'
            elif re.search(r'read from \d+ files', line):
                r['read'] = 'files'
        elif '[HEAPGL] replay' in line:
            m = re.search(r'replay (\d+):.*GPU submits \d+, (\d+) ms', line)
            if m and m.group(1) in ('300', '600'):
                r['submit' + m.group(1)] = int(m.group(2))
        elif '[LOADEP]' in line and r['load_mbs'] is None:
            m = re.search(r'file calls over (\d+) ms .*card ([\d.]+) MB in \d+ refills, (\d+) ms .*level (.*) -> (.*)$', line)
            if m and m.group(5).strip() not in ('?', m.group(4).strip()):
                r['load_mbs'] = float(m.group(2)) / max(int(m.group(3)), 1) * 1000
                r['load_span_s'] = int(m.group(1)) / 1000
    # The way that actually happened wins over the launch counter (a pack launch without a valid pack reads the files).
    if r.get('read'):
        r['way'] = r['read']
    ts = []
    fl = d / 'frames.log'
    if fl.exists():
        for line in open(fl, encoding='utf-8', errors='replace'):
            if line.startswith('#'):
                continue
            p = line.split('|')[0].split()
            if len(p) < 9:
                continue
            try:
                t = float(p[2])
            except ValueError:
                continue
            if t > seconds:
                break
            ts.append(t)
    gaps = [(b - a) * 1000 for a, b in zip(ts, ts[1:])]
    r['frames'] = len(ts)
    r['over100'] = sum(1 for g in gaps if g > 100)
    r['over250'] = sum(1 for g in gaps if g > 250)
    r['lost_ms'] = sum(max(0.0, g - 33.3) for g in gaps)
    r['max_gap'] = max(gaps) if gaps else 0.0
    return r


MEASURES = [('reader_ms', 'reader ms', '%.0f'), ('over100', 'gaps >100 ms', '%.1f'), ('over250', 'gaps >250 ms', '%.1f'),
            ('lost_ms', 'time lost ms', '%.0f'), ('max_gap', 'longest gap ms', '%.0f'), ('submit300', 'submits by 300 ms', '%.0f'),
            ('submit600', 'submits by 600 ms', '%.0f'), ('load_mbs', 'first load MB/s', '%.1f'), ('load_span_s', 'first load s', '%.1f')]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('paths', nargs='+')
    ap.add_argument('--seconds', type=float, default=25.0, help='replay seconds of the title menu read from frames.log')
    a = ap.parse_args()
    rows = [read_launch(d, a.seconds) for d in launch_dirs(a.paths)]
    if not rows:
        raise SystemExit('no launch folders')
    print(f"{'launch':22s} {'way':5s} " + ' '.join(f'{h:>17s}' for _, h, _ in MEASURES))
    for r in rows:
        cells = []
        for k, _, f in MEASURES:
            cells.append(f'{(f % r[k]) if r.get(k) is not None else "-":>17s}')
        print(f"{r['dir'][:22]:22s} {r['way']:5s} " + ' '.join(cells) + ('   (wrote the pack: left out)' if r['wrote'] else ''))
    print()
    for k, h, f in MEASURES:
        A = [r[k] for r in rows if r['way'] == 'pack' and not r['wrote'] and r.get(k) is not None]
        B = [r[k] for r in rows if r['way'] == 'files' and not r['wrote'] and r.get(k) is not None]
        if len(A) < 2 or len(B) < 2:
            print(f'{h:18s}: pack {len(A)} launches, files {len(B)}: too few for an interval')
            continue
        ma, mb = statistics.mean(A), statistics.mean(B)
        va, vb = statistics.variance(A), statistics.variance(B)
        se = math.sqrt(va / len(A) + vb / len(B))
        dof = (va / len(A) + vb / len(B)) ** 2 / max((va / len(A)) ** 2 / (len(A) - 1) + (vb / len(B)) ** 2 / (len(B) - 1), 1e-12)
        d = ma - mb
        w = t90(max(1, int(dof))) * se
        shown = 'shown' if (d - w) * (d + w) > 0 else 'not shown'
        print(f'{h:18s}: pack {f % ma} ({len(A)}) against files {f % mb} ({len(B)}): difference {f % d}, 90 % {f % (d - w)} to {f % (d + w)}, {shown}')


if __name__ == '__main__':
    main()
