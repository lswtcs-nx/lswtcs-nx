#!/usr/bin/env python3
"""Boot comparison: one row per launch, then two groups of launches compared (log141, log142).

  python tools/boot_ab.py <launch folder or folder of launch folders> ... [--by way|mode] [--seconds 25]

Each launch folder holds the stdout.log and frames.log of one launch. Per launch:
  - the console mode ([CLOCK] op=handheld / docked) and how the saved programs were read ([BOOTAB], [GLPROG] "read from the
    pack" / "read from N files") with the reader's time;
  - the title menu's hitches, from frames.log over the first --seconds of replays: frames more than 100 and 250 ms after the
    previous one, the time lost (each gap's excess over 33 ms, summed) and the longest gap;
  - GPU submit time by replay 300 and 600 ([HEAPGL] "GPU submits ... ms"), the stall the title menu has in handheld sessions;
  - the first load that ends in a named level ([LOADEP]): the card's rate and its file-call span;
  - with LSWTCS_GPUPROBE=1 (log142), from [GPUPROBE]: slow submits in the first 60 s, how many began with the GPU behind on
    earlier work, and in how many the GPU service answered a syncpoint read (host1x) and a GPU timer read while it lasted;
    from log143, how many our own GPU memory work (create, free, map) overlapped and how many saw a clock change.
--by way (default) compares the pack with the files (LSWTCS_BOOTAB=1 launches); --by mode compares handheld with docked.
Each measure's mean by group and the difference with a 90 % Welch interval; a difference counts only when its interval does not
cross 0. A launch that wrote a new pack ([GLPROG] "saved-program pack written") is listed but left out of a --by way comparison:
writing it is card work the other launches do not have. Reads only those files.
"""
import argparse
import math
import re
import statistics
from pathlib import Path

T90 = {1: 6.314, 2: 2.920, 3: 2.353, 4: 2.132, 5: 2.015, 6: 1.943, 7: 1.895, 8: 1.860, 9: 1.833, 10: 1.812, 12: 1.782, 15: 1.753,
       20: 1.725, 30: 1.697}


