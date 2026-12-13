"""Round-robin perft speed of several engines (CPU cycles per node).

Usage: python tests/perft_rr.py <rounds> <engine1.exe> <engine2.exe> ...

Each measurement runs, in a FRESH engine process, 'go perft 5' from Kiwipete
and 'go perft 6' from the start position (312,751,014 nodes, no bulk counting:
every leaf move is made and unmade) and counts the CPU cycles of the engine
process from just before the first 'go perft' to the last 'Nodes searched'
line (QueryProcessCycleTime: waiting for a core does not count, so this is far
steadier than wall time on a busy PC). The engine order is reversed every
other round. Prints cycles per node (best and median) and the speed of each
engine relative to the first one, as tests/bench_rr.py does for the bench.
Engine paths need a directory part (./sfmb.exe, not sfmb.exe)."""
import os, statistics, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from speed import Engine

KIWI = "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1"
START = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"
JOBS = [(KIWI, 5), (START, 6)]

exes = sys.argv[2:]; rounds = int(sys.argv[1])
res = {e: [] for e in exes}
for r in range(rounds):
    order = list(range(len(exes)))
    if r % 2: order.reverse()
    for i in order:
        e = Engine(exes[i]); n = c = 0
        for fen, d in JOBS:
            dn, dc = e.perft(fen, d, False); n += dn; c += dc
        e.quit(); res[exes[i]].append(c / n)
for e in exes:
    v = res[e]
    print(f"{e:28s} best {min(v):6.2f} median {statistics.median(v):6.2f} cycles/node"
          f"  speed vs first (median) {statistics.median(res[exes[0]])/statistics.median(v):.3f}"
          f" (best) {min(res[exes[0]])/min(v):.3f}")
