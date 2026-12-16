# Attack tables ("who attacks whom"), branch `attack-tables`

An experiment on top of the SIMD mailbox: keep a table of which pieces attack every square,
update it on the fly and lazily, and answer the search's attack questions from it instead of
walking or gathering rays. This file is the design, how it is tested, and what it gave.
Results: section 7.

> **Outcome (corrected 2026-12-13): the attack table does not make the search faster.** On the
> same search tree as `main` the branch runs at **0.988 of main** (the table costs about 2 %, the
> blocker flags give about +1 %). The gains first reported here (up to 1.075) were wrong: from
> step 2 on, the evasions generated from the table came out in another order, the release build
> searched another tree (bench 2,299,667 nodes instead of main's 1,900,798), and cycles per node
> of two different trees do not compare. A 10+0.1 match of that build gave **−16.5 ± 7.0 Elo**
> against Stockfish 19 (main: −6.3 ± 7.0). Section 7.0 has the corrected measurements; the
> table evasions are now off by default (`MB_ATT_EVASIONS` turns them on). The branch is kept as
> a documented negative result and is not merged.

> **Follow-up 2026-12-16 (branch `atk-transposed`, section 11):** two more ideas tried: the
> transposed table (one 64-bit attack set per piece slot) and a lazy table per colour (the
> search only asks about the side not to move). Both exact; both 1.017-1.019 of main on the
> same tree, within the code-layout noise (about +-1.5 %). The table's whole cost and its whole
> saving are each about 1.5 % of the bench, so no layout of it can give much more.

Contents:

1. Idea and goal
2. Data structure
3. Updating it lazily
4. The SIMD code (AVX-512 VBMI2)
5. Who uses it
6. Blocker flags (found on the way)
7. Results
8. Testing
9. Build switches
10. Steps
11. Follow-up: transposed table, lazy per colour (2026-12-16)

---

## 1. Idea and goal

The search and the NNUE ask the same questions all the time: is this square attacked, by
whom, by which cheapest piece, what checks the king. The mailbox answers each question by
looking at the board again: a ray gather for sliders, step tables for the others (design.md
section 5). An attack table keeps the answers: one entry per square listing every piece that
attacks it. A question then becomes a load of one 16-bit word.

The classic cost of an attack table is updating it on every move. Two things keep that cost
down here:

* **Lazy**: nothing is done in `do_move`. A position computes its table the first time a
  question needs it. Positions that are never asked anything (perft leaves, most quiescence
  leaves) pay nothing.
* **Incremental**: a table is built from the table of an earlier position (at most
  `MaxAttDepth` = 4 moves back), by redoing only the pieces whose attacks may have changed.

The rules of the port still hold: no bitboards of the position. The table is a per-square
array (the attack table of classic mailbox programs). 64-bit masks over the square lanes of a
vector appear only inside the SIMD code, as predicates in registers (section 4).

## 2. Data structure

### 2.1 Slots

Every piece of a colour has a **slot**, 0..15 (a colour has at most 16 pieces; `set()` refuses
a FEN with more). A piece keeps its slot while it moves; a promoted pawn keeps the pawn's slot;
king and rook keep theirs when castling; a captured piece's slot is free until `undo_move` puts
it back in **the same slot** (`StateInfo::capturedSlot`). Keeping slots exact through do and
undo is what lets a table of an earlier position stay valid.

Position members:

| member | what | changes when |
|---|---|---|
| `slotOf[64]` | the slot of the piece on each square (stale on empty squares) | every move: one byte copy `slotOf[to] = slotOf[from]` |
| `slotPc[2][16]` | the piece in each used slot | a piece is put on the board |
| `slotUsed[2]` | the used slots per colour | a piece is put or removed |
| `posId` | an id, new at every `set()` | `set()` |

The square of a slot and the slots of a piece type are not stored: they are found when needed
by vector compares (`slot_squares`, `slots(c, pt)`, `slider_slots(c)`; section 4.3). A first
version stored them (`slotSq[2][16]`, `typeSlots[2][8]`). Those stores have addresses that
depend on a load of `slotOf`, and they made perft 4-7 % slower, while the lookups are cheap
where the table is used.

### 2.2 The table

```cpp
struct StateInfo {
    ...
    u8  attValid;          // the table below is computed
    u8  capturedSlot;      // the slot of capturedPiece (for undo_move)
    u16 attAlive[2];       // slotUsed when the table was made
    u64 attOwner;          // posId of the Position that made it
    alignas(64) u16 att[2][64];   // att[c][s] bit i: the piece in slot i of colour c attacks s
};
```

256 bytes, exactly 4 AVX-512 registers (colour x squares 0-31 / 32-63 as 16-bit lanes).
"Attacks" means Stockfish's attacks: pawns attack their two capture squares, sliders every
square up to and including the first occupied one on each ray, kings and knights their step
squares.

`attOwner` matters because a StateInfo can be copied from another Position: a search thread's
`rootState` is a copy of the game's last state, whose slots were numbered by another Position
object. A table is used only by the Position that made it (and `thread.cpp` clears `attValid`
of the copied root state).

## 3. Updating it lazily

`Position::attacks(c)` returns `st->att[c]`, computing the table first when `attValid` is 0
(`do_move` sets it to 0; `do_null_move` copies the state, table included: the board is the
same).

`compute_attacks()`:

1. Walk back through `previous` to the nearest state that has a table of this Position, at
   most `MaxAttDepth` moves, collecting the squares those moves changed
   (`StateInfo::changedSq`, already kept for the lazy blockers: from, to, the e.p. square, the
   castling rook squares). If there is none, compute in full: every piece is "dirty".
2. The dirty slots, per colour:
   * slots in use now but not then, or then but not now (`attAlive ^ slotUsed`: captures);
   * the piece now standing on any changed square (it moved, was promoted, castled);
   * every slider (bishop, rook, queen) that attacked a changed square in the old table: its
     ray was opened or cut there.
3. Copy the old table with the dirty slots' bits cleared, and add the attacks of the dirty
   slots that are in use, on the current board.

Why that is enough: a stepper's attacks change only when it moves. A slider's attacks change
only when a square on its attacks changes. In a chain of moves, the first such change happens
while its attacks are still those of the old table, so the changed square is in the old table's
entry and the slider is redone (with the current board, which covers every later change too).

Statistics (`-DMB_ATT_STATS`, bench 16 1 13, 1.9 M nodes): tables were computed at 510 k
nodes (27 %), 18 k in full, the rest from 1 / 2 / 3 / 4 moves back: 350 k / 110 k / 22 k /
10 k, with 2.2 pieces redone on average.

## 4. The SIMD code (AVX-512 VBMI2)

### 4.1 The attacks of one piece (`Mailbox::piece_attack_mask`)

A 64-bit mask of the squares the piece attacks, made branch-free:

* steppers: one compare of a constant 64-byte vector (`StepLesser[kind][s]`: the pawn, knight
  and king step squares; kind 4 is "none", for sliders);
* sliders: the ray gather of `fronts()` (one `vpermi2b` of the board through `Rays[s]`), the
  front of each ray `first = k & ~(k - 0x01..01)`, every lane up to and including the front
  `first | (first - 0x01..01)` of the piece's own directions (`AttDirs[pc]`, 0 for steppers),
  then one more `vpermi2b` through `RayLaneOf[s]` maps ray lanes back to square lanes.

### 4.2 Updating the table (`Position::attacks_from`)

The old table is loaded into 4 registers and the dirty bits cleared (`vpandq` with the
broadcast keep mask). For every dirty slot in use, its mask `m` is added to the two halves
with one masked add each (`vpaddw` masked by `m` and `m >> 32`, adding the slot's bit, known to
be clear: an add is an OR here). The 4 registers are stored once.

### 4.3 Slot lookups

* `slot_square_mask(bv, slotOf, c, sl)`: the squares of colour c whose slot is in `sl`: one
  `vpermb` of the 16 slot bits (expanded to bytes by `vpmovm2b`) through `slotOf`, masked by
  the squares holding a piece of colour c (two tests of the board vector).
* `slots(c, pt)`: one 16-byte compare of `slotPc[c]` with the piece code;
  `slider_slots(c)`: two compares of the piece types.

## 5. Who uses it

| question | before | with the table |
|---|---|---|
| checkers (`compute_checkers`) | the attackers scan (2 gathers) | `att[them][ksq]`, slots to squares |
| king move legal (`attacked_by(c, s, vacated)`) | 2 gathers | `att[c][s]`, plus: no slider attacking the king from the opposite side of `s` |
| castling path (`attacked_by(c, s)`) | 2 gathers per square | one word per square |
| threats by lesser pieces (move picker) | a gather per rook and bishop, a min per knight and pawn | 4 lane tests (rook, bishop, knight, pawn) over the table |
| SEE (`see_ge`), when the table is there | 2 gathers before the early exit | no enemy attacker of `to` and no enemy X-ray behind `from`: true at once |
| evasions of knights, bishops, rooks, queens | a ray walk for every piece | for each target square (the checker, the squares between), the pieces attacking it |

`pos_is_ok` keeps using the ray scans (`attacked_on_board`, `attackers_of`), so the debug
checks compare the table against an independent method.

Uses that were tried and are **not** on (exact, but not faster; switches in section 9, numbers in
section 7.3):

* SEE computing the table when the position has none (`MB_ATT_SEE_FORCE`), so the shortcut
  applies at every SEE: the extra tables (mostly quiescence nodes) cost more than the SEE saves.
* Quiet moves of knights, bishops, rooks, queens and king from the table (`MB_ATT_QUIETS`): a
  piece's targets are the empty squares with its slot bit (two 16-bit lane tests), packed with
  one compress. The quiet stage computes the table anyway (threats by lesser pieces), but the
  ray-gather generator is already as cheap.
* Captures from the table (`MB_ATT_CAPTURES`, the same with the enemy squares as targets).

## 6. Blocker flags (found on the way)

Profiling the table builds showed that about 40 % of the samples in `legal` and `gives_check`,
and a good part of SEE's pin test, were in `is_blocker(c, s)`: the king square from the piece
list, then `DirTo[ksq][s]`, then `blocker[c][d]`, three dependent loads. Two changes, which do
not depend on the attack table:

* `StateInfo::blockerAt[64]`: bit c set on the squares of `blocker[c][]`, valid with
  `blockersValid`. `is_blocker` is one byte load. The flags are made whenever a colour's
  blockers are made: copied from the previous state with one `vpternlogd` when no changed
  square is on a king line, else rebuilt.
* `update_slider_blockers` (SIMD): the blocker squares were packed with `vpcompressb`, which is
  slow on Zen 4/5, and written one by one. Now the selected lanes give the squares by
  `vpsadbw` (one square per ray, as in `threat_fronts`) and one `vpmovqb` narrows them to the
  8 bytes of `blocker[c]`, with `SQ_NONE` blended in for rays without a blocker. The flags come
  from the same lanes, mapped to squares by one `RayLaneOf` permute.

`pos_is_ok` checks the flags against the blocker list.

## 7. Results

### 7.0 Corrected measurements (same tree)

**The mistake.** Bench speed is CPU cycles per node. That compares two builds only when they
search the same tree, which `verify.py` checks for the canonical builds but nothing checked for
the release builds. Step 2 generated the evasions of knights, bishops, rooks and queens from the
table, ordered by target square (the checker first, then outward from the king), where `main`
keeps Stockfish's order (knights, bishops, rooks, queens, each piece's moves together). Quiet
evasions with equal history scores keep the generation order, so the release tree changed:

