"""Line-level profile from sampler.exe output, for an engine built with -g
(make ... EXTRACXXFLAGS=-g EXTRALDFLAGS=-g).
Usage: python tests/prof/lines.py <samples.txt> <engine.exe> [top]
Maps the 600 hottest addresses to source lines with addr2line (innermost
inlined frame) and prints the hottest lines."""
import collections, subprocess, sys

samples, exe = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 30

base = None
for line in subprocess.run(["nm", exe], capture_output=True, text=True).stdout.splitlines():
    if line.endswith(" __image_base__"):
        base = int(line.split()[0], 16)
if base is None:
    base = 0x140000000

with open(samples) as f:
    next(f)
    cnt = collections.Counter(int(l, 16) + base for l in f if l.strip())
total = sum(cnt.values())
hot = [a for a, _ in cnt.most_common(600)]
out = subprocess.run(["addr2line", "-e", exe] + [hex(a) for a in hot],
                     capture_output=True, text=True, stdin=subprocess.DEVNULL).stdout.splitlines()
agg = collections.Counter()
for a, l in zip(hot, out):
    agg[l.replace("\\", "/").split("/")[-1].split(" ")[0]] += cnt[a]
print(f"{total} samples (lines below cover the 600 hottest addresses)")
for l, n in agg.most_common(top):
    print(f"{100.0 * n / total:5.1f}%  {l}")
