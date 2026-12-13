"""Runs the perft suite (tests/perft-suite.epd) on a UCI engine and checks the
node counts. Usage: python perft_suite.py <engine.exe> [epd]
Prints one line per position (nodes, expected, time) and the total time."""
import subprocess, sys, time, os
exe = os.path.abspath(sys.argv[1])
epd = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(__file__), 'perft-suite.epd')
bad, total_t, total_n = 0, 0.0, 0
for line in open(epd):
    line = line.strip()
    if not line or line.startswith('#'):
        continue
    fen, depth, exp, c960 = line.split(';')
    cmds = f"setoption name UCI_Chess960 value {'true' if c960=='1' else 'false'}\nposition fen {fen}\ngo perft {depth}\nquit\n"
    t = time.time()
    out = subprocess.run([exe], input=cmds, capture_output=True, text=True, creationflags=getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)).stdout
    t = time.time() - t
    nodes = int([l for l in out.splitlines() if l.startswith('Nodes searched')][-1].split(':')[1])
    ok = nodes == int(exp)
    bad += not ok
    total_t += t; total_n += nodes
    print(f"{'OK ' if ok else 'BAD'} d{depth} {nodes:>10} exp {exp:>10} {t:6.2f}s  {fen}")
print(f"{'ALL OK' if not bad else str(bad)+' FAILED'}  nodes {total_n}  time {total_t:.2f}s  {total_n/total_t/1e6:.2f} Mnps")
sys.exit(1 if bad else 0)