| build | bench nodes (`bench 16 1 13`) |
|---|---|
| main, step 1 (`ca5a9f2`), step 5 with `MB_ATT_EVASIONS` off, `-DMB_NO_ATT` | 1,900,798 |
| steps 2-5 with the table evasions | 2,299,667 |
| SF19 (another generation order again) | 2,497,913 |

The larger tree happened to have cheaper nodes on average, which read as a speed gain. Pinned
(`BENCH_AFFINITY=0x30`), 20 rounds, with the DTZ50 job paused (medians within 4 % of the best
runs):

| build (same tree as main) | per-round median vs main |
|---|---|
| main | 1.000 |
| this branch, table compiled out (`-DMB_NO_ATT`): blocker flags only | 1.009 |
| this branch, table on, table evasions off (the default now) | 0.988 |
| (step 5 as reported before, other tree: 1.074 per node, but 2.30 M nodes: 0.93 per bench) | |

**10+0.1 match** of step 5 (`9950b33`, table evasions on) against Stockfish 19, 2,000 games,
the same settings as in results.md §4.2: W 499 / L 594 / D 907, pentanomial
`[2, 256, 577, 165, 0]`, **−16.5 ± 7.0 Elo** (main `0106a23`: −6.3 ± 7.0). No speed gain, and
an evasion order that tries the queen's interpositions before the knight's, fit that result.

