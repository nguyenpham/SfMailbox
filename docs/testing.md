# SfMailbox testing and tools

How the mailbox engine is checked against Stockfish 19, and the tools in `tests/`. On Windows all
tools run the engines at Below Normal priority, so that other work on the PC keeps priority. The
speed tools read the engine's CPU cycles with `QueryProcessCycleTime`, so they are for Windows.

## 1. One command: `tests/verify.py`

```
sh tests/build.sh all          # out/sfmb*.exe, out/sfbb*.exe (section 6)
python tests/verify.py
```

It checks these and prints `VERIFY PASSED` or `VERIFY FAILED`:
1. **Canonical bench**: `out/sfmb-canon.exe bench` must search exactly **2331920** nodes, the
   number the bitboard baseline built the same way gives (section 2).
2. **Perft suite**: `out/sfmb.exe` must give the right node count for the 25 positions of
   `tests/perft-suite.epd` (standard and Chess960: castling in every form, en passant with
   discovered checks, promotions, the usual tricky positions). Each line is
   `fen;depth;nodes;chess960`.
3. **Debug asserts**: `out/sfmb-debug.exe` runs perft (depth minus 2) on all 25 suite positions and `bench 16 1 10`
   with asserts on. After every move, `pos_is_ok()` checks:
   - the piece lists and indices against the board;
   - the keys and material;
   - the incremental (or SIMD) blockers against the scalar full scan, for every colour whose
     (lazy) blockers are computed: after `undo_move` the parent's ones, computed while its moves
     were generated, are checked;
   - the checkers, when known (they are lazy after the short `do_move`), against a
     recomputation;
   - (SIMD mailbox) the check squares (`check_squares_simd`, [design.md](design.md) section
     5.2), freshly computed and, when valid, the lazily stored `StateInfo::checkSq`, against the
     scalar `gives_direct_check_scalar()` for every square and piece type.
4. **Scalar mailbox** (when built): `out/sfmb-scanon.exe` (`-DMB_NO_SIMD -DMB_CANONICAL_ORDER`)
   must give the same canonical bench, and `out/sfmb-scalar.exe` must pass the perft suite.

Run it after every change. It takes about two minutes.

## 2. The exactness method: canonical move order

The two engines generate the same move *sets* in different orders, so their searches differ
and bench node counts cannot be compared directly. Building both with `-DMB_CANONICAL_ORDER`
sorts every generated list by its raw 16-bit move value (`movegen.cpp`, `generate()`, in both
`src/` and `baseline/src/`). Then the two engines search the very same tree, and the bench node
count must be equal (2331920 for `bench`; 17592715 for `bench 16 1 17`).

One number covers everything the search touches:
- move generation for every `GenType`, `legal`, `pseudo_legal` of TT moves;
- `gives_check`, SEE at every threshold the search uses;
- the move picker's lesser-threat scores;
- the NNUE threat and pawn-pair updates, and so the evaluation;
- repetition and cuckoo detection; the 50-move rule; stalemate.

A single wrong bit anywhere changes the count within a few thousand nodes. Perft alone checks
much less: it only sees `LEGAL` move generation and `do_move`.

## 3. Finding a difference: `mbdump`, `dump_diff.py`, traces

When the canonical bench differs, these tools find the first wrong function.

- **`mbdump <depth>`** (a UCI command in both engines, `src/mbdump.h`): walks the legal-move tree
  from the current position and prints one line per move with:
  - `gives_check`, `see_ge` at 11 thresholds, the direct-check test, the lesser-threat flags of
    `from`/`to`;
  - a hash of the NNUE threat changes, the number of checkers, the blockers;
  - the static evaluation, with the accumulators updated incrementally as in the search;
  - hashes of the `CAPTURES` and `QUIETS` lists, including SEE and `legal()` of every
    pseudo-legal move.
- **`python tests/dump_diff.py out/sfmb.exe out/sfbb.exe <depth> [fen...]`**: runs `mbdump` in
  both engines, sorts the lines (the move order differs) and prints the first differences.
  Default: 6 positions (start, Kiwipete, tactical and endgame positions).
