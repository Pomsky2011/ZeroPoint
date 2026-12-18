#!/usr/bin/env python3
"""apu_prof_report.py MAP PROFILE TICKS [BASE_PROFILE BASE_TICKS]: group test_zpa_engine --profile output by the label each address falls under
(MAP = apuasm's APUASM_MAP file). With a base profile, prints the per-tick difference (what the busy ticks cost over the quiet ones)."""
import bisect, sys
def load_map(p):
    L = sorted((int(a, 16), n) for a, n in (l.split() for l in open(p) if l.strip()))
    return [a for a, _ in L], [n for _, n in L]
def load_prof(p, ticks):
    r = {}
    for l in open(p):
        a, c = l.split()
        r[int(a, 16)] = int(c) / ticks
    return r
def by_label(addrs, names, prof):
    out = {}
    for pc, c in prof.items():
        i = bisect.bisect_right(addrs, pc) - 1
        out[names[i] if i >= 0 else '?'] = out.get(names[i] if i >= 0 else '?', 0) + c
    return out
if len(sys.argv) not in (4, 6):
    sys.exit(__doc__)
addrs, names = load_map(sys.argv[1])
a = by_label(addrs, names, load_prof(sys.argv[2], float(sys.argv[3])))
if len(sys.argv) == 6:
    b = by_label(addrs, names, load_prof(sys.argv[4], float(sys.argv[5])))
    a = {k: a.get(k, 0) - b.get(k, 0) for k in set(a) | set(b)}
tot = sum(a.values())
for k, v in sorted(a.items(), key=lambda kv: -abs(kv[1])):
    if abs(v) >= 1: print("%-24s %9.1f" % (k, v))
print("%-24s %9.1f" % ("TOTAL per tick", tot))
