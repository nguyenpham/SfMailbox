# SfMailbox design

SfMailbox is Stockfish 19 (tag `sf_19`, upstream commit `edb0d9d`) with its board
representation changed from bitboards to a **mailbox**: an array of 64 squares, each holding a
piece code, plus piece lists. Everything else is Stockfish 19 unchanged: search, NNUE net and
evaluation, time management, UCI. The goal is a fair comparison of the two representations, in
speed (perft and bench) and in playing strength (matches). Results: [results.md](results.md).
Exactness tests and tools: [testing.md](testing.md).

## 1. Layout

| path | what |
|---|---|
| `src/` | the mailbox engine (Stockfish 19 `src/` with the board representation replaced) |
| `baseline/src/` | the bitboard Stockfish 19, kept for comparison. Changed only where the comparison needs it: perft without bulk counting, the `MB_CANONICAL_ORDER` sort, and the test hooks (`mbdump`, `MB_TRACE`), all of which are inactive in a normal build |
| `scripts/`, `baseline/scripts/` | upstream scripts (`net.sh` is called by the Makefile) |
| `tests/` | exactness tests, speed comparison, match runner, profiler ([testing.md](testing.md)) |
| `docs/` | this design, [testing.md](testing.md), [results.md](results.md) |

The net `nn-1a298aa575a0.nnue` (the Stockfish 19 default net, 109 MiB) is not in git: the Makefile downloads
it with `net.sh`, or copy it into `src/` and `baseline/src/` by hand.

## 2. Build

Windows, MSYS2 GCC, from Git Bash or an MSYS2 shell:

```
cd src                     # or baseline/src
PATH=/c/msys64/mingw64/bin:$PATH mingw32-make -j12 build ARCH=x86-64-avx512icl COMP=mingw OS=Windows_NT
```

Any other Stockfish `ARCH` works too. Where the compiler does not target AVX-512 VBMI2, the
SIMD parts (section 5) are left out by themselves and the plain scalar mailbox is built. Linux
and macOS builds work the usual Stockfish way (`make -j build ARCH=...`); `tests/build.sh` uses
`make` there and `mingw32-make` on Windows.

`sh tests/build.sh all` builds every variant into `out/`:

| file | what |
|---|---|
| `out/sfmb.exe` | mailbox, release (SIMD mailbox on AVX-512 VBMI2) |
| `out/sfmb-scalar.exe` | mailbox, `-DMB_NO_SIMD`: plain scalar mailbox |
| `out/sfmb-canon.exe` | mailbox, `-DMB_CANONICAL_ORDER` (exactness check) |
| `out/sfmb-debug.exe` | mailbox, `debug=yes` (asserts, `pos_is_ok` on every move) |
| `out/sfbb.exe` | baseline Stockfish 19 (bitboards), release |
| `out/sfbb-canon.exe` | baseline, `-DMB_CANONICAL_ORDER` |

Every build starts with `make clean`. The Makefile does not rebuild objects when only
`EXTRACXXFLAGS` change, so without the clean a stale canonical object could get into a release
build. That happened once: see [testing.md](testing.md) section 5.

Bench signatures (`stockfish bench`): baseline **2497913**, mailbox **2071616**. They differ
because the move generators emit the same moves in a different order (section 4.3), and the
order changes the search tree. With `MB_CANONICAL_ORDER` both are **2331920**.

## 3. Rules of the port

1. **No bitboards of the position.** There are no piece bitboards (`byTypeBB`, `byColorBB`), no
   magic or attack bitboards, and no `LineBB` / `BetweenBB` / `RayPassBB`.
   `bitboard.h/.cpp` and `attacks.h/.cpp` are deleted from `src/`.
