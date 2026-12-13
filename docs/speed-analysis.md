# SfMailbox: where the time goes (mailbox vs bitboards)

Four questions about the mailbox engine after the search speed work (code `7ca6ec3`, bench
speed 0.85 of Stockfish 19, 10+0.1 result −6.3 ± 7.0 Elo, [results.md](results.md)). Each
section answers one, with the code and profiles behind the answer.

Contents:

1. How a move is unmade
2. How often the engine tests for check
3. Where the search loses speed against the bitboard engine (same-tree profile)
4. Why perft runs at the same speed although move generation is slower
5. Summary
6. How to reproduce

Design background: [design.md](design.md). Tools: [testing.md](testing.md).

---

## 1. How a move is unmade

`Position::undo_move()` (`src/position.cpp`) restores **only the squares the move touched**.
The board is never copied back. Every case:

| move | what `undo_move` writes |
|---|---|
| normal | `move_piece(to, from)`: 2 board bytes, the moved piece's piece-list entry and `pieceIndex` |
| capture | the same, then `put_piece(captured, to)`: 1 board byte, the captured piece appended to its list again |
| en passant | the same, with the pawn restored on the square behind `to` |
| promotion | `swap_piece(to, pawn)` turns the piece back into a pawn, then the normal path |
| castling | `do_castling<false>`: king and rook removed and put back (4 squares) |

Everything else returns through the state pointer: `st = st->previous` restores the keys,
castling rights, rule-50 counter, checkers, blockers and check squares in one step. The NNUE
accumulators are kept in their own stack and are not recomputed or undone either. This follows
Stockfish 19's `undo_move` line for line, so the two cost the same.

**A small waste, not fixed:** for a promotion, `swap_piece()` loads the whole board into a vector
register (`board_vec`). That vector is used only for the NNUE threat updates, which `undo_move`
does not do (it passes no `DirtyThreats`). Promotions are rare, so it does not matter for speed.

**Board copies elsewhere:** the only full copies of the board are the NNUE accumulator caches'
board copies (refresh), which use `PieceArray` (65 bytes, sentinel included). Making and
unmaking moves never copies the board.

---

## 2. How often the engine tests for check

### 2.1 In the search: once per move tried, cheaply

The scheme is Stockfish 19's:

1. Before each move it makes, the search calls `pos.gives_check(move)` (`src/search.cpp`, in
   both the main search and the quiescence search). It needs the answer anyway for pruning,
   extensions and reductions.
2. `gives_check()` is cheap:
   * **direct check**: one byte read, `st->checkSq[to] >> pt & 1`. The `checkSq` table (one byte
     per square, bit `pt` set when a piece of type `pt` there checks the enemy king) is built
     once per position, on the first call, with two byte permutes
     ([design.md](design.md) section 5.2);
   * **discovered check**: whether the moving piece is a blocker of the enemy king's lines and
     leaves the line. The blocker list is also computed once per position, on first use.
3. The answer is passed to `do_move()` (`src/position.cpp`):
   * not a check: it stores "0 checkers" and scans nothing;
   * a check: only then does `compute_checkers()` scan for the attackers of the king. That is
     about one move in ten or fewer.

### 2.2 In perft and other tools: never in advance

The short `do_move(m, st)` passes `givesCheck = -1` ("unknown"):
`st->checkersCnt = StateInfo::CheckersUnknown`. `checkers()` computes them the first time
something asks (`compute_checkers_if_unknown()`, `src/position.h`), for example the move
generator, to choose evasions. A perft leaf never asks, so it pays for no check test at all.

### 2.3 Legality is a separate question

"Does this move leave my own king in check" is answered by `legal()`. It does real work only for
king moves, en passant and pieces that block a line to their own king; other moves pass after a
quick test.

**Answer:** at a typical search node the check cost is one byte lookup plus the blocker test per
move tried. The full attacker scan runs only after the few moves that give check.

---

## 3. Where the search loses speed against the bitboard engine

### 3.1 Method

The two **canonical** builds (`out/sfmb-canon.exe`, `out/sfbb-canon.exe`, built with
`-DMB_CANONICAL_ORDER`) sort every generated move list, so they search **the same tree**
(bench 2,331,920 nodes in both). Their samples per function therefore compare directly.
Profiler `out/sampler.exe`, three runs of `bench 16 1 13` per engine, one thread at Below
Normal while other jobs ran on the PC (both engines alike).