def t90(dof):
    for k in sorted(T90):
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
    r = {'dir': d.name, 'way': '?', 'mode': '?', 'wrote': False, 'reader_ms': None, 'programs': None, 'submit300': None,
         'submit600': None, 'load_mbs': None, 'load_span_s': None, 'probe_slow': None, 'probe_behind': None, 'probe_sync_ok': None,
         'probe_timer_ok': None}
    slow = []
    for line in open(d / 'stdout.log', encoding='utf-8', errors='replace'):
        if r['mode'] == '?' and '[CLOCK]' in line:
            m = re.search(r' op=(\w+)', line)
            if m:
                r['mode'] = m.group(1)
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
        elif '[GPUPROBE] slow submit at' in line:
            m = re.search(r'GPU (-?\d+) behind\) \| probe pairs begun inside (\d+): syncpoint read under 5 ms (\d+) .*GPU timer under 5 ms (\d+)',
                          line)
            if m:
                ops = re.search(r'overlapping: create (\d+), free (\d+), map (\d+)', line)
                clk = re.search(r'clocks before gpu (\d+) emc (\d+) MHz, during gpu (\d+)-(\d+) emc (\d+)-(\d+)', line)
                busy = int(bool(ops and sum(int(x) for x in ops.groups())))
                moved = int(bool(clk and len({clk.group(1), clk.group(3), clk.group(4)}) + len({clk.group(2), clk.group(5), clk.group(6)}) > 2))
                slow.append(tuple(int(x) for x in m.groups()) + (busy, moved))
        elif '[GPUPROBE] first' in line:
            m = re.search(r'slow submits \(100 ms\+, read included\) (\d+)', line)
            if m:
                r['probe_slow'] = int(m.group(1))
    # The way that actually happened wins over the launch counter (a pack launch without a valid pack reads the files).
    if r.get('read'):
        r['way'] = r['read']
    if r['probe_slow'] is not None:
        probed = [s for s in slow if s[1] > 0]   # slow submits the probe thread made at least one call during
        r['probe_behind'] = sum(1 for s in slow if s[0] > 0)
        r['probe_sync_ok'] = sum(1 for s in probed if s[2] > 0)
        r['probe_timer_ok'] = sum(1 for s in probed if s[3] > 0)
        r['probe_probed'] = len(probed)
        r['probe_ops'] = sum(s[4] for s in slow if len(s) > 4)
        r['probe_clock'] = sum(s[5] for s in slow if len(s) > 5)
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
            ('submit600', 'submits by 600 ms', '%.0f'), ('load_mbs', 'first load MB/s', '%.1f'), ('load_span_s', 'first load s', '%.1f'),
            ('probe_slow', 'probe slow subs', '%.1f')]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('paths', nargs='+')
    ap.add_argument('--by', choices=('way', 'mode'), default='way', help='way: pack against files; mode: handheld against docked')
    ap.add_argument('--seconds', type=float, default=25.0, help='replay seconds of the title menu read from frames.log')
    a = ap.parse_args()
    rows = [read_launch(d, a.seconds) for d in launch_dirs(a.paths)]
    if not rows:
        raise SystemExit('no launch folders')
    print(f"{'launch':22s} {'mode':8s} {'way':5s} " + ' '.join(f'{h:>17s}' for _, h, _ in MEASURES))
    for r in rows:
        cells = [f'{(f % r[k]) if r.get(k) is not None else "-":>17s}' for k, _, f in MEASURES]
        print(f"{r['dir'][:22]:22s} {r['mode'][:8]:8s} {r['way']:5s} " + ' '.join(cells) + ('   (wrote the pack)' if r['wrote'] else ''))
    probed = [r for r in rows if r['probe_slow'] is not None]
    if probed:
        print('\nGPU submit probe (first 60 s): slow submits; begun with the GPU behind; probed while slow; of those, the syncpoint read '
              'answered under 5 ms / the GPU timer answered under 5 ms; overlapped by our GPU memory work (log143); with a clock change (log143)')
        for r in probed:
            print(f"  {r['dir'][:22]:22s} {r['mode'][:8]:8s} slow {r['probe_slow']:3d}  behind {r['probe_behind']:3d}  probed "
                  f"{r['probe_probed']:3d}  syncpoint ok {r['probe_sync_ok']:3d}  GPU timer ok {r['probe_timer_ok']:3d}  "
                  f"with our GPU memory work {r['probe_ops']:3d}  with a clock change {r['probe_clock']:3d}")
    print()
    if a.by == 'way':
        ga, gb, la, lb = 'pack', 'files', 'pack', 'files'
        keep = [r for r in rows if not r['wrote']]
    else:
        ga, gb, la, lb = 'handheld', 'docked', 'handheld', 'docked'
        keep = rows
    for k, h, f in MEASURES:
        A = [r[k] for r in keep if r[a.by] == ga and r.get(k) is not None]
        B = [r[k] for r in keep if r[a.by] == gb and r.get(k) is not None]
        if len(A) < 2 or len(B) < 2:
            print(f'{h:18s}: {la} {len(A)} launches, {lb} {len(B)}: too few for an interval')
            continue
        ma, mb = statistics.mean(A), statistics.mean(B)
        va, vb = statistics.variance(A), statistics.variance(B)
        se = math.sqrt(va / len(A) + vb / len(B))
        dof = (va / len(A) + vb / len(B)) ** 2 / max((va / len(A)) ** 2 / (len(A) - 1) + (vb / len(B)) ** 2 / (len(B) - 1), 1e-12)
        d = ma - mb
        w = t90(max(1, int(dof))) * se
        shown = 'shown' if (d - w) * (d + w) > 0 else 'not shown'
        print(f'{h:18s}: {la} {f % ma} ({len(A)}) against {lb} {f % mb} ({len(B)}): difference {f % d}, 90 % {f % (d - w)} to '
              f'{f % (d + w)}, {shown}')


if __name__ == '__main__':
    main()
