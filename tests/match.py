"""Runs a fastchess match at Below Normal priority (the engines inherit it).

Usage: python tests/match.py <run dir> <name> <fastchess args...>

The run dir must hold fastchess.exe, the engines and the NNUE net (Stockfish
finds the net in its working directory). Output goes to <run dir>/<name>.log,
the games to <name>.pgn. Example (the equal-nodes match of docs/results.md):

  python tests/match.py <run dir> nodes50k \
    -engine cmd=./sfmb.exe name=SfMailbox -engine cmd=./sf19-nobulk.exe name=SF19 \
    -each tc=inf nodes=50000 option.Hash=16 option.Threads=1 \
    -openings file=<path>/UHO_4060_v4.epd format=epd order=random \
    -games 2 -rounds 2000 -repeat -concurrency 10

On Windows the match runs at Below Normal priority, so other work on the PC
keeps priority; elsewhere it runs at the normal priority.
"""
import os, subprocess, sys

run, name, args = sys.argv[1], sys.argv[2], sys.argv[3:]
log = open(os.path.join(run, name + ".log"), "w")
fc = "fastchess.exe" if os.name == "nt" else "fastchess"
cmd = [os.path.join(run, fc)] + args + ["-pgnout", f"file={name}.pgn"]
p = subprocess.Popen(cmd, cwd=run, stdout=log, stderr=subprocess.STDOUT,
                     creationflags=getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0))
sys.exit(p.wait())
