# SfMailbox results

Machine: AMD Ryzen 9 9950X3D (16 cores / 32 threads, AVX-512 with VBMI2), Windows 11, MSYS2 GCC 16.2,
`ARCH=x86-64-avx512icl`, static builds. All engines ran at Below Normal priority.

The PC was not idle: other long jobs ran on it during every measurement and match. Two consequences:
- speed is measured in **CPU cycles of the engine process** (`QueryProcessCycleTime`), not wall time
  ([testing.md](testing.md) section 4). Ratios are steady from run to run within a few per cent, but the
  absolute numbers include SMT and cache sharing with the other jobs, so only ratios measured in the same
  run compare;
- the matches used 1 thread and 16 MB hash per engine and at most 10-14 games at a time. The other jobs
  affect both engines of a game alike, but add some noise.

Engines:
- **SF19**: `baseline/src`, Stockfish 19 with bitboards; perft without bulk counting, otherwise unchanged.
- **SfMailbox-SIMD**: `src`, default build (the SIMD mailbox, [design.md](design.md) section 5).
- **SfMailbox-scalar**: `src` built with `-DMB_NO_SIMD` (the plain mailbox, section 4).

Both mailbox builds are exact (canonical bench 2331920, perft suite, debug asserts: [testing.md](testing.md)).

The short commit ids in the tables (7775e20, e7010c0, 7ca6ec3 ...) name the development steps. The public
repository starts from one commit with the final code, so they are labels here, not commits to check out.

## 1. Summary

| | perft speed (no bulk) | search speed (bench) | Elo vs SF19 at 10+0.1 |
|---|---|---|---|
| SF19, bitboards | 1.00 | 1.00 | 0 |
| **SfMailbox-SIMD** (7ca6ec3) | **1.00** | **0.85** | **−6.3 ± 7.0** |
| SfMailbox-scalar (e7010c0) | 0.52 | 0.53 | −69.0 ± 7.0 |

Speed = SF19's cycles per node ÷ the mailbox's cycles per node (1.0 = as fast as SF19). At equal nodes the
mailbox plays as well as SF19 (−2.4 ± 5.7 Elo, section 4.1): all its loss at a time control comes from speed.

## 2. Speed

### 2.1 Search (bench)

`tests/bench_rr.py 10 ./sfbb.exe ./sfmb-e7010c0.exe ./sfmb.exe` (Stockfish's `bench 16 1 13`, a fresh
process per run, [testing.md](testing.md) section 4.1):

| | bench cycles/node, median | best | bench speed (median / best) |
|---|---|---|---|
| SF19 (bitboards) | 2807 | 2757 | 1.00 |
| SfMailbox-SIMD e7010c0 (after the perft work) | 3772 | 3618 | 0.744 / 0.762 |
| **SfMailbox-SIMD 7ca6ec3** (after the search work) | 3306 | 3248 | **0.849 / 0.849** |

The scalar mailbox was not changed by the search work (all of it is SIMD code): 0.53.

### 2.2 Perft

`python tests/speed.py <mailbox> out/sfbb.exe 3`, at e7010c0 (the search work after it left perft
unchanged: 1.002). Perft without bulk counting: 25 positions, 129.6 M nodes, every leaf move made and
unmade by both engines. It measures board work only: move generation, legality, make and unmake, which in
Stockfish 19 includes updating the NNUE threat and pawn-pair features.

| | perft cycles/node | perft speed | bench cycles/node | bench speed |
|---|---|---|---|---|
| SF19 (bitboards) | 159.0 | 1.00 | 1864 | 1.00 |
| SfMailbox-SIMD | 158.4 | **1.00** | 2534 | 0.74 |
| SfMailbox-scalar | 299.0 | **0.52** | 3504 | 0.53 |

Per position (SIMD mailbox / SF19, cycles per node):

| position | depth | SfMailbox-SIMD | SF19 | speed |
|---|---|---|---|---|
| start position | 5 | 146.2 | 145.3 | 0.99 |
| Kiwipete | 4 | 160.3 | 170.6 | 1.06 |
| 8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w | 6 | 161.2 | 157.0 | 0.97 |
| r3k2r/Pppp1ppp/1b3nbN/... (promotions) | 5 | 156.3 | 177.9 | 1.14 |
| rnbq1k1r/pp1Pbppp/... | 4 | 151.2 | 169.4 | 1.12 |
| r4rk1/1pp1qppp/... | 4 | 142.6 | 163.2 | 1.14 |
| 14 endgame and special positions | 4-7 | 131-243 | 141-217 | 0.85-1.11 |
| 5 Chess960 positions | 5 | 153-166 | 147-161 | 0.93-1.00 |
| **total** | | **158.4** | **159.0** | **1.00** |

