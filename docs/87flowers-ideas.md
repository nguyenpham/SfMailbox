# Ideas from 87flowers.com, tried in SfMailbox

A reader suggested looking at [87flowers.com](https://87flowers.com/) for speed ideas. It is the blog of the
author of the engines Rose and Clockwork, who writes about vectorised mailbox ("byteboard") code on AVX-512.
This note lists the posts that matter for SfMailbox, says which of their ideas SfMailbox already had, and
reports the ones that were tried (branch `flowers`). The measurements and tools are those of
[testing.md](testing.md); the machine is the one of [results.md](results.md).

Contents:

1. The posts and what SfMailbox already had
2. Tried: blockers as a square mask with a bit shuffle (kept, +1.8 % bench, +1.5 % perft)
3. Tried: the ray index computed with GFNI instead of loaded (no gain)
4. Not tried, and why
5. Results

---

## 1. The posts and what SfMailbox already had

| post | idea | in SfMailbox before |
|---|---|---|
| [byteboard attack tables, part 1](https://87flowers.com/byteboard-attack-tables-1/) | one 64-byte permute gathers the board along all 8 rays (8 × 8 lanes); `o ^ (o - 2r)`-style per-lane subtraction finds the nearest piece of every ray | **yes**: `Mailbox::fronts()`, `k & ~(k - 0x0101…)` ([design.md](design.md) section 5) |
| same | the ray index computed from the square in 0x88 form plus constant offsets, packed back with `gf2p8affineqb` | no: SfMailbox loads it from the 4 KB `Rays` table. **Tried**, section 3 |
| [part 2](https://87flowers.com/byteboard-attack-tables-2/) | moves written by compress (`vpcompressw`) instead of a loop | **yes**: quiet slider, knight, king and pawn moves |
| [part 3](https://87flowers.com/byteboard-attack-tables-3/) | an incremental attack table (16-bit piece-id set per square) | **tried before**, negative: branches `attack-tables` and `atk-transposed` ([attack-tables.md](attack-tables.md)) |
| same | `vpshufbitqmb` (AVX-512 BITALG bit shuffle) turns a mask in ray-lane order into a mask in board order in one instruction | no: SfMailbox mapped lanes to squares with a byte permute through `RayLaneOf`. **Tried**, section 2 |
| [permute mailbox to bitboards](https://87flowers.com/permute-mailbox-to-bitboards/) | `vpshufb` + `gf2p8affineqb` (8 × 8 bit transpose) + `vpermb` turn the 64-byte board into piece bitboards | not needed: a single mask is one `vptestmb` / `vpcmpeqb`, which SfMailbox already uses |
| [piece directions with GFNI](https://87flowers.com/gf2p8affineqb-piece-directions/) | the direction from a square to 16 squares at once | not needed: SfMailbox asks for one direction at a time, a `DirTo` load |
| [faster pshufb inverse](https://87flowers.com/inverse-pshufb/) | inverting a 16-entry permutation | no use found |
| [leaper indexing](https://87flowers.com/chess-leaper-indexing/) | the index 0-7 of a king or knight move from bits of the 0x88 difference | SfMailbox gets these from precomputed tables (`StepIdx`) |
| [move flags](https://87flowers.com/chess-moveflags/) | a 16-bit move encoding with one-bit flag tests | no: SfMailbox keeps Stockfish's `Move` (an exact port) |

The draft post on NNUE threat features asks that its text not be used by language models, so it was not
used here.

---

## 2. Blockers as a square mask with a bit shuffle (kept)

### 2.1 Why

The same-tree profiles ([speed-analysis.md](speed-analysis.md) section 3) put `legal()`, `gives_check()`
and SEE among the largest gaps to Stockfish 19. A line profile of the canonical build showed one hot spot
in all three: `is_blocker(c, s)` ("is the piece on s pinned to king c", Stockfish's
`blockers_for_king(c) & s`). It was a chain of dependent loads:

```
ksq = pieceList[king][0]          // the king square
d   = DirTo[ksq][s]               // 4 KB table
hit = d >= 0 && blocker[c][d] == s
```

Stockfish answers with one AND on a bitboard it already has.

### 2.2 How

`update_slider_blockers()` (SIMD) already had the blockers as a **lane mask** of the king's ray gather:
`f1`, the first piece of each ray, kept for the rays where a sniper stands behind it. The 87flowers bit
shuffle turns that lane mask into a square mask:

```cpp
// result bit t = bit RayLaneOf[s][t] of 'lanes' (vpshufbitqmb reads index bits 0-5)
inline u64 lane_mask_to_squares(Square s, u64 lanes) {
    return _mm512_bitshuffle_epi64_mask(_mm512_set1_epi64(lanes),
                                        _mm512_load_si512(RayLaneOf[s].data()));
}
st->blockerMask[c] = lane_mask_to_squares(ksq, f1 & ((any >> 7) * 0xFF));
```

* `RayLaneOf[s][t]` is the lane of square t in the ray gather from s. Its "not on a line" entry changed
  from `0x40` to **`0x47`**. The byte permutes that used it (check squares, `lesser_threats`) read index
  bits 0-6, so 0x47 still selects their second, constant table. The bit shuffle reads bits 0-5, so it
  reads lane 7, which is always a sentinel lane (a ray has at most 7 squares) and never set in the mask.
* `is_blocker(c, s)` is now `(st->blockerMask[c] >> s) & 1`, after the usual lazy computation.
* The per-direction array `blocker[c][d]` is **no longer computed** in the SIMD build. Doing so took a
  `vpcompressb` (slow on Zen 4 and 5), a store and an 8-step loop on every blocker update.
  `blockers(c)` fills the array from the mask when asked; only `pinners_of()` (SEE, rarely) and
  `mbdump` ask. The incremental update copies the previous state's mask (8 bytes) instead of the array.
* The e.p. test in `do_move` ("was the pawn a blocker before the move") uses the previous state's mask.
* Debug builds (`pos_is_ok`) recompute the blockers with the scalar scan on every move and compare them
  with the mask.

Is a 64-bit mask allowed by the port's rule ([design.md](design.md) section 3: no bitboards of the
position)? It is a cached answer about the position, like the 64-byte check-square table
(`StateInfo::checkSq`). It is made from the board register on first use and never updated
incrementally. It plays the role of a `bool[64]` packed into 8 bytes. The scalar build is unchanged.

### 2.3 Results

Exact: the bench node count is unchanged (release 1900798, so the same tree as main), and `verify.py`
PASSED (canonical bench 2331920, perft suite, debug asserts, scalar build).

Speed, two copies of each build in one round robin, pinned to CPUs 4-7 (why two copies: section 2.4).
`tests/bench_rr.py 12 ./sfbb.exe ./sfmb-main2.exe ./sfmb-mainc.exe ./sfmb-fl3.exe ./sfmb-fl3c.exe`:

| build | bench cycles/node, median | bench speed vs SF19 |
|---|---|---|
| SF19 | 2079.6 | 1.000 |
| main (0ac5c3c), copy 1 / copy 2 | 2518.4 / 2496.6 | 0.826 / 0.833 |
| **flowers** (ed954d6), copy 1 / copy 2 | 2465.6 / 2458.7 | **0.843 / 0.846** |

That is **1.018 of main** in bench. Perft (`tests/perft_rr.py`, Kiwipete 5 + start position 6, no bulk
counting): main 1.000 / 1.009, flowers 1.023 / 1.004 (copies; 4 rounds). A third run with one file per
build gave 0.998 for main and 1.018 for flowers, both against SF19. So perft gains about 1.5 %.

The mask-only step (ed954d6) and the first step, which still filled the array (1306423), were within
noise of each other. The simpler one was kept.

### 2.4 First measured as +7.6 %: a slow file

The first round robin gave 1.073, then 1.076 against main. That main exe file turned out to be slow in
every process it started: perft 0.65 and bench 0.79 of SF19, while a second build of the same source ran at
1.00 and 0.82. The two files differ only in the PE time stamp and checksum, and a byte-identical **copy** of
the slow file ran at full speed. So the slowness belonged to the file (most likely where its cached code
pages sit in physical memory, shared by every process of that file), not to the code. Details and the
rules adopted: [testing.md](testing.md) section 4.3. Earlier branch results measured with one file per build
(`attack-tables`, `atk-transposed`, about ±2 %) may carry the same kind of error.

---

## 3. The ray index computed with GFNI (no gain, opt-in)

`ray_vec(s)` returns the 64-byte ray index `Rays[s]`. With `-DMB_RAYS_GFNI` it is computed as in byteboards
part 1, instead of loaded:

```
t   = broadcast(s + (s & 0x38))  +  Offsets   // s in 0x88 form (0rrr0fff), plus (i+1) * delta per lane
sq  = gf2p8affineqb(t, 0x0102041020400000)    // 0rrr0fff -> 00rrrfff
idx = test(t, 0x88) ? RAY_END : sq            // off the board (lane 7 of every ray: offset 0x88)
```

It is exact for all 64 squares (checked against the table). It was meant to save the 4 KB table in
L1, which shares the cache with the NNUE weights. **No gain**: with two copies of each build
(`bench_rr.py 10`), table 1.000 / 0.990 and GFNI 0.998 / 0.990. A first run with one file per build had
shown 0.980, which was the file-placement noise of section 2.4. The table load usually hits L1, and the
broadcast, add, affine transform, test and blend cost about as much on the gather's path. It stays off by
default.

---

## 4. Not tried, and why

* **Incremental attack table** (part 3): tried twice before on other branches, both negative
  ([attack-tables.md](attack-tables.md)). The table costs about as much to keep as it saves.
* **A "danger" mask for king moves** (part 2: one attack map, then each king move is a bit test): the
  search tests few king moves per node, often only one or two. Building the map costs about eight times
  one test (`attacked_by`, two gathers), so it would not pay.
* **Mailbox to bitboards** (BPC transpose): SfMailbox needs at most one or two masks at a time, and each
  is one instruction from the board register.
* **16-bit move flags**: they would change Stockfish's `Move`, which the exact port keeps.

---

## 5. Results

| | bench vs SF19 | perft vs SF19 | change |
|---|---|---|---|
| main (0ac5c3c) | 0.83 | 1.00 | |
| **flowers** (ed954d6) | **0.845** | **1.02** | blockers as a square mask (BITALG bit shuffle), exact, same tree |
| `-DMB_RAYS_GFNI` | | | ray index by GFNI arithmetic: same speed as the table (0.994 vs 0.995), off |

No 10+0.1 match was played. A planned 2000-game match was cancelled once the gain turned out to be about
2 %. At that speed difference the expected gain is about 1-2 Elo, well below the match's ±7 error bar.
The branch `flowers` is pushed and **not merged**. It is exact and faster, so it could be merged without a
match; that is the owner's decision.