- **`-DMB_TRACE`** (both engines): prints every search node (key, depth, window, FEN), every
  legal move tried, and the scored quiet moves; the traces of the two canonical builds can be
  diffed line by line.
- **`-DMB_KEYLOG`** (mailbox): writes one key per search node to `mbkeys.txt` at exit. It disturbs
  the compiler's inlining much less than `MB_TRACE`, which matters for bugs that only appear in
  some builds (section 5).

## 4. Speed: `tests/speed.py`

```
python tests/speed.py out/sfmb.exe out/sfbb.exe 3 [--no-perft] [--no-bench]
```

- **Perft**: every suite position is run in an engine process that stays open, so start-up
  and net loading are not counted.
  - Both engines' perft makes and unmakes **every** leaf move (no bulk counting:
    `perft.h` in both; Stockfish normally counts the last ply's legal moves without making
    them).
  - Timing is the engine process's own CPU cycles (`QueryProcessCycleTime`) from `go perft` to
    the answer. Other jobs make a run slower in wall time but use other cycles, so this stays
    steady while the PC is busy (cache and SMT sharing still count).
  - The engines alternate position by position, the suite is repeated `rounds` times, and the
    smallest count per position is kept.
  - Output: cycles per node per position, and the ratio.
- **Bench**: `bench 16 1 13` (one thread, depth 13, Stockfish's 16 positions) inside the open
  engine process, alternating, `rounds` times; cycles per node (best and median). The engines
  search different trees (move order), so only cycles per node is compared.

### 4.1 Bench on a busy PC: `tests/bench_rr.py`

```
python tests/bench_rr.py 10 ./sfbb.exe ./sfmb-old.exe ./sfmb.exe      # from out/
```

The same bench measurement, but every run is in a **fresh engine process**, for any number of
engines (round-robin, order reversed every other round); speed is given relative to the first
engine. Use it for bench comparisons while other jobs load the PC. With `speed.py` one process
per engine lives through all rounds, and with 26 other engine processes running a process could
keep a good or bad placement (CCD, shared caches, memory) for its whole life: two `speed.py` runs
of the same pair gave 0.96 and 1.27, while `bench_rr.py` runs agree within about 1 %. Engine paths need a directory part (`./sfmb.exe`).

It also prints the **median of the per-round ratios** to the first engine (last column): the
engines of one round run back to back and see about the same load, so this is steadier than the
ratio of the medians.

**Pinning: `BENCH_AFFINITY`.** On the Ryzen 9 9950X3D the two CCDs differ (one has the 3D
V-cache): an unpinned run lands on either, and the bench speed of one engine then varies by up
to ~30 % between runs (seen 2026-12-13, medians 2,500 to 4,500 cycles per node while the PC
was busy). Set `BENCH_AFFINITY` to a hex CPU mask to pin every engine process (`speed.py`,
`bench_rr.py`, `perft_rr.py`), e.g. one core of the less busy CCD:

```
BENCH_AFFINITY=0x30 python ../tests/bench_rr.py 20 ./sfmb-main.exe ./sfmb.exe     # CPUs 4-5
```

Compare only runs pinned the same way: the V-cache CCD runs everything faster.

**Same tree first.** Bench speed is cycles per node, which compares two builds only when they
search the same tree: check that both print the same `Nodes searched`. A change in the order of
generated moves changes the release tree (the canonical builds sort and hide it); then the
nodes may be cheaper or dearer on average and the "speed" is an artefact (2026-12-13:
`attack-tables` read as 1.075 per node on a tree with 21 % more nodes; on main's tree it was
0.988, docs/attack-tables.md §7.0). Compare the canonical builds, or undo the order change.

### 4.2 Perft on a busy PC: `tests/perft_rr.py`

```
python tests/perft_rr.py 6 ./sfbb.exe ./sfmb.exe      # from out/
```

The perft counterpart of `bench_rr.py`: per run a fresh process does Kiwipete perft 5 and the
start position perft 6 (312,751,014 nodes, no bulk counting) and the CPU cycles per node are
compared.

## 5. A bug worth knowing: the 64-entry board copy (fixed in 0aeddf1)

After the `OFFBOARD` sentinel went in, the canonical bench gave 2988425 instead of 2331920,
while perft, the debug asserts and all of `mbdump` were right. How it was found:
1. `bench 16 1 5` already differed. `-O0`, `-O1` and `debug=yes` builds were right; only
   optimised builds were wrong.
2. Linking `-O0` objects with one `-O3` object at a time pointed at `search.o`. Then flag tests
   (no LTO; LTO with `-fno-strict-aliasing`; `-ftrivial-auto-var-init`) showed: wrong only with
   LTO, and every build variant gave a *different* wrong count. That pattern means a read of
   garbage memory that depends on stack layout.
3. `-DMB_KEYLOG` kept the bug and gave the first diverging node. The search trace of the right
   build showed the move there: an en-passant capture that the wrong build did not prune.
4. Cause: `gives_check()` for en passant copied the board into `Piece b[64]`, and the sentinel
   ray walk read `b[64]`, one past the end: whatever was on the stack.

Fix: every board copy is a whole `PieceArray` (65 entries), and the helpers that walk a copy
take `const PieceArray&`, so the compiler rejects a short copy. Lesson for mailbox code with
sentinels: a sentinel must be part of the array type, not a convention.

## 6. Builds: `tests/build.sh`

`sh tests/build.sh [release|canon|debug|scalar|base|all]`: see [design.md](design.md) section 2.
`scalar` builds both `sfmb-scalar.exe` and `sfmb-scanon.exe` (the scalar canonical build).
`JOBS=n` sets the make jobs (default 4), `ARCH=...` the Stockfish architecture (default
`x86-64-avx512icl`).

**Experiment switch** `-DMB_EXP_NOTHREATS` (both engines): `do_move` lists no NNUE threat
features, to measure their share of the perft time ([results.md](results.md) section 2.2). The
evaluation is wrong in such a build; never play or bench with it. Build by hand, e.g.
`mingw32-make -j12 build ARCH=x86-64-avx512icl COMP=mingw OS=Windows_NT EXTRACXXFLAGS=-DMB_EXP_NOTHREATS`
in `src/` and in `baseline/src/`.
Every build begins with `make clean`. The Makefile does not notice when `EXTRACXXFLAGS` change,
and a canonical object once slipped into a "release" baseline that way.

## 7. Profiling on Windows: `tests/prof/`

gprof does not sample worker threads on Windows, so there is a small sampling profiler:
- `tests/prof/sampler.cpp`. Build it with
  `g++ -O2 -static -o out/sampler.exe tests/prof/sampler.cpp -lwinmm`, then run
  `out/sampler.exe samples.txt out/sfmb.exe bench 16 1 16`, or
  `out/sampler.exe samples.txt out/sfmb.exe "<commands.txt"` (feeds a command file to stdin).
  About every millisecond it suspends the engine's threads and records their instruction
  pointers.
- `python tests/prof/report.py samples.txt out/sfmb.exe`: a flat profile per function
  (symbols via `nm`).
- `python tests/prof/lines.py samples.txt out/sfmb-g.exe`: per source line, for a build made
  with `EXTRACXXFLAGS=-g EXTRALDFLAGS=-g`.
- `python tests/prof/func_lines.py samples.txt out/sfmb-g.exe <name part>`: per source line,
  only inside the functions whose name contains `<name part>` (e.g. `see_ge`,
  `refresh_cache`), each line with the line of the function it was inlined into ("via").
- **Same-tree comparison**: profile `out/sfmb-canon.exe` and `out/sfbb-canon.exe` with the same
  command (`bench 16 1 16`). Both search exactly the same tree, so the sample counts of each
  function compare directly (the canonical sort costs both alike). This is how the search
  work ([results.md](results.md) section 3.3) chose its targets.

## 8. Matches: `tests/match.py`

`python tests/match.py <run dir> <name> <fastchess args...>` runs fastchess (v1.8.3-alpha was
used) at Below Normal priority on Windows. The engines
inherit the priority. Output: `<name>.log` and `<name>.pgn` in the run dir. The commands used
are in [results.md](results.md).
