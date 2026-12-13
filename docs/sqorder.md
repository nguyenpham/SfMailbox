# Square-order move generator (branch `sqorder`)

Within the mailbox rule ([design.md](design.md) rule 1: no bitboards of the position, no
bitboard tables), a move generator that writes the moves in **Stockfish 19's order**, with the
mailbox's own means. Made 2026-12-13 after the hybrid branch ([hybrid.md](hybrid.md)) showed
that move generation was the largest part of the speed gap.

## 1. How it works (`Sq::` in src/movegen.cpp, `MB_SQORDER`)

The generator is Stockfish 19's (`generate_all`, pawn moves, piece moves), but every set of
squares is made in registers, never stored:

| Stockfish | here |
|---|---|
| `pieces()`, `pieces(c)`, `pieces(c, pt)` | one compare of the 64 board bytes (one zmm): `vptestmb`, `vpcmpeqb` |
| `attacks_bb<KNIGHT/KING>(s)` | the lanes of the step gather (`StepIdx`) mapped to squares by one `vpermi2b` through `StepLaneOf[k][s]` (the lane of each target square) |
| `attacks_bb<BISHOP/ROOK/QUEEN>(s, occ)` | the ray gather of `fronts()` (`Rays[s]`), every lane up to each ray's front, mapped to squares by one `vpermi2b` through `RayLaneOf[s]` |
| `between_bb(ksq, checker)` | the ray walk from the king to the checker |
| pawn shifts | the same shifts, on the pawn set made from the board |
| `splat_moves` / `splat_pawn_moves` | the same AVX-512 stores (`vpcompressb` of the square indices) |

`StepLaneOf` and `RayLaneOf` (mailbox.h) hold step and ray data (lane numbers), not sets of
squares. The pieces are taken in square order (`pop_lsb` of the set from the board) and every
piece's targets in square order, as Stockfish pops its bitboards. So the **release build searches
exactly Stockfish 19's tree** (bench 2,497,913 nodes; the piece-list generator of `main` gives
1,900,798). Release speeds of this build and of Stockfish 19 therefore compare directly, which
they never did before (see testing.md §4.1 "Same tree first").

The scalar build (`-DMB_NO_SIMD`) keeps the piece-list generator; `-DMB_NO_SQORDER` gives it back
in the SIMD build.

## 2. Results

Pinned (`BENCH_AFFINITY=0x30`), 16 rounds, the DTZ50 job paused, `bench 16 1 13`.

Release builds, **one tree** (Stockfish 19's):

| build | vs SF19 |
|---|---|
| SF19 | 1.000 |
| hybrid H3 (bitboard tables, [hybrid.md](hybrid.md)) | 0.938 |
| **this generator (strict mailbox)** | **0.916** |

Canonical builds (all sort every move list, same tree; the sort costs less for lists already in
square order, which favours this generator and the hybrid by about 1 %):

| build | vs main |
|---|---|
| main | 1.000 |
| this generator | 1.028 |
| hybrid H3 | 1.048 |
| SF19 | 1.105 |

Exact: `verify.py` passed (canonical bench 2,331,920, perft suite, debug asserts, scalar).