The SIMD mailbox is faster than SF19 in crowded middlegames (the vector work costs the same however many
pieces there are, while bitboard loops grow with them) and slower in sparse endgames (0.85-0.89), where
the bitboard loops have little to do.

**Board work without the NNUE threat features.** Built with `-DMB_EXP_NOTHREATS` (both engines; an
experiment only, the evaluation is wrong in such a build), `do_move` lists no threat features:

| perft, threat features off | cycles/node | speed vs SF19 |
|---|---|---|
| SF19 | 93.6 | 1.00 |
| SfMailbox-SIMD | 77.4 | **1.21** |
| SfMailbox-scalar | 93.0 | 0.97 (SF19: 90.5 in that run) |

The threat features are about 40 % of a perft's time in SF19 and about half in the SIMD mailbox. Without
them the SIMD mailbox does the rest faster than SF19, mostly thanks to laziness (blockers and checkers
computed only when used, section 3.2), which Stockfish could adopt too. Why perft is at par while the
search is not: [speed-analysis.md](speed-analysis.md) section 4.

## 3. How the speed developed

### 3.1 The port and the first SIMD work (to b0db998)

The early steps were measured in wall time on the busy CPU (indicative only); from 7a38b3e on, in CPU
cycles. At b0db998: perft 405 cycles/node against SF19's 212 (0.52), scalar 653 (0.33).

| step | commit | perft speed vs SF19 | bench speed vs SF19 |
|---|---|---|---|
| first exact port: scalar rays, check info as squares | 7775e20 | ~0.24 | ~0.55 |
| incremental blockers, lazy pinners, one ray scan per swap | 86400fb | ~0.28 | |
| OFFBOARD sentinel (ray walks without an end test) | 0aeddf1 | 0.37 | 0.57 |
| SEE without board copy; SIMD fronts and slider movegen | 6966730 | ×1.34 | |
| SIMD blockers | 7a38b3e | ×1.03 | |
| blockers skipped when no king line changed | 604bd95 | ×1.035 | 0.72 |
| SIMD threat features (NNUE) | daedae0 | ×1.39 | |
| SIMD SEE classification + early exit | b0db998 | | ×1.055 |
| **result** | b0db998 | **0.52** | **0.75** |

What cost the most, from profiles (`tests/prof`), and what helped:
1. **NNUE threat features**: every board change must list the threats that appear or disappear around the
   square. Bitboards get these from a few attack lookups; a mailbox has to look in every direction. Before
   the SIMD work this was 40-50 % of perft time. One gather of the 8 ray fronts plus one gather of the
   knight and pawn squares, followed by lane masks, gave +39 % perft.
2. **Ray walks** in general (attacks, king-move legality, checkers, SEE, slider moves). The sentinel removed
   the end test; the SIMD gather replaced the walks.
3. **Check information**: Stockfish recomputes blockers and pinners with a few magic lookups. The mailbox
   keeps one blocker per direction, recomputes it only when a changed square is on a line through the king,
   and computes pinners only inside SEE when needed.
4. **SEE**: called very often by the move picker and the pruning. Most calls are for squares the opponent
   does not attack; the SIMD version detects that with one gather and returns.

### 3.2 Perft work (b0db998 to e7010c0)

Each step was profiled first, checked with `tests/verify.py` and timed against the previous build; the
gains multiply.

| step | commit | perft gain |
|---|---|---|
| lazy pawn pairs; the threat update reuses the fronts gather for the front pieces | 10591be | ×1.17 |
| blockers computed on first use | 56b6136 | ×1.20 |
| checkers computed on first use after the short `do_move` | a565cda | ×1.06 |
| threat entries built in vector lanes and compress-stored | 8a9d136 | ×1.03 |
| the threat list's size kept in a register | ed101c0 | ×1.07 |
| the board in a vector register through the move (store forwarding) | b81cbdc | ×1.25 |
| no lane compress in the threat fronts | 22e1853 | ×1.05 |
| threat fronts by masked move + SAD, no compress at all | b8c0585 | ×1.08 |
| SIMD attack tests (king moves, castling, e.p.) | 0a1b347 | ×1.02 |
| SIMD knight, king and pawn move generation | e7010c0 | ×1.03 |
| **all** (e7010c0 against b0db998, same run) | | **×1.88** |

Perft speed against SF19: 0.52 → **1.00** (SIMD), 0.33 → **0.52** (scalar, which gained from the
laziness, not from the SIMD steps). Bench speed did not move (0.75 → 0.74): the search needs the check
information at almost every node, so laziness saves nothing there.

What was found, in the order of the profile:
1. **Work for positions that are never used.** In perft about 97 % of the `do_move` calls are for leaves,
   whose moves are never generated and whose evaluation is never computed. Three things were computed
   eagerly there and are now computed on first use: the pawn-pair features, the blockers of both kings,
   and the checkers when the caller does not say whether the move gives check (the short `do_move` of
   perft), which also saves the `gives_check()` call for every leaf move.
