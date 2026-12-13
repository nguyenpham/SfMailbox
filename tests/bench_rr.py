"""Round-robin bench speed of several engines.

Usage: python tests/bench_rr.py <rounds> <engine1.exe> <engine2.exe> ...

Each measurement is 'bench 16 1 13' in a FRESH engine process (the net loading
is not counted: CPU cycles from after 'readyok' to the end of the bench, as in
speed.py). The order of the engines is reversed every other round. Prints CPU
cycles per node (best and median) and each engine's speed relative to the
first one.

Why fresh processes: speed.py keeps one process per engine for all rounds, and
on a busy PC a process can keep a placement (which CCD and cache it shares,
where its memory landed) for its whole life, biasing every round of that engine
by up to ~25 % (seen 2026-12-09 with 26 other engine processes running).
The last column is the median of the per-round ratios (engines of one round
run back to back and see about the same load).
Engine paths need a directory part (./sfmb.exe, not sfmb.exe)."""
import os, sys, statistics
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from speed import Engine, bench
exes = sys.argv[2:]; rounds = int(sys.argv[1])
res = {e: [] for e in exes}
for r in range(rounds):
    order = list(range(len(exes)))
    if r % 2: order.reverse()
    for i in order:
        e = Engine(exes[i]); n, c = bench(e); e.quit(); res[exes[i]].append(c / n)
for e in exes:
    v = res[e]
    # per-round ratio to the first engine: the engines of one round run back
    # to back, so they see about the same load from other jobs on the PC; the
    # median of these ratios is steadier than the ratio of the medians
    rr = statistics.median(a / b for a, b in zip(res[exes[0]], v))
    print(f"{e:28s} best {min(v):7.1f} median {statistics.median(v):7.1f}  speed vs first (median) "
          f"{statistics.median(res[exes[0]])/statistics.median(v):.3f} (best) {min(res[exes[0]])/min(v):.3f}"
          f" (per-round median) {rr:.3f}")
