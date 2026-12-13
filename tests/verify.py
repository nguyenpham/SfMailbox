"""SfMailbox correctness check, run after every change.

  python tests/verify.py [--debug out/sfmb-debug.exe] [--canon out/sfmb-canon.exe] [--fast out/sfmb.exe]
                         [--scalar out/sfmb-scalar.exe] [--scanon out/sfmb-scanon.exe]

1. canon: the -DMB_CANONICAL_ORDER build must search exactly the same tree as the
   baseline built with the same flag: bench node counts must be equal
   (2331920 for 'bench', 17592715 for 'bench 16 1 17', both measured on baseline/).
2. fast: the normal build must pass the perft suite (tests/perft-suite.epd).
3. debug: the debug build (asserts on, pos_is_ok after every move incl. a full
   recomputation of the blockers) must run perft (depth-2) and a bench without
   an assert failure.
4. scalar (when built: sh tests/build.sh scalar): the plain mailbox (-DMB_NO_SIMD)
   must pass the canonical bench and the perft suite too.
"""
import argparse, os, subprocess, sys

BENCH_CANON = 2331920
here = os.path.dirname(os.path.abspath(__file__))
low = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)

def run(exe, args=(), inp=None):
    return subprocess.run([os.path.abspath(exe), *args], input=inp, capture_output=True,
                          text=True, creationflags=low)

def bench_nodes(exe, args=()):
    r = run(exe, ["bench", *args])
    return int([l for l in r.stderr.splitlines() + r.stdout.splitlines()
                if l.startswith("Nodes searched")][-1].split(":")[1])

ap = argparse.ArgumentParser()
ap.add_argument("--canon", default="out/sfmb-canon.exe")
ap.add_argument("--fast", default="out/sfmb.exe")
ap.add_argument("--debug", default="out/sfmb-debug.exe")
ap.add_argument("--scalar", default="out/sfmb-scalar.exe")
ap.add_argument("--scanon", default="out/sfmb-scanon.exe")
a = ap.parse_args()
ok = True

n = bench_nodes(a.canon)
print(f"canonical bench: {n} (expected {BENCH_CANON})", "OK" if n == BENCH_CANON else "BAD")
ok &= n == BENCH_CANON

r = subprocess.run([sys.executable, os.path.join(here, "perft_suite.py"), a.fast],
                   capture_output=True, text=True)
print("perft suite:", r.stdout.strip().splitlines()[-1])
ok &= r.returncode == 0

bad = 0
for line in open(os.path.join(here, "perft-suite.epd")):
    if not line.strip() or line.startswith("#"):
        continue
    fen, d, exp, c = line.strip().split(";")
    r = run(a.debug, inp=f"setoption name UCI_Chess960 value {'true' if c=='1' else 'false'}\n"
                         f"position fen {fen}\ngo perft {max(1, int(d) - 2)}\nquit\n")
    if r.returncode or "Nodes searched" not in r.stdout:
        bad += 1
        print("debug perft FAILED:", fen, r.stderr[-300:])
r = run(a.debug, ["bench", "16", "1", "10"])
if r.returncode:
    bad += 1
    print("debug bench FAILED:", r.stderr[-300:])
print("debug asserts:", "OK" if not bad else f"{bad} FAILED")
ok &= not bad

if os.path.exists(a.scanon) and os.path.exists(a.scalar):
    n = bench_nodes(a.scanon)
    print(f"scalar canonical bench: {n}", "OK" if n == BENCH_CANON else "BAD")
    ok &= n == BENCH_CANON
    r = subprocess.run([sys.executable, os.path.join(here, "perft_suite.py"), a.scalar],
                       capture_output=True, text=True)
    print("scalar perft suite:", r.stdout.strip().splitlines()[-1])
    ok &= r.returncode == 0
else:
    print("scalar: not built (sh tests/build.sh scalar), skipped")

print("VERIFY", "PASSED" if ok else "FAILED")
sys.exit(0 if ok else 1)