2. **Board = `board[65]` + piece lists**, the classic mailbox (as in the board code of
   [BanksiaBK](https://github.com/nguyenpham/BanksiaBK), `src/chess/chess.cpp`: `pieces[]`,
   piece lists, ray loops in `genRook`/`genBishop`, `beAttacked()`):
   - `Position::board` is `PieceArray` = `std::array<Piece, 65>`. Entries 0..63 are the squares
     a1..h8. Entry 64 holds the `OFFBOARD` sentinel (section 4.1).
   - Piece lists: `pieceList[PIECE_NB][16]` (the squares of each piece), `pieceCount[]` and
     `pieceIndex[64]` (the slot of the piece on a square in its list), giving O(1) add, remove
     and move.
3. **Geometry from compile-time tables** (`src/mailbox.h`, all `constexpr`):
   - `Rays[s][d]`: the squares from s in direction d, nearest first, padded with
     `RAY_END = 64`. Each row is 8 bytes, so `Rays[s]` is exactly 64 bytes.
   - `DirTo[a][b]`: the direction from a to b, or -1 (the 0x88 "delta table" idea on a
     64-square board). `LineId[a][b]`: an id of the line through a and b.
   - `KnightTo`, `KingTo` (ended by -1), `PawnAttTo[c][s]`, `StepFlags[a][b]` (knight/king step
     test), `SliderOn[pc][diag]`.
   - Directions are numbered so that `d ^ 1` is the opposite direction; `d < 4` are the rook
     directions and `d >= 4` the bishop ones.
4. **Check information as squares, not sets** (`StateInfo`):
   - `checkersCnt`, `checkerSq[2]`;
   - `blocker[c][d]`: one possible blocker per direction from king c, or `SQ_NONE`;
   - Stockfish's `pinners[]` are found on demand (only SEE needs them);
   - `checkSquares[pt]` is replaced by `gives_direct_check(pt, to)`: in the SIMD mailbox a
     64-byte table of piece-type bits per square, computed on first use per position
     (section 5.2); in the scalar mailbox a table test for knight, pawn and king and a short ray
     walk for sliders.
5. **NNUE internals** are unchanged in spirit. Stockfish's accumulator refresh compares two piece
   arrays and walks the changed squares as a 64-bit mask. That mask is an array diff, not a
   board representation, so it stays (`src/bitops.h` has the generic `popcount`/`lsb`/`pop_lsb`
   it needs). The threat and pawn-pair features (`full_threats.cpp`, `pp_3wide.cpp`) are
   computed from the mailbox (section 4.5).
6. **Exactly Stockfish's behaviour.** For every position the mailbox engine must generate the
   same move sets and give the same SEE, `gives_check`, legality, threat-feature updates and
   evaluation. Only the order of moves inside a generated list may differ. This is checked
   ([testing.md](testing.md)): with `MB_CANONICAL_ORDER` both engines search exactly the same
   tree.

## 4. The scalar mailbox

### 4.1 Rays and the OFFBOARD sentinel
`board[64]` holds `OFFBOARD` (piece code 7, not a real piece: `SliderOn[7]` is false, and no
feature or test matches it). Every ray ends in `RAY_END = 64`, so a ray walk

```cpp
const i8* r = Rays[s][d].data();
while (bd[*r] == NO_PIECE) ++r;        // Mailbox::next_occupied()
// *r == RAY_END: no piece on the ray; else bd[*r] is the first piece
```

stops at the first occupied square, or at the end of the ray, without a separate end-of-ray test.
Any **copy** of the board that such walks read must be a whole `PieceArray` (65 entries). The
helpers take `const PieceArray&`, so a 64-entry copy no longer compiles. A 64-entry copy once
gave a bug that showed only with LTO ([testing.md](testing.md) section 5).

### 4.2 Position (`position.cpp`)
- `set()`, `fen()`, key computation: the same as Stockfish, on the array.
- `do_move` / `undo_move`: `put_piece`, `remove_piece`, `move_piece` and `swap_piece` keep the board
  and piece lists. They call the threat-feature update in the same order as Stockfish (remove:
  update before the board change; put: after; move: the `from` update before, the `to` update
  after).
- **Piece locations**: nothing scans the board to find pieces. Every piece is in its piece list
  (`pieceList[pc]`, with `pieceIndex[sq]` for O(1) removal) and `pieceCount[pc]` counts them, so
  the king square is `pieceList[king][0]` and the move generator, the feature refresh and the
  material code loop over the lists. Only `set()` (FEN parsing), `pos_is_ok()` (debug) and
  `fen()` walk the 64 squares.
- **Checkers** (`compute_checkers`): attackers of the king from step tables plus the fronts of
  the 8 rays. The search's `do_move` says whether the move gives check, and the checkers are
  computed then, as in Stockfish. The short `do_move(m, st)` (perft, tools) passes
  `givesCheck = -1`: the checkers stay unknown (`StateInfo::CheckersUnknown`) and
  `checkers()` / `checker_sq()` compute them on first use, so a perft leaf never computes
  `gives_check()` or its checkers. `pos_is_ok()` checks known checkers against a recomputation.
- **Blockers** (`update_slider_blockers`, `scan_blocker`): Stockfish removes all *snipers*
  (enemy sliders aligned with the king) from the occupancy and calls a piece a blocker when it is
  the only piece between the king and a sniper. Walking one ray from the king: snipers are
  transparent, the first other piece is the candidate, and a sniper met after exactly one other
  piece makes the candidate a blocker. After a move, only the rays from the king through a
  changed square are rescanned (the scalar version). In the SIMD version the rays are
  recomputed at once, and skipped when no changed square is on a king line.
  **Lazily**: `do_move` only records the changed squares (`changedSq`, `nChanged`) and whether
  the king moved (`blockersFull`); `blockers(c)` (behind `is_blocker`, `pinners_of`, SEE,
  `mbdump`) computes `blocker[c]` on first use, incrementally from the previous state when that
  one's are known, else in full, and sets bit c of `blockersValid`. Positions whose moves are
  never generated (perft leaves, many quiescence leaves) never compute them. Two places need
  care: the e.p. test in `do_move` needs the enemy blockers of the position *before* the move,
  computed there while the board is still unchanged; `do_null_move` completes both colours
  before copying the state.
- `legal`: the same tests as Stockfish. A king move asks `attacked_by(~us, to, vacated = from)`;
  another move is legal unless it is a blocker that leaves the king's line
  (`is_blocker(us, from) && !on_line(from, to, ksq)`); castling walks the king's path.
- `pseudo_legal` for TT moves: table and ray tests replacing Stockfish's bitboard tests, including
  `between(ksq, checker)` for evasions (between including the checker, as `between_bb`).
- `gives_check`: direct check via `gives_direct_check`; discovered check via `is_blocker` and
  `on_line`; en passant through a board copy with both pawns moved; castling via the rook's
  square.
- **SEE** (`see_ge`): the same swap algorithm as Stockfish. Instead of the attackers bitboard,
  each of the 8 rays from the target keeps a cursor at its front piece. Using a slider moves the
  cursor on, so the X-ray attacker behind it appears. Knights come from a small list.
  `from`, `to` and used attackers count as removed, so the board is not copied. Among the least
  valuable attackers, the one on the lowest square is taken, as Stockfish's `lsb`. Pinned pieces
  may not take part while a pinner is still on the board, as in Stockfish; the pinners are only
  computed when a candidate attacker is a blocker.
- `upcoming_repetition` (cuckoo tables): the "path between the squares is empty" test is a
  `DirTo` + ray walk.
- `has_pawn_push` for the stalemate test in `search.cpp` (Stockfish: `pawn_single_push_bb`).

### 4.3 Move generation (`movegen.cpp`)
Pieces come from the piece lists. Targets:
- pawns: push and capture tables;
- knights and king: step tables;
- sliders: ray walks (quiet moves while the squares are empty, then a capture if the front
  piece is an enemy).

Evasions use a 64-entry target array (the squares between king and checker, plus the checker).
`generate<LEGAL>` filters like Stockfish (pinned pieces, king moves and en passant are tested
with `legal()`). The **sets** are identical to Stockfish's for every `GenType`. Only the order
differs (Stockfish walks bitboards from a1 up; here the piece lists and rays decide).

### 4.4 Move picker (`movepick.cpp`)
Stockfish scores quiet moves using `threatByLesser[pt]` bitboards (squares attacked by an enemy
piece cheaper than pt). The mailbox version fills `lesser[64]`, the lowest enemy attacker type per
square (`Position::lesser_threats`), and tests `lesser[s] < LesserLimit[pt]`. The check bonus uses
`gives_direct_check`.

### 4.5 NNUE features from the mailbox
- **Threats** (`FullThreats`): a threat feature is a (attacker, attacked piece, squares) pair.
  On every board change, Stockfish's `update_piece_threats` lists the threat features that
  appear or disappear. The mailbox version (`emit_piece_threats`) uses the 8 *fronts* of the
  square (the nearest piece in each direction):
  - sliders hitting the square;
  - the discovered pair through it: the slider and the first non-king piece beyond the square,
    skipped when both `from` and `to` of the move are on that slider's ray, as Stockfish's
    `noRaysContaining`;
  - the piece's own targets;
  - knight and pawn attacks on it.

  `append_active_indices` (a full refresh) walks the piece lists and rays. The attack tables of
  the feature encoding are built at compile time from `Mailbox::pseudo_attacks`.
- **Pawn pairs** (`PP_3Wide`, a pair = two pawns on the same or adjacent files, any distance),
  **lazily**: `do_move` only records which pawns changed (`from`, `to`, `capSq`, the mover's
  colour) and copies the two pawn lists after the move (16 bytes) into `DirtyPawnPairs`.
  `PP_3Wide::append_changed_indices` works out the removed pairs (on the board before the move:
  the lists minus the moved pawn on `to`, plus `from` and the captured pawn) and the added ones
  (around `to` after the move) when the accumulator is updated. A position whose accumulator
  is never updated (all of perft) pays almost nothing. Stockfish keeps the pawn bitboards before
  and after the move, which is just as lazy.
- **HalfKAv2_hm** (piece-square) and the accumulator code are unchanged apart from types
  (`Bitboard` became `u64` array-diff masks).

### 4.6 Syzygy (`syzygy/tbprobe.cpp`)
The probing code scans `board[]` in square order where Stockfish pops bitboards (same order,
a1 first), counts pieces with the piece counts, and uses `pseudo_attacks(KING, ...)` for the
KK index.

## 5. The SIMD mailbox (`MB_SIMD`)

A classic mailbox spends most of its time walking rays square by square. On AVX-512 VBMI2
(Ice Lake and newer, Zen 4 and newer; Stockfish's `ARCH=x86-64-avx512icl` and up), all 8 rays
from a square are read at once, **without changing the representation**: the board is still the
65-byte array, and nothing is kept between moves. It is on by default where the compiler
targets VBMI2, and off with `-DMB_NO_SIMD`. Both variants are measured in [results.md](results.md).

The trick (`Mailbox::fronts()` in `mailbox.h`):

```cpp
idx   = load(Rays[s])                         // 64 bytes: 8 rays x 8 lanes, padded with 64
g     = permutex2var_epi8(board[0..63], idx, set1(OFFBOARD))   // vpermi2b: the board along all rays
k     = test_epi8_mask(g, g)                  // one bit per occupied lane (sentinel lanes included)
first = k & ~(k - 0x0101010101010101)         // lowest set bit of every 8-lane ray
sq    = maskz_compress_epi8(first, idx)       // vpcompressb: front square of each ray, in order
pc    = maskz_compress_epi8(first, g)         // front piece of each ray
```

Every ray's last lane is the sentinel (a ray has at most 7 squares), so every byte of `k` is
non-zero. Subtracting 1 from each byte then never borrows into the next ray, and `k & ~(k - ones)`
keeps the lowest set bit per byte, i.e. the front of each ray. The 64-bit `k` is a lane mask in
ray order, not a set of squares. It exists only inside the function.

`StepIdx[s]` is a second 64-byte gather index for the non-sliders: lanes 0-7 the knight squares
around `s`, 8-9 / 10-11 the squares a white / black pawn on `s` attacks, 16-23 the king squares,
every other lane `RAY_END`.

Users of the gather:
- the threat features (section 5.1), the first scan in `see_ge`, `attackers_of` (checkers).
- **Attack tests** (`attacked_by`, `attacked_on_board`, `slider_hits_on_board`: king-move
  legality, castling, the e.p. check test), without a compress or a loop
  (`slider_attacks_simd`, `stepper_attacks_simd` in `mailbox.h`):
  - knights, pawns and king: one gather with `StepIdx[s]` and one byte compare with
    `StepAttacker[c]`, the attacking piece expected on each lane (`0xFF` = none);
  - sliders: the ray gather, `first` as above (`vacated` masked out of `k`), then a byte
    shuffle of the front pieces through a per-colour table of sliding directions (rook `0x0F`,
    bishop `0xF0`, queen `0xFF`, other pieces 0) tested against each lane's direction bit.
- **Knight, king and pawn move generation** (not for evasions): the `StepIdx` gather gives the
  contents of the 8 knight (or king) targets; the wanted lanes (empty and/or enemy) select from
  the precomputed targets `(from << 6) + StepIdx[from][lane]`, packed with `vpcompressw` and
  written with one masked store. All pawns not on the 7th rank are done at once: their squares
  (the piece list, at most 8) are byte lanes, the board is gathered at `from + 8`, `from + 16`,
  `from + 7`, `from + 9` (black: minus) with byte permutes, and each kind of move (push, double
  push, two captures) is one compress and one masked store. Promotions and en passant stay
  scalar.
- **Slider move generation**: the lanes below each ray's front, `first - ones` (again no
  borrow), are the quiet targets, and the fronts holding an enemy are the captures. The target
  lanes are packed with `vpcompressb`, widened to 16-bit moves `(from << 6) + to` and written
  with one masked store. Evasions keep the scalar loop.
- **Blockers**: per ray, `sn` = snipers (enemy sliders of the ray's kind), `ns` = other
  pieces plus the sentinel lane; `f1`/`f2` = the first and second lane of `ns`; the ray has a
  blocker (`f1`) when a sniper lies strictly between them: `sn & (f2 - f1) & ~f1`. This is
  exactly `scan_blocker()`, and `pos_is_ok()` (debug builds) checks it against the scalar scan
  on every move.
  Branch `flowers`: the blocker lanes `f1` (of the rays with a hit) become a 64-bit square
  mask, `StateInfo::blockerMask[c]`, with one AVX-512 BITALG bit shuffle (`vpshufbitqmb`,
  `lane_mask_to_squares()`), and `is_blocker()` is one bit test. The per-direction array is
  filled from the mask only when asked ([87flowers-ideas.md](87flowers-ideas.md) section 2).

### 5.1 Threat features with the SIMD mailbox

The NNUE threat features are the largest cost of `do_move` in both engines (section 4.5): with
them switched off (`-DMB_EXP_NOTHREATS`, an experiment only) perft runs about twice as fast.
`Position::update_piece_threats` and `emit_piece_threats`:
- **The board in a register.** `move_piece` and `capture_piece` load the board once into a
  vector, update the `from` square, change the vector in the register (`board_vec_set`: a
  masked byte broadcast) and update the `to` square from it. Reloading the 64-byte board right
  after the byte stores of the move cannot be store-forwarded: the load waits until the
  stores reach the cache. That alone was +25 % perft.
- **Fronts without compress** (`threat_fronts`): after the ray gather and `first`, a masked move
  keeps only the front byte of each ray and `vpsadbw` (sum of absolute differences per 8 bytes)
  turns each ray into a 64-bit lane holding its front square (64 = none) and, from the gathered
  pieces, its front piece (`OFFBOARD` = none). `vpcompressb` is slow on Zen 4/5; SAD is one
  cheap instruction. `front_lane(f, d)` (the front's distance, for the discovered-ray skip
  test) is `ctz(first >> 8d)`.
- **Entries in vector lanes.** A threat entry is a 32-bit `DirtyThreat` (`add << 31 |
  attacker << 20 | victim << 16 | victimSq << 8 | attackerSq`). The five kinds (discovered
  threats through `s`, sliders hitting the piece, the piece as a slider, the piece as a knight
  or pawn, knights and pawns hitting the piece) are each built in all lanes at once (8 lanes
  for the fronts, 16 for the steps), selected by a lane mask (all mask tests are vector
  compares) and appended with `vpcompressd` to a register plus one unmasked store; the
  `DirtyThreatList` has 16 entries of room for that store (`MaxDirtyThreats + 16`).
  The list's size is read once per update and written back once: a read-modify-write per store
  made a store-forwarding chain (+7 %). No branch per threat.
- The discovered-ray skip test (Stockfish's `noRaysContaining = from | to`) is scalar and done
  once: of `from` and `to`, `s` is one; the other one, `o`, lies on the slider's ray through `s`
  if it is beyond `s` (direction `opposite(d)`) or between `s` and the slider (direction `d`,
  closer than the slider's lane). That gives a 2-bit skip mask.

The order of the entries differs from Stockfish's. The accumulator update is a sum, so it does
not matter, and the canonical bench (which evaluates every node) checks it.

### 5.2 Search-side SIMD (after the perft work)

Chosen by profiling the two canonical builds, which search the same tree
([testing.md](testing.md) section 7). All of it is exact (canonical bench, `mbdump` SEE and
`gives_check` diffs, debug asserts) and only in the SIMD build; the scalar mailbox is unchanged.
- **SEE** (`see_ge`): one ray gather and one `StepIdx` gather, then only 64-bit lane masks (one
  bit per ray lane, as in `fronts()`): `k` the occupied lanes (`from` and used attackers taken
  out), `first` the front of each ray, `canAtt` the lanes whose piece would attack `to` from
  there (a slider along that ray, or on lane 0 a king or a pawn of the right colour), and the
  attackers `att = first & canAtt`, recomputed after each capture, which shows the X-ray
  attacker. The least valuable attacker comes from per-type lane masks; among equal types the
  lowest square, as Stockfish's `lsb`. The pin test (Stockfish drops `blockers_for_king(stm)`
  from the attackers while a pinner of the other side is still on the board) is run for the
  chosen attacker only: if pinned, it is dropped for that turn and the next cheapest is taken,
  which picks the same piece. The old version ran it for every candidate.
- **Check squares** (`gives_direct_check`, used by `gives_check` for every move searched and by
  the move picker): `check_squares_simd` (mailbox.h) builds Stockfish's check squares as
  `StateInfo::checkSq[64]`, one byte of piece-type bits per square, on first use per position
  (`checkSqValid`, reset by `do_move` and `do_null_move`). The ray gather from the enemy king
  marks every lane up to and including each ray's front with the ray's slider bits; one more
  byte permute through `RayLaneOf[ksq]` (the lane of each square in `Rays[ksq]`, `0x40` =
  none, which picks a zero table: `vpermi2b` reads only index bits 0-6, so `0x80` would read
  lane 0, a bug caught by the canonical bench) maps lanes back to squares; knight and pawn
  bits come from the constant `StepCheck[c][ksq]`. A test is then one byte load.
- **Threats by lesser pieces** (`lesser_threats`, the move picker's quiet scores): the 64
  entries stay in one register. Each rook and bishop: the ray gather, its own directions'
  lanes up to each front set to its type, mapped to squares by the `RayLaneOf` permute and
  `min`'ed in; knights and pawns: a `min` with the constant `StepLesser` vector of their square.
- **NNUE feature lists**:
  - full refresh, threats (`FullThreats::append_active_indices`): per piece one gather
    (`StepIdx` for pawns and knights, the rays for sliders) and the threatened targets as a
    lane mask (attacked lanes holding a piece type the attacker threatens); only the index
    making is per threat;
  - full refresh, pawn pairs (`PP_3Wide::append_active_indices`): the up to 16 pawns as byte
    lanes; per pawn one compare gives its partners;
  - pawn-pair diff (`for_each_changed_pair`, every incremental update): the pawns after the
    move as 16 byte lanes, each scan one file compare; the same pairs in the same order.
- **Capture generation** (`generate<CAPTURES>`, sliders and steppers): a bit loop over the
  target lanes, reading the squares from `Rays` / `StepIdx`, instead of the compress and masked
  store used for quiet moves (a capture list per piece has 0-2 entries as a rule).

## 6. What differs from Stockfish's behaviour

Nothing that changes a result. The only visible difference is the order of moves inside
generated lists, which gives different (equally valid) search trees and bench signatures; the
equal-nodes match measures its effect on strength: none detectable ([results.md](results.md)).

## 7. History

The steps, with the commit and the speed gain of each, are in [results.md](results.md) section 3; the
full detail is in the git log.