### 3.2 Result

Samples in the engine: **mailbox 3,481, Stockfish 19 3,161 (+10 %)**.

| where | mailbox | SF19 (bitboards) | extra |
|---|---|---|---|
| move generation | 167 | 96 | **+71** |
| `legal()` | 85 | 31 | **+54** |
| SEE | 102 | 39 + part of `attackers_to` (27) | **+40 to +60** |
| `gives_check()` | 58 | 25 | **+33** |
| sorting the move lists | 190 | 152 | +38 (test artefact, 3.3) |
| NNUE refresh (rebuilding the features after a king move) | 220 | 192 | +28 |
| move picker (with `lesser_threats`) | 304 | 277 | +27 |
| `do_move` (both) | 204 | 179 | +25 |
| NNUE threat-feature updates | 136 | 114 | +22 |
| check information (blockers, checkers) | 47 | 70 | **−23** (the mailbox wins) |
| NNUE inference, transposition table, search logic | about the same | about the same | ~0 |

### 3.3 Reading

1. **Move generation (+71), the largest item.** SF19 gets a piece's moves from one table lookup
   (a bitboard) and reads the squares off with `pop_lsb`. The mailbox gathers the 8 rays with a
   byte permute, finds where each ray stops, and loops over its piece lists.
2. **`legal()` (+54).** For a normal move SF19 answers with one or two bit operations on its
   blocker set. The mailbox checks whether the piece is a blocker, and then whether the move
   stays on the line to its king. King moves need an "is this square attacked" test, which SF19
   does with a few table lookups.
3. **SEE (+40 to +60).** SF19 finds all attackers of a square at once, and after each capture
   finds the slider behind it with one lookup. The mailbox's lane-mask SEE is much faster than
   before the search work, but it still recomputes the ray masks after each capture.
4. **`gives_check()` (+33).** SF19 tests one bit of a set it already has. The mailbox reads one
   byte too, but its table is built inside the first `gives_check` call of each position, so
   that cost is counted here.
5. **Small items, about +25 each:** `do_move`, the threat-feature updates, the NNUE refresh and
   the move picker.

Two things make the gap look different than it is:

* **Check information is where the mailbox wins (−23):** it computes blockers and checkers only
  when they are needed, while SF19 computes them in every `do_move`.
* **The +38 in sorting is an artefact of the canonical builds.** Both engines sort every list to
  search the same tree. SF19's lists come out of generation already nearly sorted by square, so
  its sort does less work. Release builds do not sort, so this cost does not exist in real play.

Without the sorting artefact about 280 samples separate the engines. Move generation, `legal`,
SEE and `gives_check` hold about 200 of them, two thirds of the gap: that is where further speed
would have to come from.

These reasons come from how each engine's code works. The functions were not broken down line by
line for this document (the `-g` build available was older than the last speed changes).

---

## 4. Why perft runs at the same speed although move generation is slower

### 4.1 Perft profile

Release builds (`out/sfmb.exe`, `out/sfbb.exe`), `go perft 6` from the start position and
`go perft 5` from Kiwipete (`r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq -`),
312,751,014 nodes in all, **no bulk counting** in either engine (every leaf move is made and
unmade). Node counts identical.

Samples in the engine: **mailbox 10,410, SF19 10,674**, the same speed, but split very
differently:

| work | mailbox | SF19 | difference |
|---|---|---|---|
| making / unmaking moves, NNUE threat updates included (`do_move`, `undo_move`, `update_piece_threats`, `emit_piece_threats`, put / remove / capture) | ~9,330 (90 %) | ~8,180 (77 %), plus part of 640 in magic lookups (`DualMagic::both_attacks_bb`) | mailbox **+0.5 to +1.1 k** |
| check information (blockers, checkers, check squares, `gives_check`, `legal`) | 290 (3 %) | 1,760 (17 %) | mailbox **−1,470** |
| move generation | 540 (5 %) | 420 (4 %) | mailbox +120 |