**Lesson (also in docs/testing.md):** before comparing bench speeds, check that the builds
print the same bench node count; if they do not, compare the canonical builds or remove the
change in order first.

The sections below were written before the mistake was found: their release-build numbers
from step 2 on are per node of a different tree and do not show the speed.

All on the Ryzen 9 9950X3D, AVX-512 build (`ARCH=x86-64-avx512icl`), while other jobs ran on
the PC. "main" is the SfMailbox `main` branch (`969145d`), "SF19" the bitboard baseline.
Bench: `bench 16 1 13`, CPU cycles per node; speeds are medians of the per-round ratios
(`tests/bench_rr.py`, section 8). Pinned = `BENCH_AFFINITY=0x30` (one core of the V-cache CCD).

### 7.1 Search (bench)

| build | vs main (pinned, 20 rounds) | vs SF19 (unpinned, 30 rounds) | vs SF19 (pinned, 20 rounds) |
|---|---|---|---|
| main | 1.000 | 0.829 | 0.824 |
| this branch, table off (`-DMB_NO_ATT`: blocker flags only, slots still kept) | 1.026 | | |
| **this branch (step 5)** | **1.075** | **0.879** | **0.859** |

So the attack table gives about +5 % in the search on its own, and the blocker work about
+2.5 %; together the SIMD mailbox goes from 0.82-0.83 to 0.86-0.88 of Stockfish 19's bench
speed. Unpinned 8-10-round runs during the work gave 1.03-1.08 of main.

