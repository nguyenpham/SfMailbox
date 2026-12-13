"""Prints a flat profile from sampler.exe output.
Usage: python tests/prof/report.py <samples.txt> <engine.exe> [top]
The engine must not be stripped (the Stockfish Makefile 'build' target keeps
the symbols). Samples outside the engine's own code (Windows DLLs, idle
threads waiting in the kernel) are counted as '[outside]'. Function names are
demangled with c++filt and shortened (template arguments and parameter lists
are dropped)."""
import bisect, collections, re, subprocess, sys

samples_file, exe = sys.argv[1], sys.argv[2]
top = int(sys.argv[3]) if len(sys.argv) > 3 else 40

nm = subprocess.run(["nm", "-C", "--defined-only", exe], capture_output=True, text=True).stdout
syms = []
image_base = None
for line in nm.splitlines():
    parts = line.split(" ", 2)
    if len(parts) == 3 and parts[1] in "tTwW":
        syms.append((int(parts[0], 16), parts[2]))
    if len(parts) == 3 and parts[2] == "__image_base__":
        image_base = int(parts[0], 16)
syms.sort()
addrs = [a for a, _ in syms]
if image_base is None:
    image_base = 0x140000000


def short(name):
    # drop parameter lists and template arguments to keep the lines readable
    depth, out = 0, []
    for ch in name:
        if ch in "<(":
            depth += 1
        elif ch in ">)":
            depth -= 1
        elif depth == 0:
            out.append(ch)
    s = "".join(out)
    s = re.sub(r"\s+\[clone[^\]]*\]", "", s)
    return s.replace("Stockfish::", "")[:90]


count = collections.Counter()
total = 0
with open(samples_file) as f:
    next(f)
    for line in f:
        rva = int(line, 16)
        va = image_base + rva
        i = bisect.bisect_right(addrs, va) - 1
        name = short(syms[i][1]) if i >= 0 and va - addrs[i] < 1 << 20 else "[outside]"
        count[name] += 1
        total += 1

inside = total - count["[outside]"]
print(f"{total} samples, {inside} in the engine")
for name, n in count.most_common(top):
    if name != "[outside]":
        print(f"{100.0 * n / inside:6.2f}%  {name}")
