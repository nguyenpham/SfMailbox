"""Compares 'mbdump' output of SfMailbox and the bitboard baseline.
Usage: python tests/dump_diff.py <mailbox.exe> <baseline.exe> <depth> [fen ...]
Lines are sorted (the move order of the two engines differs) and diffed; the
first differences are printed. Default FENs: the bench start, Kiwipete and a
few tactical/endgame positions."""
import subprocess, sys, os
mb, bb, depth = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]), sys.argv[3]
fens = sys.argv[4:] or [
    "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 10",
    "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
    "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1",
    "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1",
    "4rrk1/pp1n3p/3q2pQ/2p1pb2/2PP4/2P3N1/P2B2PP/4RRK1 b - - 7 19",
    "r1bq1rk1/pp2bppp/2n1pn2/3p4/2PP4/2N1PN2/PP2BPPP/R2QKB1R w KQ - 0 8",
]
low = getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
bad = 0
for fen in fens:
    out = []
    for exe in (mb, bb):
        r = subprocess.run([exe], input=f"position fen {fen}\nmbdump {depth}\nquit\n",
                           capture_output=True, text=True, creationflags=low)
        out.append(sorted(l for l in r.stdout.splitlines() if " gc" in l))
    a, b = out
    diffs = [(x, y) for x, y in zip(a, b) if x != y]
    if len(a) != len(b) or diffs:
        bad += 1
        print(f"DIFF ({len(a)} vs {len(b)} lines) {fen}")
        for x, y in diffs[:5]:
            print("  mb:", x, "\n  bb:", y)
    else:
        print(f"same ({len(a)} moves) {fen}")
sys.exit(1 if bad else 0)
