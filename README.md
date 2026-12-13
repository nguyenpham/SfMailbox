# SfMailbox

**Stockfish 19 with a mailbox board instead of bitboards**, to compare the two board representations on
the same engine.

- `src/` is Stockfish 19 (`sf_19`, `edb0d9d`) with every bitboard of the position removed:
  - the board is an array of 64 squares (plus a sentinel entry) with piece lists;
  - sliders walk rays;
  - checkers and blockers are kept as squares.

  Search, NNUE net and evaluation are untouched.
- `baseline/src/` is the original bitboard Stockfish 19, changed only so that the comparison is fair:
  perft without bulk counting, and test hooks that do nothing in a normal build.
- The port is **exact**: built with a canonical move order, both engines search the very same tree
  (identical bench node counts), and the perft suite passes. The only difference in a normal build is the
  order of moves in the generated lists.

Two mailbox variants are measured:
- the **plain scalar mailbox** (`-DMB_NO_SIMD`);
- a **SIMD mailbox** (the default on AVX-512 VBMI2): one byte permute gathers the board along all 8 rays
  from a square, so ray walks become a handful of vector instructions, while the board stays a byte array.

## Results

Details and method: [docs/results.md](docs/results.md).

| | perft speed (no bulk counting) | search speed (bench) | Elo vs Stockfish 19 at 10+0.1 |
|---|---|---|---|
| Stockfish 19, bitboards | 1.00 | 1.00 | 0 |
| **SfMailbox, SIMD mailbox** | **1.00** | **0.85** | **−6.3 ± 7.0** (2,000 games) |
| SfMailbox, scalar mailbox | 0.52 | 0.53 | −69.0 ± 7.0 (2,000 games) |

- **At equal nodes** the mailbox engine plays as well as Stockfish 19: −2.4 ± 5.7 Elo (4,000 games), as
  expected from an exact port. All its Elo loss at a time control comes from speed.
- **Perft**: the SIMD mailbox is as fast as Stockfish 19's bitboards: faster in crowded middlegames, slower
  in sparse endgames. Much of this comes from laziness: it computes check information only when it is
  used, while Stockfish computes it in every `do_move`.
- **Search**: 0.85 of Stockfish's speed. The search needs check information at almost every node, so the
  laziness saves nothing there, and move generation, `legal`, SEE and `gives_check` still cost the mailbox
  more ([docs/speed-analysis.md](docs/speed-analysis.md)).

## Build

```
cd src
make -j build ARCH=x86-64-avx512icl          # Linux, macOS: as for Stockfish
mingw32-make -j build ARCH=x86-64-avx512icl COMP=mingw OS=Windows_NT    # Windows, MSYS2 GCC
```

Any Stockfish `ARCH` works; without AVX-512 VBMI2 the scalar mailbox is built. The Makefile downloads the
net `nn-1a298aa575a0.nnue`. `sh tests/build.sh all` builds every variant into `out/` (mailbox release,
scalar, canonical, debug, and the baseline), and `python tests/verify.py` checks that they are exact.

## Documentation

- [docs/design.md](docs/design.md): the mailbox design, scalar and SIMD.
- [docs/testing.md](docs/testing.md): exactness tests and tools (`verify.py`, `mbdump`, `speed.py`,
  `bench_rr.py`, the profiler, the match runner), and one instructive bug.
- [docs/results.md](docs/results.md): speed tables, how the speed developed, match results.
- [docs/speed-analysis.md](docs/speed-analysis.md): where the time goes against Stockfish 19: how a move is
  unmade, how often check is tested, the same-tree search profile, and why perft is at par while the search
  is not.

## Authors

- **Nguyen Pham** ([nguyenpham](https://github.com/nguyenpham)): the idea, direction, review and testing.
- **Claude** (Anthropic's AI model, working in Claude Code): co-author of the code, the test tools
  and the documentation, working with Nguyen Pham.

Stockfish itself, which this project is built on, is by the Stockfish developers (see below).

## Licence

GPL v3, as Stockfish ([LICENSE](LICENSE)). Stockfish is by the Stockfish developers: see
[upstream/AUTHORS](upstream/AUTHORS) and [upstream/Copying.txt](upstream/Copying.txt).