Scalar mailbox (`-DMB_NO_SIMD`), 8 rounds: step 5 1.028 of main's scalar build (after the
scalar slot lookups of step 5; before them the table made the scalar build 8 % slower).

### 7.2 Perft

Pinned, 6 rounds, Kiwipete perft 5 + start position perft 6 (`tests/perft_rr.py`):

| build | cycles/node (median) | vs SF19 |
|---|---|---|
| SF19 | 191.1 | 1.000 |
| main | 188.8 | 1.012 |
| this branch | 194.1 | 0.984 |

Perft almost never needs a table, so it only pays for keeping the slots (about 3 %). A table at
every perft node (`-DMB_ATT_FORCE`) costs about 130 cycles per node in this test, an upper
bound: there the parent's table was always just written, and the scalar loads of its entries
cannot be forwarded from the 64-byte stores.

### 7.3 Experiments (bench, 12 rounds, vs step 4)

| variant | median vs step 4 |
|---|---|
| `MB_ATT_SEE_FORCE` | 0.995 |
| `MB_ATT_QUIETS` | 0.989 |
| both | 0.938 |
| `MB_ATT_DEPTH` 2 / 8 instead of 4 (pinned, 16 rounds) | 1.002 / 1.008 (noise) |

### 7.4 Where the table's time goes

`bench 16 1 13`: tables are made at 27 % of the nodes (510 k of 1.9 M), from the parent at
350 k, from 2-4 moves back at 142 k, in full at 18 k; 2.2 pieces are redone per incremental
table. Making them is about 1.8 % of the bench time (`compute_attacks` + `attacks_from`). A
cheaper update from the parent (one gather per changed square, shared by the sliders through
it) was considered and not done: with about one slider redone per table, sharing the gather
saves little.

## 8. Testing

* `python tests/verify.py` must pass, as for every change: the canonical bench equal to
  Stockfish 19's tree (2331920), the perft suite, the debug build's asserts, and the scalar
  build. The table answers must be exact: any difference changes the canonical tree.
* `pos_is_ok` (debug builds, after every move) checks the slots against the board
  (`slotOf`, `slotPc`, `slotUsed`) and, when the state has a table, compares it with
  `reference_attacks()`, a table built the slow and obvious way (every piece against every
  square with `piece_attacks`). For one position in four (chosen by the key) it also computes
  the table lazily on the spot, so the incremental path is tested from ancestors 1 to 4 moves
  back, not only from the parent.
* Speed: `tests/bench_rr.py` (search) and the new `tests/perft_rr.py` (perft: Kiwipete perft
  5 + start position perft 6, CPU cycles per node, a fresh process per run).

## 9. Build switches