Detail. Mailbox: `update_piece_threats` 53.3 %, `do_move` 26.6 %, `undo_move` 4.3 %,
`emit_piece_threats` 3.2 %, `generate` 3.1 % + `generate_all` 2.1 %, `capture_piece` 1.6 %,
`legal` 0.9 %, `compute_checkers` 0.8 %, `update_slider_blockers` 0.7 %, `compute_blockers` 0.3 %.
SF19: `update_piece_threats` 41.0 %, `do_move` 24.6 %, `update_slider_blockers` 7.7 %,
`DualMagic::both_attacks_bb` 6.1 %, `set_check_info` 4.8 %, `undo_move` 3.7 %, `gives_check`
3.6 %, `generate` 1.9 % + `generate_moves` 1.3 % + `generate_all` 0.8 %, `remove_piece` 1.0 %,
`legal` 0.6 %, `attackers_to_exist` 0.4 %.

### 4.2 Why perft breaks even

1. **Generation is small in perft.** Every generated move is then made and unmade, and Stockfish
   19's `do_move` also updates the NNUE threat features. That costs far more than generating the
   move, so the mailbox's +120 samples are about 1 % of perft.
2. **SF19 does check work perft never uses.** Its short `do_move` calls `gives_check()` and
   fills in blockers, pinners and check squares for every position. A perft leaf never reads
   them, so those 17 % of its time are wasted. The mailbox computes all of this only when asked
   (section 2.2), and a perft leaf never asks. The saving of about 1,470 samples covers its
   slower generation and its slower make / unmake.

### 4.3 Why the search does not break even

* **Generation has the same weight, about 5 %, in both.** In the search the mailbox spends 4.8 %
  of its time generating moves, about the same as in perft. It is also slower against SF19
  there (1.7× against 1.3× in perft), because the search's separate generators (captures only,
  quiets only, evasions) had less tuning than perft's full-list generator.
* **No offsetting saving.** The search needs the check information at almost every node
  (`legal`, `gives_check`, SEE's pin test), so laziness saves nothing. Each slower path of the
  mailbox then shows up as lost speed: generation +71, `legal` +54, SEE +50, `gives_check` +33.

**Answer:** perft at 1.00 does not mean the mailbox matches bitboards at board work. Its laziness
happens to cancel its slower generation and make / unmake. In a real search it runs at 0.85.

---

## 5. Summary

* Unmaking a move restores only the 2-4 squares involved plus the piece lists; everything else
  comes back by restoring the previous `StateInfo`. No board copy.
* The search tests "gives check" once per move tried (one byte read plus a blocker test) and
  scans for checkers only after checking moves; perft never tests in advance.
* In the search the mailbox needs about 10 % more samples than Stockfish 19 on the same tree
  (canonical builds, where both also pay for sorting every move list; in release builds the
  bench speed is 0.85, about 18 % more time per node). The extra time is board work: move generation, `legal`, SEE and
  `gives_check` are two thirds of it. NNUE, the hash table and the search logic cost the same.
* Perft is at par only because Stockfish 19 does check bookkeeping in every `do_move` that perft
  never uses (17 % of its perft time), while the mailbox does it lazily.

Strength now: 10+0.1 against Stockfish 19, **−6.3 ± 7.0 Elo** (2,000 games,
[results.md](results.md) section 4.2).

---

## 6. How to reproduce

Builds: `sh tests/build.sh all` (needs `canon` and `base` for section 3). Profiler:
`g++ -O2 -static -o out/sampler.exe tests/prof/sampler.cpp -lwinmm`.

Section 3 (same tree), per engine; concatenate runs without their `base` line:

```
out/sampler.exe samples.txt out/sfmb-canon.exe bench 16 1 13
python tests/prof/report.py samples.txt out/sfmb-canon.exe 40
```

Section 4 (perft), with a command file:

```
position startpos
go perft 6
position fen r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1
go perft 5
quit
```

```
out/sampler.exe samples.txt out/sfmb.exe "<perftcmd.txt"
python tests/prof/report.py samples.txt out/sfmb.exe 25
```

The same with `sfbb-canon.exe` / `sfbb.exe` for Stockfish 19. Sample counts vary by a few per
cent between runs on a busy PC; the differences above are much larger than that.
