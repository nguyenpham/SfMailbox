"""Round-robin perft speed of several engines, a FRESH process per run.

Usage: python tests/perft_rr.py <rounds> <engine1.exe> <engine2.exe> ...

Each measurement: start the engine, then perft 5 of Kiwipete and perft 6 of
the start position (no bulk counting in SfMailbox or the baseline), CPU cycles
of the engine process from 'go perft' to the answer (as speed.py). The order
of the engines is reversed every other round. Prints cycles per node (best and
median) and each engine's speed relative to the first one.

Why: speed.py keeps one process per engine for all rounds; on the 9950X3D
such a process can keep a good or bad placement for its whole life (seen
2026-12-17: the same main source measured 0.66 and 1.0 of SF19 in perft).
Engine paths need a directory part (./sfmb.exe)."""
import os, sys, statistics
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from speed import Engine
POS = [("r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1", 5),
       ("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", 6)]
exes = sys.argv[2:]; rounds = int(sys.argv[1])
res = {e: [] for e in exes}
for r in range(rounds):
    order = list(range(len(exes)))
    if r % 2: order.reverse()
    for i in order:
        e = Engine(exes[i]); n = c = 0
        for fen, d in POS:
            nn, cc = e.perft(fen, d, False); n += nn; c += cc
        e.quit(); res[exes[i]].append(c / n)
for e in exes:
    v = res[e]
    print(f"{e:28s} best {min(v):7.1f} median {statistics.median(v):7.1f}  speed vs first (median) "
          f"{statistics.median(res[exes[0]])/statistics.median(v):.3f} (best) {min(res[exes[0]])/min(v):.3f}")