| switch | effect |
|---|---|
| `-DMB_NO_ATT` | the table is never used (the slots are still kept): the old answers, for A/B tests in the same tree |
| `-DMB_ATT_DEPTH=n` | how many moves back an incremental update may start (default 4) |
| `-DMB_ATT_STATS` | prints at exit how often tables were computed, in full or from how far back |
| `-DMB_ATT_FORCE` | perft computes a table at every node (to time the update) |
| `-DMB_ATT_SEE_FORCE` | experiment: SEE computes the table when it is missing |
| `-DMB_ATT_QUIETS` | experiment: quiet piece moves from the table (SIMD build) |
| `-DMB_ATT_CAPTURES` | experiment: piece captures from the table (SIMD build) |
| `-DMB_ATT_U16` | branch `atk-transposed`: the per-square table (`att[2][64]`, section 2.2) instead of the transposed one (section 11) |
| `-DMB_ATT_EVASIONS` | evasions of N, B, R, Q from the table (on in steps 2-5; changes the move order, so the release tree; off by default since the correction) |

## 10. Steps

Branch `attack-tables`, each step exact (`verify.py` passed):

| commit | step | bench vs main |
|---|---|---|
| `ca5a9f2` | 1: the lazy table with slots; checkers, king-move and castling legality, lesser threats | 0.99 |
| `d3af362` | 2: lean slots (only `slotOf` moves); SEE shortcut; evasions from the table | 1.02-1.05 |
| `5e45ab8` | 3: blocker flags | 1.06-1.07 |
| `3849059` | 4: blockers without `vpcompressb`; experiments behind switches | 1.07-1.08 |
| `9950b33` | 5: scalar slot lookups through the piece lists | (scalar 0.92 -> 1.03) |

## 11. Follow-up: transposed table, lazy per colour (2026-12-16)

Branch `atk-transposed` (from `attack-tables` `efa099f`). Two suggestions sent to the owner:

1. **Transpose the table**: one attack set per piece instead of one attacker set per square,
   `alignas(64) u64 atk[2][16]` (`atk[c][i]`: the squares attacked by the piece in slot i of
   colour c). Same 256 bytes. A moved piece rewrites one entry; the sliders to redo are those
   whose set contains a changed square (one `vptestmq` per half of a colour against the
   changed squares); "who attacks s" is the same test with bit s, and gives exactly the old
   `att[c][s]`.
2. **Keep the per-square form, both colours in one u32 per square**, so adding or removing a
   piece's attacks is 2-4 masked vector ops instead of a loop over squares.

and, for either, **update lazily, keeping only the side to move's attacks current in QS**.

### 11.1 What was built

* **Step A (`7bc83e8`), lazy per colour.** `attValid` became one bit per colour and
  `compute_attacks(c)` makes only colour c, from the nearest earlier state that has colour c.
  Every question the search asks is about the side *not* to move (checkers, king-move
  legality, threats by lesser pieces for the move picker, the SEE shortcut), so a position
  now makes one colour's table, and the ancestor is usually two plies back (the parent made
  the other colour). This is hgm's "keep only one side current", generalised: nothing is kept
  current, each colour is made when asked.
* **Step B (`889d769`), the transposed table** (default on this branch; `-DMB_ATT_U16` gives step A's
  per-square form for A/B tests in the same tree). `StateInfo::atk[2][16]`, unused slots 0.
  * Dirty slots: slots that appeared or disappeared, the slots of the pieces of c now on a
    changed square, and `sets_meeting(old atk[c], changed squares) & sliders`: two
    `vptestmq` against the broadcast set of changed squares.
  * Update: the colour's 2 registers are loaded from the ancestor, each dirty slot's lane is
    replaced by a masked broadcast of its new set (`piece_attack_mask`, as before), unused
    lanes zeroed (`vmovdqa64` zero-masked by `slotUsed`), 2 stores.
  * `attackers_mask(c, s)`: `sets_meeting(atk[c], 1 << s)`, two `vptestmq` + `kshift/kor`
    (in place of one 16-bit load).
  * Threats by lesser pieces: per type the OR of its slots' sets (`_mm512_mask_reduce_or_epi64`
    per half), then one masked byte move of the type into the 64 square lanes.
  * Scalar build: the same with loops. `pos_is_ok` compares with `reference_attacks` (now per
    slot).
  * The table move experiments (`MB_ATT_QUIETS`, `MB_ATT_CAPTURES`) need the per-square form
    and are compiled only with `-DMB_ATT_U16`. `MB_ATT_EVASIONS` works with both.
