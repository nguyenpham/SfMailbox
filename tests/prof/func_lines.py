"""Line-level profile of the functions whose name contains a given text.
Usage: python tests/prof/func_lines.py <samples.txt> <engine-built-with-g.exe> <name part> [top]
Like lines.py, but only the samples inside the matching functions (nm symbols)
are mapped to source lines. Each sample is mapped through the inline chain
(addr2line -i); the line printed is the innermost frame, plus the line of the
matching function itself that the inlined code came from ("via")."""
import bisect, collections, subprocess, sys

samples, exe, part = sys.argv[1], sys.argv[2], sys.argv[3]
top = int(sys.argv[4]) if len(sys.argv) > 4 else 40

base, syms = None, []
for line in subprocess.run(["nm", "-C", "--defined-only", exe], capture_output=True, text=True).stdout.splitlines():
    p = line.split(" ", 2)
    if len(p) == 3 and p[2] == "__image_base__":
        base = int(p[0], 16)
    if len(p) == 3 and p[1] in "tTwW":
        syms.append((int(p[0], 16), p[2]))
base = base or 0x140000000
syms.sort()
addrs = [a for a, _ in syms]
with open(samples) as f:
    next(f)
    cnt = collections.Counter(int(l, 16) + base for l in f if l.strip())
sel = collections.Counter()
for a, n in cnt.items():
    i = bisect.bisect_right(addrs, a) - 1
    if i >= 0 and part in syms[i][1]:
        sel[a] += n
total = sum(sel.values())
hot = [a for a, _ in sel.most_common(2000)]
out = subprocess.run(["addr2line", "-i", "-a", "-e", exe] + [hex(a) for a in hot],
                     capture_output=True, text=True, stdin=subprocess.DEVNULL).stdout.splitlines()
agg, cur, chain = collections.Counter(), None, []
def flush():
    if cur is not None and chain:
        name = lambda l: l.replace("\\", "/").split("/")[-1].split(" ")[0]
        agg[name(chain[0]) + ("  via " + name(chain[-1]) if len(chain) > 1 else "")] += sel[cur]
for l in out:
    if l.startswith("0x"):
        flush(); cur, chain = int(l, 16), []
    else:
        chain.append(l)
flush()
print(f"{total} samples in functions matching '{part}'")
for l, n in agg.most_common(top):
    print(f"{100.0 * n / total:5.1f}%  {l}")
