#!/usr/bin/env python3
"""Per-letter effects on one thread's CPU from [THREADCPU] lines, fitted with a time trend.

Copied from the LEGO LOTR port (lotr360-nx, tools/threadcpu_fit.py, its build 230, recipe 36) for log140; TCS changes: the
default --min-ms is 8 (TCS's main thread spends ~18-22 ms a heavy replay, LOTR's ~42), and "all guest threads" includes
TCS's ring walker (guest_00000000/11). TCS thread names: main guest_00000000/0, walker guest_00000000/11, render render/-1.

usage: python tools/threadcpu_fit.py <stdout.log> --factors '!,6' [--from-line N] [--thread guest_00000000/0] [--min-ms 30]

Each [THREADCPU] line (one A/B window: the state's CPU ms a replay per thread, and guest calls a replay) is one sample. The fit is
log(ms) ~ letters + window index (+ log(guest calls), second fit), least squares with a Student 90 % interval per letter: a 2x2 of
letters reads both from all windows, and the trend takes out the scene's drift (gameplay 21: the last minute ~8 % slower in every
state). A third fit does the same for all guest threads' ns per guest call. --min-ms drops windows after the level (menus, ~15 ms).
Gameplay 21: ! -4.0 to -4.6 % on the main thread (shown) while frames/s did not show it.
"""
import argparse, re
import numpy as np
from scipy import stats

ap = argparse.ArgumentParser()
ap.add_argument("log")
ap.add_argument("--factors", required=True, help="comma-separated letters, each tested as present or absent in the state")
ap.add_argument("--from-line", type=int, default=0)
ap.add_argument("--thread", default="guest_00000000/0")
ap.add_argument("--min-ms", type=float, default=8.0)
a = ap.parse_args()
facs = a.factors.split(",")
pat = re.compile(re.escape(a.thread) + r" ([\d.]+)")
rows = []
for i, l in enumerate(open(a.log, encoding="utf-8", errors="replace"), 1):
    if i <= a.from_line or "[THREADCPU]" not in l:
        continue
    m = pat.search(l)
    c = re.search(r"calls per replay (\d+) k", l)
    if not m or not c:
        continue
    ms = float(m.group(1))
    if ms < a.min_ms:
        continue
    tot = sum(float(x) for x in re.findall(r"guest_[0-9A-F]+/\d+ ([\d.]+)", l))
    rows.append((re.search(r"state (\S+):", l).group(1), ms, float(c.group(1)), tot))
print(f"{len(rows)} windows of {a.thread} from line {a.from_line}")


def fit(name, yv, extra=None):
    y = np.log(yv)
    n = len(y)
    cols = [np.ones(n)] + [np.array([1.0 if f in r[0] else 0.0 for r in rows]) for f in facs] + [np.arange(n, dtype=float)]
    if extra is not None:
        cols.append(np.log(extra))
    X = np.column_stack(cols)
    dof = n - X.shape[1]
    if dof < 1:
        print(f"{name}: too few windows")
        return
    b = np.linalg.lstsq(X, y, rcond=None)[0]
    e = y - X @ b
    se = np.sqrt(np.diag((e @ e / dof) * np.linalg.inv(X.T @ X)))
    tq = stats.t.ppf(0.95, dof)
    pct = lambda v: f"{100 * (np.exp(v) - 1):+.1f}"
    parts = [f"{f}: {pct(b[k + 1])} % ({pct(b[k + 1] - tq * se[k + 1])} to {pct(b[k + 1] + tq * se[k + 1])})" for k, f in enumerate(facs)]
    print(f"{name} (dof {dof}): " + "  ".join(parts))


fit("CPU ms a replay", [r[1] for r in rows])
fit("CPU ms a replay, guest calls as covariate", [r[1] for r in rows], [r[2] for r in rows])
fit("all guest threads, ns per guest call", [r[3] * 1e3 / r[2] for r in rows])