* **Idea 2 was not built separately.** Its mechanism, adding a piece's attacks with masked
  vector ops from its attack set, is what `attacks_from` already did (section 4.2: one masked
  `vpaddw` per half per dirty piece, the clearing one `vpandq` for all dirty pieces). Packing
  both colours into one u32 per square works against the lazy-per-colour scheme, which makes
  one colour only; and the eager both-colour table is the `efa099f` row below.

All builds pass `verify.py` (canonical bench 2331920, perft suite, debug asserts including the
table check, scalar build), and the release builds search the same tree as main
(1,900,798 nodes for `bench 16 1 13`).

### 11.2 Speed (bench)

Pinned (`BENCH_AFFINITY=0x30`; the NhatMinh gen kept off logical CPUs 4-7 meanwhile), 20
rounds, `tests/bench_rr.py`, per-round median vs main (`0ac5c3c`):

| build | run 1 | run 2 | run 3 |
|---|---|---|---|
| main | 1.000 | 1.000 | 1.000 |
| `attack-tables` `efa099f` (both colours, per square) | 1.014 | 1.014 | |
| step A: lazy per colour, per square (`-DMB_ATT_U16`) | 1.020 | 1.019 | 1.019 |
| step B: lazy per colour, transposed | | 1.017 | 1.017 |
| step B, `MB_ATT_SEE_FORCE` (SEE makes the table when missing) | | | 1.017 |
| step B, `MB_ATT_DEPTH=8` | | | 1.002 |

Reading:

* `efa099f` measured 0.988 of main on 2026-12-13 and 1.014 today: the same pair, other
  conditions. `MB_ATT_DEPTH=8` changes almost nothing that runs (below) and moved by 1.5 %.
  So differences up to about 1.5 % between these builds are code placement and load, not the
  ideas. All of them are **about 1.01-1.02 of main**, i.e. 0.86-0.87 of SF19's bench speed.
* Laziness per colour helps a little (A vs `efa099f`, +0.5 %), the transposed form does not
  (B vs A, -0.2 %: a lookup is two vector tests instead of one load, the update is one
  broadcast instead of two masked adds, the dirty test is two tests instead of a load per
  changed square: about even).

Table statistics (`-DMB_ATT_STATS`, step B, `bench 16 1 13`, 1.9 M nodes): 510 k one-colour
tables (the old scheme made 510 k two-colour tables), 450 k incremental, almost all from two
plies back (383 k) or four (68 k), 60 k in full (the colour asked was last made more than
`MaxAttDepth` = 4 plies back); 1.63 pieces redone per incremental table. With depth 8: 39 k in
full.

### 11.3 Why no layout of the table can give much

Sampled profile, `bench 16 1 16` (about 5,500 engine samples each, so +-0.3 % on these lines):

| function | main | step B |
|---|---|---|
| `compute_attacks` + `attacks_from` (the table) | - | 1.4 % |
| `legal` | 2.7 % | 2.1 % |
| `gives_check` | 2.5 % | 1.5 % (the blocker flags, section 6, not the table) |
| `compute_checkers` | 0.7 % | (inlined, small) |
| `lesser_threats` | 0.45 % | (inlined into the move picker) |
| `update_piece_threats` (NNUE threat features in `do_move`) | 4.5 % | 4.0 % |

Everything the table answers costs main about 4 % of the bench; making the table costs about
1.4 %. Whatever its layout, the table can at best take part of those 4 % away, and it does:
the net is the +1-2 % above. A 2 % speed difference is worth about 1-2 Elo at 10+0.1, below
what a 2,000-game match can show (+-7). **No match was run.** The -16.5 Elo of the
`attack-tables` match came from the reordered evasions (another tree, section 7.0), not from
the table's cost; main is at -6.3.

**The NNUE threat features from the table** (the suggestion: "what attacks what" becomes
`atk[c][i] & their pieces`): `update_piece_threats` runs in every `do_move` (4-4.5 %, about
110 cycles per node), and would need both colours' tables at every node, not at 27 % of them.
A table of both colours at every node costs about 130 cycles per node (section 7.2,
`MB_ATT_FORCE`, measured on perft, where it is the cheapest case: always from the parent), more
than the whole of `update_piece_threats`. Not built.

### 11.4 Conclusion

Exact and slightly faster than main (1.01-1.02, inside the noise of the method), but not a
step that changes the result against Stockfish 19. The branch stays a documented experiment
and is not merged; main is unchanged.
