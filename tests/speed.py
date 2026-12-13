"""Speed comparison of two UCI engines (SfMailbox vs the bitboard baseline).

Usage: python tests/speed.py <engineA.exe> <engineB.exe> [rounds] [--no-perft] [--no-bench]

Perft: every position of tests/perft-suite.epd is run with 'go perft' (both
engines count without bulk counting: every leaf move is made and unmade). One
engine process per engine is kept open and only the CPU cycles of the engine process
from 'go perft' to the 'Nodes searched' line are counted, so start-up and net loading do not
count. The two engines alternate position by position and the whole suite is
run 'rounds' times; for each position the smallest cycle count is kept, since
other jobs on the PC can only make a run slower, never faster.

Bench: 'bench 16 1 13' (Stockfish's bench, one thread, depth 13) inside the
open engine processes, alternating A, B, A, B ... 'rounds' times; CPU cycles
per node, best and median. Each engine searches its own tree (the move order
differs), so cycles per node, not the total, is compared.

All processes run at Below Normal priority. Set BENCH_AFFINITY (a hex CPU
mask) to pin the engines, also for bench_rr.py and perft_rr.py. Prints a table and the ratios.
"""
import ctypes, os, statistics, subprocess, sys, time
from ctypes import wintypes

LOW = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
HERE = os.path.dirname(os.path.abspath(__file__))


def cpu_cycles(handle):
    """CPU cycles used by a process so far (Windows QueryProcessCycleTime).
    Under a busy CPU this is far steadier than wall time: waiting for a core
    does not count (cache and SMT sharing still do)."""
    c = ctypes.c_ulonglong()
    ctypes.windll.kernel32.QueryProcessCycleTime(wintypes.HANDLE(handle), ctypes.byref(c))
    return c.value


class Engine:
    def __init__(self, exe):
        self.p = subprocess.Popen([exe], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, text=True, bufsize=1,
                                  creationflags=LOW)
        # BENCH_AFFINITY (hex CPU mask, e.g. 0x30): pin the engine. On a CPU
        # with two different CCDs (Ryzen 9950X3D: one with 3D V-cache) an
        # unpinned run lands on either and its speed differs by up to ~30 %.
        aff = os.environ.get("BENCH_AFFINITY")
        if aff:
            ctypes.windll.kernel32.SetProcessAffinityMask(wintypes.HANDLE(self.p._handle),
                                                          ctypes.c_size_t(int(aff, 16)))
        self.send("uci")
        self.wait("uciok")

    def send(self, s):
        self.p.stdin.write(s + "\n")
        self.p.stdin.flush()

    def wait(self, prefix):
        while True:
            line = self.p.stdout.readline()
            if not line:
                raise RuntimeError("engine exited")
            if line.startswith(prefix):
                return line

    def perft(self, fen, depth, c960):
        self.send(f"setoption name UCI_Chess960 value {'true' if c960 else 'false'}")
        self.send(f"position fen {fen}")
        self.send("isready")
        self.wait("readyok")
        t = cpu_cycles(self.p._handle)
        self.send(f"go perft {depth}")
        line = self.wait("Nodes searched")
        return int(line.split(":")[1]), cpu_cycles(self.p._handle) - t

    def quit(self):
        self.send("quit")
        self.p.wait()


def bench(engine):
    """'bench 16 1 13' inside an open engine process (net already loaded);
    returns (nodes, CPU cycles of the engine process)."""
    engine.send("isready")
    engine.wait("readyok")
    t = cpu_cycles(engine.p._handle)
    engine.send("bench 16 1 13")
    nodes = int(engine.wait("Nodes searched").split(":")[1])
    engine.wait("Nodes/second")
    return nodes, cpu_cycles(engine.p._handle) - t


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    a, b = os.path.abspath(args[0]), os.path.abspath(args[1])
    rounds = int(args[2]) if len(args) > 2 else 3
    names = [os.path.basename(a), os.path.basename(b)]

    if "--no-perft" not in sys.argv:
        suite = []
        for line in open(os.path.join(HERE, "perft-suite.epd")):
            line = line.strip()
            if line and not line.startswith("#"):
                fen, depth, exp, c960 = line.split(";")
                suite.append((fen, int(depth), int(exp), c960 == "1"))
        engines = [Engine(a), Engine(b)]
        best = [[float("inf")] * len(suite) for _ in range(2)]
        for r in range(rounds):
            for i, (fen, depth, exp, c960) in enumerate(suite):
                order = (0, 1) if (i + r) % 2 == 0 else (1, 0)
                for e in order:
                    n, t = engines[e].perft(fen, depth, c960)
                    if n != exp:
                        print(f"PERFT MISMATCH {names[e]} {fen} d{depth}: {n} != {exp}")
                        sys.exit(1)
                    best[e][i] = min(best[e][i], t)
        for e in engines:
            e.quit()
        total_n = sum(x[2] for x in suite)
        print(f"Perft suite ({len(suite)} positions, {total_n} nodes, best of {rounds}, no bulk counting)")
        print(f"  CPU cycles per node (engine process cycles, QueryProcessCycleTime); ratio = speed of A / B")
        print(f"  {'position':<64} {names[0]:>12} {names[1]:>12}   ratio")
        for i, (fen, depth, exp, c960) in enumerate(suite):
            print(f"  {fen[:58]+' d'+str(depth):<64} {best[0][i]/exp:10.1f}  {best[1][i]/exp:10.1f} "
                  f"   {best[1][i]/best[0][i]:5.3f}")
        ta, tb = sum(best[0]), sum(best[1])
        print(f"  {'TOTAL':<64} {ta/total_n:10.1f}  {tb/total_n:10.1f}    {tb/ta:5.3f}"
              f"   ({names[0]} / {names[1]} speed)")

    if "--no-bench" not in sys.argv:
        engines = [Engine(a), Engine(b)]
        res = {0: [], 1: []}
        nodes = [0, 0]
        for r in range(rounds):
            for e in ((0, 1) if r % 2 == 0 else (1, 0)):
                n, cyc = bench(engines[e])
                nodes[e] = n
                res[e].append(cyc / n)
        for e in engines:
            e.quit()
        print(f"Bench 16 1 13 ({rounds} runs each, alternating), CPU cycles per node")
        for e in (0, 1):
            print(f"  {names[e]:<20} nodes {nodes[e]:>9}  best {min(res[e]):8.1f}"
                  f"  median {statistics.median(res[e]):8.1f}  all {[round(x, 1) for x in res[e]]}")
        print(f"  speed ratio (best) {min(res[1]) / min(res[0]):.3f}"
              f"  (median) {statistics.median(res[1]) / statistics.median(res[0]):.3f}"
              f"   ({names[0]} / {names[1]} speed)")


if __name__ == "__main__":
    main()
