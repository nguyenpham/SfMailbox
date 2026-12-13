# Hybrid: Stockfish's bitboard tables on the SIMD mailbox (branch `hybrid`)

The owner's question (2026-12-13): with AVX-512 the whole board fits in registers, so the
mailbox could work like bitboards: precompute tables and use bit operations instead of scanning
squares, copying most of what bitboard engines do.

This branch does that on purpose, and so it is **not the mailbox result**: it breaks rule 1 of
[design.md](design.md) (no LineBB / BetweenBB / magic tables). Its job is to measure how much of
the speed gap to Stockfish 19 comes from the bitboard tables alone. The strict mailbox work goes
on in `main` (and `attack-tables`, a negative result: [attack-tables.md](attack-tables.md)).

Contents:

1. What stays a mailbox, what is bitboard
2. The pieces
3. Measuring
4. Results by step
5. Build switches

---

## 1. What stays a mailbox, what is bitboard

* **The position keeps no bitboards.** Its board is still the 65-byte mailbox (`board[64]` =
  OFFBOARD sentinel), with the piece lists; `do_move` / `undo_move` are unchanged.
* **Sets of squares are made on the fly** from the board register: in the AVX-512 build the 64
  board bytes are one zmm, and one compare gives a 64-bit set:
  `occupied = vptestmb(v, v)`, `black = vptestmb(v, 8)`, `knights = vpcmpeqb(v & 7, KNIGHT)`.
  `Hybrid::View` (src/hybrid.h) makes the occupancy, both colours and the six piece types,
  about ten instructions, when a function needs them.
* **Stockfish's tables** are used on those sets (src/hybrid.cpp, made at start-up):
  `PseudoAtt`, `PawnAtt`, `LineBB`, `BetweenBB` and the PEXT-indexed slider tables (Zen 4/5 run
  PEXT in one cycle).

## 2. The pieces

| step | where | what |
|---|---|---|
| H1 | `see_ge` | Stockfish's SEE line for line on a `View`; Stockfish's blockers and pinners of a king made with bitboards only when the exchange needs them (at most once per colour per call) |
| H1 | `attacked_by`, `attackers_of` | `View::attacked` / `View::attackers_to` (castling, king moves in `legal`, the checkers) |
| H2 | move generation | Stockfish 19's generator (`Hy::generate_all` in src/movegen.cpp): pawn pushes and captures by shifts, piece moves from the tables, the moves written with Stockfish's AVX-512 "splat" stores |
| H3 | `is_blocker` | `StateInfo::blockerBB[c]`, the mailbox's lazily made blocker list of king c as one set (made with it), so `is_blocker` (in `legal`, `gives_check`) is one bit test |

## 3. Measuring

All speeds are on the **same tree**: the canonical builds (`-DMB_CANONICAL_ORDER`, every move
list sorted), which search exactly Stockfish 19's tree (bench 2,331,920 nodes) whatever order
a generator produces. (The release builds differ in move order: the hybrid generator gives
Stockfish's order, not the mailbox's, so their release trees differ and cycles per node of the
release builds do not compare; see [testing.md](testing.md) §4.1 "Same tree first".)

`tests/bench_rr.py`, `bench 16 1 13`, pinned to CPUs 4-5 (`BENCH_AFFINITY=0x30`), 16 rounds,
the other jobs of the PC paused where possible. "main" = this branch with `-DMB_NO_HYBRID`
(the code of `main`), SF19 = `out/sfbb-canon.exe`.

## 4. Results by step

| build (canonical) | speed vs main |
|---|---|
| main (`-DMB_NO_HYBRID`) | 1.000 |
| H1: SEE, attacked_by, attackers_of | 0.998 |
| H2: + move generation | **1.047** |
| H3: + blocker set | 1.043 (best runs 1.066; neutral within the noise) |
| SF19 | 1.107-1.115 |

**Release builds.** The hybrid generator produces Stockfish's move order, so the hybrid's
release build searches **exactly Stockfish 19's release tree** (bench 2,497,913 nodes; `main`
searches another, 1,900,798). Release against SF19, pinned, 16 rounds: **0.950** (best runs
0.930). `main` is 0.82-0.83 of SF19 per node (on its own tree).

**Where the rest is** (H3 against SF19, canonical, 3 + 3 profiles of `bench 16 1 16`, samples in
the engine 13,064 against 11,995 before H3): no single large item is left. `legal` and
`gives_check` (about +1.5 % each), SEE (+1 %), `do_move` with the threat-feature updates
(+2 %), each made of several small costs (the `View`, the lazy blockers and check squares).

H1 alone gave nothing: SEE was about 1.5 % of the gap (speed-analysis.md §3) and the `View`
costs part of that back. Move generation was the largest item and closes almost half of the gap.

## 5. Build switches

| switch | effect |
|---|---|
| (default, SIMD build) | `MB_HYBRID` on |
| `-DMB_NO_HYBRID` | the plain SIMD mailbox of `main` |
| `-DMB_NO_SIMD` | the scalar mailbox (no hybrid: it needs the board register) |

## 6. Match result (2026-12-14)

10+0.1, 1 thread, Hash 16 MB, UHO_4060_v4, `timemargin=100`, 2,000 games against SF19 (the same
command as results.md §4.2):

| build | bench speed vs SF19 (same tree) | W / L / D | pentanomial | Elo vs SF19 | nElo |
|---|---|---|---|---|---|
| main 0106a23 (strict mailbox, for comparison) | 0.85 (other tree) | 527 / 563 / 910 | `[0, 230, 577, 192, 1]` | −6.3 ± 7.0 | −13.6 ± 15.2 |
| sqorder 57f3b93 (strict mailbox, SF19's tree) | 0.916 | 502 / 561 / 937 | `[1, 242, 572, 185, 0]` | −10.3 ± 7.1 | −22.2 ± 15.2 |
| **hybrid H3 8795fe9** | 0.938 | 491 / 547 / 962 | `[0, 231, 596, 171, 2]` | **−9.7 ± 6.9** | −21.6 ± 15.2 |

All three are within one error bar of each other. The hybrid is a hybrid (it uses Stockfish's bitboard
tables), so it is reported here and not as the mailbox result; it is not merged.