2. **Store forwarding.** The threat update loaded the 64-byte board as a vector right after `do_move` had
   written single bytes of it. A load that overlaps several smaller pending stores cannot take its data
   from them and waits until they reach the cache. Keeping the board in a register through the move and
   changing it there gave +25 %. The same effect made a read-modify-write of the threat list's size per
   vector store slow (+7 % once kept in a register).
3. **`vpcompressb` is slow on Zen 4/5.** The fronts of the threat code now come from a masked move and a SAD
   (one instruction, one 64-bit lane per ray) instead of 2-3 byte compresses.
4. **Branches per threat.** Every kind of threat is built in all vector lanes at once and appended with one
   32-bit compress and one store.
5. **Move generation and attack tests** with precomputed step tables: one gather per piece (all pawns
   together) and masked stores of precomputed moves; attack tests are one gather plus one compare.

Tried and dropped (no gain within the 1-2 % noise): aligning `StateInfo` to 64 bytes, copying it field by
field, passing the fronts in registers, forced inlining of the threat update, writing the board with
whole-vector stores.

### 3.3 Search work (e7010c0 to 7ca6ec3)

**Where the time went.** Profiles of the two canonical builds, which search the very same tree
(`bench 16 1 16`), show per function what the mailbox spends beyond SF19 (samples, with only the new SEE in;
the mailbox had 1.21× SF19's samples):

| function | mailbox | SF19 | extra |
|---|---|---|---|
| `gives_check` + `gives_direct_check` | 229 | 45 | +184 |
| move generation | 243 | 163 | +80 |
| `legal` | 151 | 48 | +103 |
| NNUE full refresh | 430 | 330 | +100 |
| NNUE incremental update | 207 | 163 | +44 |
| `lesser_threats` (SF19: inside the move picker) | 76 | 0 | +76 |
| `see_ge` | 146 | 87 | +59 |

Line profiles showed that the refresh's weight sums cost the same; the extra was in building the lists of
active threat and pawn-pair features, and in the pawn-pair diff of the incremental update.

**Steps** (design: [design.md](design.md) section 5.2), each exact, speed relative to e7010c0 in one
`bench_rr.py` run (median / best):

| step | commit | bench speed vs e7010c0 |
|---|---|---|
| SEE with lane masks, pin test only for the chosen attacker | 361c850 | 1.013 / 1.009 |
| + lazy SIMD check squares (`StateInfo::checkSq`) | 361c850 | 1.019 / 1.060 |
| + SIMD NNUE feature lists (threat and pawn-pair refresh, pawn-pair diff) | 361c850 | 1.061 / 1.099 |
| + SIMD `lesser_threats` | 7ca6ec3 | 1.096 / 1.110 |
| + capture generation by bit loops, SEE type masks after the early exit | 7ca6ec3 | ~1.10 (within the noise) |

Against SF19: **0.744 → 0.849**. Perft is unchanged: it generates `LEGAL` moves and never calls SEE,
`gives_check`, the move picker or the NNUE accumulator. What is left: [speed-analysis.md](speed-analysis.md)
section 3.

### 3.4 Branch `flowers`: ideas from 87flowers.com (2026-12-17, not merged)

Blockers kept as a square mask made with a BITALG bit shuffle: bench **1.018** of main (0.845 of SF19),
perft about 1.02 of SF19, exact (same tree). The ray index computed with GFNI instead of loaded ran at the
same speed. No match. Details: [87flowers-ideas.md](87flowers-ideas.md).

## 4. Strength

### 4.1 Equal nodes: is the port faithful?

50,000 nodes per move, 1 thread, Hash 16 MB, UHO_4060_v4 openings (random order, each opening played with
both colours), fastchess, build 0aeddf1 (search behaviour has not changed since: every later commit is
exact).

```
python tests/match.py <run dir> nodes50k -engine cmd=./sfmb.exe name=SfMailbox \
  -engine cmd=./sf19-nobulk.exe name=SF19 -each tc=inf nodes=50000 option.Hash=16 option.Threads=1 \
  -openings file=<path>/UHO_4060_v4.epd format=epd order=random \
  -games 2 -rounds 2000 -repeat -concurrency 10
```

| | games | W / L / D | score | Elo |
|---|---|---|---|---|
| SfMailbox vs SF19 | 4000 | 1081 / 1108 / 1811 | 49.66 % | **−2.4 ± 5.7** |

Pentanomial `[30, 468, 1024, 455, 23]`. At the same number of nodes the mailbox engine is as strong as
Stockfish 19, within the error bar. The only difference left, the order of moves in the generated lists,
changes single games but not strength.

### 4.2 Time control 10+0.1: the cost of speed

1 thread, Hash 16 MB, UHO_4060_v4, `timemargin=100` (no time losses occurred), 2,000 games each unless
noted. The same command as above with `-each tc=10+0.1 timemargin=100 ...` and `-rounds 1000`.

| mailbox build | perft / bench speed | W / L / D | pentanomial | Elo vs SF19 | nElo |
|---|---|---|---|---|---|
| 604bd95 SIMD (405 games, stopped early) | – / 0.72 | | | −63.2 ± 16.3 | |
| b0db998 SIMD | 0.52 / 0.75 | 408 / 636 / 956 | `[10, 349, 500, 141, 0]` | −39.8 ± 7.5 | −81.0 ± 15.2 |
| e7010c0 SIMD (after the perft work) | 1.00 / 0.74 | 455 / 613 / 932 | `[2, 288, 576, 134, 0]` | −27.5 ± 6.9 | −61.0 ± 15.2 |
| e7010c0 scalar (`-DMB_NO_SIMD`) | 0.52 / 0.53 | 317 / 709 / 974 | `[3, 460, 464, 72, 1]` | −69.0 ± 7.0 | −153.4 ± 15.2 |
| **0106a23 SIMD** (code 7ca6ec3, after the search work) | 1.00 / 0.85 | 527 / 563 / 910 | `[0, 230, 577, 192, 1]` | **−6.3 ± 7.0** | −13.6 ± 15.2 |
| branch sqorder 57f3b93 (SF19's generator, mailbox means; [sqorder.md](sqorder.md)) | – / 0.92 (SF19's tree) | 502 / 561 / 937 | `[1, 242, 572, 185, 0]` | −10.3 ± 7.1 | −22.2 ± 15.2 |
| branch hybrid 8795fe9 (bitboard tables, not mailbox; [hybrid.md](hybrid.md)) | – / 0.94 (SF19's tree) | 491 / 547 / 962 | `[0, 231, 596, 171, 2]` | −9.7 ± 6.9 | −21.6 ± 15.2 |
| branch attack-tables 9950b33 ([attack-tables.md](attack-tables.md)) | – / – (other tree) | 499 / 594 / 907 | `[2, 256, 577, 165, 0]` | −16.5 ± 7.0 | |

Reading:
- The three branch rows (2026-12-13/14) are not merged: none scored better than main, although sqorder and
  hybrid have faster nodes on their own tree. All are within about one error bar of main.
- **Speed is all the Elo.** With bench speeds 0.74 and 0.53, the losses are about 63-96 Elo per doubling of
  speed for the SIMD builds and 75 for the scalar one, the usual figure for a short time control. The scalar
  loss is close to the −90 predicted from its speed before it was played.
- The bench speed 0.85 of 0106a23 predicted about −17 to −21 Elo; the result, −6.3, is better by about one
  error bar. From e7010c0 to 0106a23 is +21 Elo for +15 % speed, more than the usual rate, so part of it is
  likely noise (both error bars are ±7).
- e7010c0 SIMD scored 12 Elo better than b0db998 with the same bench speed (0.74 against 0.75). The error bars
  overlap, so this is not shown to be a real gain: perft got faster, while the search's nodes per second
  barely changed.

## 5. Conclusions

1. **A mailbox can replace bitboards exactly.** SfMailbox searches the very same tree as Stockfish 19 when
   both use the same move order (canonical bench 2331920), and at equal nodes it is as strong (−2.4 ± 5.7 Elo,
   4,000 games). Nothing in the search or evaluation had to change.
2. **Board work: a SIMD mailbox can match bitboards.** Without bulk counting, perft first ran at 0.33 (plain
   mailbox) and 0.52 (SIMD mailbox) of Stockfish's speed; after the perft work at **0.52** and **1.00**. The
   SIMD mailbox is faster in crowded middlegames and slower in sparse endgames. Without the NNUE threat
   features its board work is 1.21× Stockfish's, mostly thanks to computing check information only when it
   is used (which Stockfish could do too).
3. **In a real search the gap is elsewhere**, because the search needs check information at almost every
   node, and move generation, `legal`, SEE and `gives_check` cost the mailbox more. The search work raised
   the SIMD bench speed from 0.74 to **0.85**; the plain mailbox stays at 0.53.
4. **Speed is all the Elo.** At 10+0.1 the SIMD mailbox loses **−6.3 ± 7.0 Elo** to Stockfish 19 (bench 0.85),
   the scalar mailbox **−69.0 ± 7.0** (bench 0.53).
5. **What a modern mailbox needs**: a sentinel that is part of the array type, check information kept as
   squares and computed only when used, and (on AVX-512) byte permutes that read all 8 rays at once. The
   hardest part for a mailbox is not move generation but Stockfish 19's NNUE threat features, which ask
   "what attacks what" around every changed square.
