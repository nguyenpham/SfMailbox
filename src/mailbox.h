/*
  SfMailbox, a mailbox port of Stockfish
  Copyright (C) 2004-2026 The Stockfish developers (see AUTHORS file)

  Stockfish is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  Stockfish is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// mailbox.h - board geometry for the mailbox representation.
//
// This file replaces Stockfish's bitboard.h and attacks.h (magic bitboards,
// PseudoAttacks, LineBB, BetweenBB, RayPassBB). Nothing here is a set of
// squares packed into a 64-bit word. The board itself is the array
// Position::board[64] (one Piece per square, a1 = 0 ... h8 = 63) plus piece
// lists; this file only holds small constant tables that answer geometric
// questions, all built at compile time:
//
//   Rays[s][d]      the squares met when walking from s in direction d, nearest
//                   first, ended by RAY_END (64). Position::board has a 65th
//                   entry, board[64] = OFFBOARD, so a walk stops at the first
//                   non-empty entry without a separate end test. A slider's moves and attacks are found by
//                   walking a ray until the first occupied square (the classic
//                   mailbox loop, as in BSG's ChessBoard::genRook/genBishop, but
//                   with the edge tests precomputed instead of the column tests
//                   BSG does on the fly).
//   DirTo[a][b]     the direction from a to b if they share a rank, file or
//                   diagonal, else -1 (the classic 0x88 "delta table" idea, on a
//                   64-square board).
//   LineId[a][b]    an id of the whole line through a and b, else -1, so three
//                   squares are on one line when LineId[a][b] == LineId[a][c].
//   KnightTo/KingTo the target squares of a knight/king, ended by -1.
//   PawnAttTo[c][s] the squares a pawn of colour c on s attacks, ended by -1.
//   StepFlags[a][b] whether b is a knight or king step away from a.
//
// Directions are numbered so that d ^ 1 is the opposite direction, and
// d < 4 are the rook (orthogonal) directions, d >= 4 the bishop (diagonal) ones.

#ifndef MAILBOX_H_INCLUDED
#define SFMAILBOX 1  // marks the mailbox build (used by mbdump.h)
#define MAILBOX_H_INCLUDED

#include <array>
#include <cstdlib>
#include <cstring>

#include "types.h"

// MB_SIMD: the "SIMD mailbox" variant of fronts() below, on by default where
// the compiler targets AVX-512 VBMI2 (ARCH=x86-64-avx512icl and newer), off
// with -DMB_NO_SIMD (the plain scalar mailbox; both are measured in
// docs/results.md). The board stays a byte array either way.
#if defined(__AVX512VBMI2__) && defined(__AVX512BW__) && !defined(MB_NO_SIMD)
    #define MB_SIMD 1
    #include <immintrin.h>
#endif

namespace Stockfish::Mailbox {

enum : int {
    DIR_N,
    DIR_S,
    DIR_E,
    DIR_W,
    DIR_NE,
    DIR_SW,
    DIR_NW,
    DIR_SE,
    DIR_NB = 8,
    DIR_NONE = -1
};

constexpr int DirDF[DIR_NB] = {0, 0, 1, -1, 1, -1, -1, 1};  // file step
constexpr int DirDR[DIR_NB] = {1, -1, 0, 0, 1, -1, 1, -1};  // rank step
constexpr int DirDelta[DIR_NB] = {8, -8, 1, -1, 9, -9, 7, -7};

constexpr int  opposite(int d) { return d ^ 1; }
constexpr bool is_diagonal(int d) { return d >= 4; }

// Rays: up to 7 squares, then RAY_END. OFFBOARD is the piece code stored in
// board[RAY_END] (code 7 is not a real piece: SliderOn[7] is false).
constexpr i8    RAY_END  = 64;
constexpr Piece OFFBOARD = Piece(7);
using RayRow = std::array<i8, 8>;

inline constexpr auto Rays = []() {
    std::array<std::array<RayRow, DIR_NB>, SQUARE_NB> r{};
    for (int s = 0; s < 64; ++s)
        for (int d = 0; d < DIR_NB; ++d)
        {
            int f = s % 8, k = s / 8, n = 0;
            for (;;)
            {
                f += DirDF[d];
                k += DirDR[d];
                if (f < 0 || f > 7 || k < 0 || k > 7)
                    break;
                r[s][d][n++] = i8(k * 8 + f);
            }
            for (; n < 8; ++n)
                r[s][d][n] = RAY_END;
        }
    return r;
}();

inline constexpr auto DirTo = []() {
    std::array<std::array<i8, SQUARE_NB>, SQUARE_NB> t{};
    for (int a = 0; a < 64; ++a)
        for (int b = 0; b < 64; ++b)
            t[a][b] = -1;
    for (int a = 0; a < 64; ++a)
        for (int d = 0; d < DIR_NB; ++d)
            for (int n = 0; n < 8 && Rays[a][d][n] != RAY_END; ++n)
                t[a][Rays[a][d][n]] = i8(d);
    return t;
}();

inline constexpr auto LineId = []() {
    std::array<std::array<i8, SQUARE_NB>, SQUARE_NB> t{};
    for (int a = 0; a < 64; ++a)
        for (int b = 0; b < 64; ++b)
        {
            int fa = a % 8, ra = a / 8, fb = b % 8, rb = b / 8;
            t[a][b] = a == b         ? -1
                    : ra == rb       ? i8(ra)                   // ranks 0..7
                    : fa == fb       ? i8(8 + fa)               // files 8..15
                    : fa - ra == fb - rb ? i8(16 + 7 + fa - ra)  // diagonals 16..30
                    : fa + ra == fb + rb ? i8(31 + fa + ra)      // anti-diagonals 31..45
                                         : -1;
        }
    return t;
}();

using StepRow = std::array<i8, 9>;

inline constexpr auto make_steps = [](const int (&df)[8], const int (&dr)[8]) {
    std::array<StepRow, SQUARE_NB> t{};
    for (int s = 0; s < 64; ++s)
    {
        int n = 0;
        for (int i = 0; i < 8; ++i)
        {
            int f = s % 8 + df[i], k = s / 8 + dr[i];
            if (f >= 0 && f < 8 && k >= 0 && k < 8)
                t[s][n++] = i8(k * 8 + f);
        }
        for (; n < 9; ++n)
            t[s][n] = -1;
    }
    return t;
};

constexpr int KnightDF[8] = {1, 2, 2, 1, -1, -2, -2, -1};
constexpr int KnightDR[8] = {2, 1, -1, -2, -2, -1, 1, 2};
constexpr int KingDF[8]   = {0, 1, 1, 1, 0, -1, -1, -1};
constexpr int KingDR[8]   = {1, 1, 0, -1, -1, -1, 0, 1};

inline constexpr auto KnightTo = make_steps(KnightDF, KnightDR);
inline constexpr auto KingTo   = make_steps(KingDF, KingDR);

// PawnAttTo[c][s]: squares attacked by a pawn of colour c standing on s
inline constexpr auto PawnAttTo = []() {
    std::array<std::array<std::array<i8, 3>, SQUARE_NB>, COLOR_NB> t{};
    for (int c = 0; c < 2; ++c)
        for (int s = 0; s < 64; ++s)
        {
            int n = 0, f = s % 8, k = s / 8 + (c == 0 ? 1 : -1);
            if (k >= 0 && k < 8)
            {
                if (f > 0)
                    t[c][s][n++] = i8(k * 8 + f - 1);
                if (f < 7)
                    t[c][s][n++] = i8(k * 8 + f + 1);
            }
            for (; n < 3; ++n)
                t[c][s][n] = -1;
        }
    return t;
}();

// StepIdx[s]: a 64-byte gather index for the SIMD code: lanes 0..7 the
// knight squares around s, 8..9 PawnAttTo[WHITE][s], 10..11 PawnAttTo[BLACK][s],
// 16..23 the king squares around s, every unused lane RAY_END (it reads
// OFFBOARD).
inline constexpr auto StepIdx = []() {
    std::array<std::array<i8, 64>, SQUARE_NB> t{};
    for (int s = 0; s < 64; ++s)
    {
        for (int i = 0; i < 64; ++i)
            t[s][i] = RAY_END;
        for (int n = 0; KnightTo[s][n] >= 0; ++n)
            t[s][n] = KnightTo[s][n];
        for (int c = 0; c < 2; ++c)
            for (int n = 0; PawnAttTo[c][s][n] >= 0; ++n)
                t[s][8 + 2 * c + n] = PawnAttTo[c][s][n];
        for (int n = 0; KingTo[s][n] >= 0; ++n)
            t[s][16 + n] = KingTo[s][n];
    }
    return t;
}();

// StepAttacker[c][lane]: the piece of colour c that attacks s from StepIdx[s]
// lane 'lane' (knights on 0-7; pawns on 10-11 for white, which stand on
// PawnAttTo[BLACK][s], and 8-9 for black; the king on 16-23), else 0xFF, which
// matches no piece. One byte compare of the StepIdx gather with it finds every
// knight, pawn and king attacker of s.
inline constexpr auto StepAttacker = []() {
    std::array<std::array<u8, 64>, 2> t{};
    for (int c = 0; c < 2; ++c)
    {
        for (int i = 0; i < 64; ++i)
            t[c][i] = 0xFF;
        for (int i = 0; i < 8; ++i)
            t[c][i] = u8(c * 8 + KNIGHT);
        for (int i = 0; i < 2; ++i)
            t[c][(c == 0 ? 10 : 8) + i] = u8(c * 8 + PAWN);
        for (int i = 16; i < 24; ++i)
            t[c][i] = u8(c * 8 + KING);
    }
    return t;
}();

enum : u8 {
    STEP_KNIGHT = 1,
    STEP_KING   = 2
};

inline constexpr auto StepFlags = []() {
    std::array<std::array<u8, SQUARE_NB>, SQUARE_NB> t{};
    for (int a = 0; a < 64; ++a)
    {
        for (int n = 0; KnightTo[a][n] >= 0; ++n)
            t[a][KnightTo[a][n]] |= STEP_KNIGHT;
        for (int n = 0; KingTo[a][n] >= 0; ++n)
            t[a][KingTo[a][n]] |= STEP_KING;
    }
    return t;
}();

// StepCheck[c][ksq][s]: the non-slider piece types of colour c that attack
// a king on ksq from s, as bits 1 << pt (knight; pawn of colour c). The
// stepper part of the check squares (Position::check_squares).
inline constexpr auto StepCheck = []() {
    std::array<std::array<std::array<u8, SQUARE_NB>, SQUARE_NB>, 2> t{};
    for (int c = 0; c < 2; ++c)
        for (int k = 0; k < 64; ++k)
            for (int s = 0; s < 64; ++s)
            {
                u8 v = 0;
                if (StepFlags[s][k] & STEP_KNIGHT)
                    v |= 1 << KNIGHT;
                for (int n = 0; PawnAttTo[c][s][n] >= 0; ++n)
                    if (PawnAttTo[c][s][n] == k)
                        v |= 1 << PAWN;
                t[c][k][s] = v;
            }
    return t;
}();

// SliderOn[pc][diag]: piece pc slides along diagonal (1) / orthogonal (0) lines
inline constexpr auto SliderOn = []() {
    std::array<std::array<bool, 2>, PIECE_NB> t{};
    for (int pc = 0; pc < PIECE_NB; ++pc)
    {
        int pt   = pc & 7;
        t[pc][0] = pt == ROOK || pt == QUEEN;
        t[pc][1] = pt == BISHOP || pt == QUEEN;
    }
    return t;
}();

inline const i8* ray(Square s, int d) { return Rays[s][d].data(); }

// Advances r along its ray to the first square that is not empty on board bd
// (bd must have bd[RAY_END] = OFFBOARD); *result == RAY_END means none.
inline const i8* next_occupied(const Piece* bd, const i8* r) {
    while (bd[*r] == NO_PIECE)
        ++r;
    return r;
}

// The front (nearest occupied square) of each of the 8 rays from s on board bd
// (bd[64] must be OFFBOARD); the square 'skip' (or SQ_NONE) counts as empty.
//   sq[d]   the front square, or RAY_END (== SQ_NONE == 64) if none
//   pc[d]   the piece there, or OFFBOARD
//   lane[d] its index on the ray (Rays[s][d][lane[d]] == sq[d])
//   mask    (SIMD) the front lanes as a 64-bit mask, one bit per 8-lane ray
struct Fronts {
    Square sq[DIR_NB];
    Piece  pc[DIR_NB];
    u8     lane[DIR_NB];
    u64    mask;
};

// The lane of the front of ray d, also when fronts() skipped f.lane
inline int front_lane(const Fronts& f, int d) {
#ifdef MB_SIMD
    return __builtin_ctzll(f.mask >> (8 * d));  // one bit in every ray's byte
#else
    return f.lane[d];
#endif
}

#ifdef MB_SIMD
alignas(64) inline constexpr u8 LaneIndex[64] = {
  0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7,
  0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 7};
#endif

// The board as a vector register (SIMD mailbox), so a sequence of board
// changes can update it in the register instead of reloading it: a 64-byte
// load just after byte stores to the board cannot be forwarded from them and
// waits until they reach the cache. The scalar mailbox has an empty stand-in.
#ifdef MB_SIMD
using BoardVec = __m512i;
inline BoardVec board_vec(const Piece* bd) { return _mm512_loadu_si512(bd); }
inline BoardVec board_vec_set(BoardVec b, Square s, Piece pc) {
    return _mm512_mask_set1_epi8(b, __mmask64(1ULL << s), char(pc));
}
#else
struct BoardVec {};
inline BoardVec board_vec(const Piece*) { return {}; }
inline BoardVec board_vec_set(BoardVec b, Square, Piece) { return b; }
#endif

// WithLane = false skips f.lane (one compress less; front_lane() still works).
// bv: the board as a vector (SIMD), the same content as bd.
template<bool WithLane = true>
inline void fronts(const Piece* bd, Square s, Square skip, Fronts& f, const BoardVec* bv = nullptr) {
#ifdef MB_SIMD
    // Rays[s] is exactly 64 bytes: 8 rays of 8 entries, each ended (padded) by
    // RAY_END. One two-table byte permute gathers the board along all 8 rays at
    // once: index 0..63 reads the board, index 64 (RAY_END) reads the second
    // table, OFFBOARD. k has a bit per non-empty lane; every 8-lane group has
    // at least its last lane set (the sentinel), so subtracting 1 from every
    // byte of k never borrows across groups, and k & ~(k - 0x01..01) keeps the
    // lowest set bit of each group: the 8 fronts. Compress packs them in
    // direction order.
    static_assert(sizeof(Rays[0]) == 64);
    const __m512i idx   = _mm512_loadu_si512(Rays[s].data());
    const __m512i board = bv ? *bv : _mm512_loadu_si512(bd);
    const __m512i g = _mm512_permutex2var_epi8(board, idx, _mm512_set1_epi8(char(OFFBOARD)));
    __mmask64     k = _mm512_test_epi8_mask(g, g);
    if (skip != SQ_NONE)
        k &= ~_mm512_cmpeq_epi8_mask(idx, _mm512_set1_epi8(char(skip)));
    const __mmask64 first = k & ~(k - 0x0101010101010101ULL);
    f.mask                = first;
    _mm_storel_epi64((__m128i*) f.sq, _mm512_castsi512_si128(_mm512_maskz_compress_epi8(first, idx)));
    _mm_storel_epi64((__m128i*) f.pc, _mm512_castsi512_si128(_mm512_maskz_compress_epi8(first, g)));
    if constexpr (WithLane)
        _mm_storel_epi64((__m128i*) f.lane,
                         _mm512_castsi512_si128(_mm512_maskz_compress_epi8(first, _mm512_load_si512(LaneIndex))));
#else
    for (int d = 0; d < DIR_NB; ++d)
    {
        const i8* r0 = Rays[s][d].data();
        const i8* r  = r0;
        do
            r = next_occupied(bd, r);
        while (*r == skip && *r != RAY_END && ++r);
        f.sq[d]   = Square(*r);
        f.pc[d]   = bd[*r];
        f.lane[d] = u8(r - r0);
    }
#endif
}

// The fronts of s for the NNUE threat code (Position::emit_piece_threats).
// SIMD mailbox: without any compress. After the gather (as in fronts()), the
// front lane of each ray is the only selected byte of its 8-byte group, so a
// masked move and a sum of absolute differences per 8 bytes (SAD) put the
// front square and piece of ray d in the 64-bit lane d:
//   sq: square, or 64 (SQ_NONE) if none; pc: piece, or OFFBOARD;
//   mask: the front lanes (one bit per 8-lane ray), for front_lane().
// The scalar mailbox uses fronts().
#ifdef MB_SIMD
struct ThreatFronts {
    __m512i sq, pc;
    u64     mask;
};
inline int front_lane(const ThreatFronts& f, int d) { return __builtin_ctzll(f.mask >> (8 * d)); }
inline void threat_fronts(const Piece*, Square s, ThreatFronts& f, const BoardVec& bv) {
    const __m512i   idx   = _mm512_loadu_si512(Rays[s].data());
    const __m512i   g     = _mm512_permutex2var_epi8(bv, idx, _mm512_set1_epi8(char(OFFBOARD)));
    const __mmask64 k     = _mm512_test_epi8_mask(g, g);
    const __mmask64 first = k & ~(k - 0x0101010101010101ULL);
    f.mask                = first;
    f.sq = _mm512_sad_epu8(_mm512_maskz_mov_epi8(first, idx), _mm512_setzero_si512());
    f.pc = _mm512_sad_epu8(_mm512_maskz_mov_epi8(first, g), _mm512_setzero_si512());
}
#else
using ThreatFronts = Fronts;
inline void threat_fronts(const Piece* bd, Square s, ThreatFronts& f, const BoardVec&) {
    fronts<false>(bd, s, SQ_NONE, f);
}
#endif

#ifdef MB_SIMD
// Whether a slider of colour c attacks s on the board bv, the square skip (or
// SQ_NONE) counting as empty: the gather of fronts(), then a byte shuffle gives
// each front piece's sliding directions (only for sliders of colour c), tested
// against the direction of its lane. No compress, no loop.
inline bool slider_attacks_simd(const BoardVec& bv, Color c, Square s, Square skip) {
    const __m512i idx = _mm512_loadu_si512(Rays[s].data());
    const __m512i g   = _mm512_permutex2var_epi8(bv, idx, _mm512_set1_epi8(char(OFFBOARD)));
    __mmask64     k   = _mm512_test_epi8_mask(g, g);
    if (skip != SQ_NONE)
        k &= ~_mm512_cmpeq_epi8_mask(idx, _mm512_set1_epi8(char(skip)));
    const __mmask64 first = k & ~(k - 0x0101010101010101ULL);
    const __m128i   sd    = c == WHITE
                            ? _mm_setr_epi8(0, 0, 0, char(0xF0), 0x0F, char(0xFF), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
                            : _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, char(0xF0), 0x0F, char(0xFF), 0, 0);
    // byte lane i belongs to ray i / 8: bit 1 << (i / 8)
    const __m512i DirOfLane = _mm512_setr_epi64(0x0101010101010101LL, 0x0202020202020202LL,
                                                0x0404040404040404LL, 0x0808080808080808LL,
                                                0x1010101010101010LL, 0x2020202020202020LL,
                                                0x4040404040404040LL, (long long) 0x8080808080808080ULL);
    return _mm512_mask_test_epi8_mask(first, _mm512_shuffle_epi8(_mm512_broadcast_i32x4(sd), g), DirOfLane);
}

// Whether a knight, pawn or king of colour c attacks s on the board bv
inline bool stepper_attacks_simd(const BoardVec& bv, Color c, Square s) {
    const __m512i G = _mm512_permutex2var_epi8(bv, _mm512_loadu_si512(StepIdx[s].data()),
                                               _mm512_set1_epi8(char(OFFBOARD)));
    return _mm512_cmpeq_epi8_mask(G, _mm512_loadu_si512(StepAttacker[c].data()));
}
#endif

#ifdef MB_SIMD
// RayLaneOf[s][t]: the lane of square t in the 64-byte Rays[s] (8 * direction
// + distance - 1), or 0x40 when t is not on a line through s. Used as the
// index of a byte permute that maps per-lane values of a ray gather back to
// squares (0x40: bit 6 picks the second table, which is zero; vpermi2b reads
// only bits 0-6 of an index, so 0x80 would read lane 0).
alignas(64) inline constexpr auto RayLaneOf = []() {
    std::array<std::array<u8, SQUARE_NB>, SQUARE_NB> t{};
    for (int s = 0; s < 64; ++s)
    {
        for (int i = 0; i < 64; ++i)
            t[s][i] = 0x40;
        for (int d = 0; d < DIR_NB; ++d)
            for (int i = 0; i < 8 && Rays[s][d][i] != RAY_END; ++i)
                t[s][Rays[s][d][i]] = u8(8 * d + i);
    }
    return t;
}();

// Stockfish's check squares as one 64-byte table: out[s] has bit 1 << pt
// when a piece of type pt and colour c placed on s would attack the king on
// ksq, with the occupancy of board bv. Sliders: the ray gather from the king,
// every lane up to and including each ray's front gets the ray's slider bits
// (rook + queen on rays 0-3, bishop + queen on rays 4-7), mapped back to
// squares by one permute; knights and pawns from StepCheck.
inline void check_squares_simd(const __m512i& bv, Color c, Square ksq, u8* out) {
    const __m512i   idx   = _mm512_loadu_si512(Rays[ksq].data());
    const __m512i   g     = _mm512_permutex2var_epi8(bv, idx, _mm512_set1_epi8(char(OFFBOARD)));
    const __mmask64 k     = _mm512_test_epi8_mask(g, g);
    const __mmask64 first = k & ~(k - 0x0101010101010101ULL);
    const __mmask64 upto  = first | (first - 0x0101010101010101ULL);
    constexpr long long RQ = 0x0101010101010101LL * ((1 << ROOK) | (1 << QUEEN));
    constexpr long long BQ = 0x0101010101010101LL * ((1 << BISHOP) | (1 << QUEEN));
    const __m512i vals = _mm512_maskz_mov_epi8(upto, _mm512_setr_epi64(RQ, RQ, RQ, RQ, BQ, BQ, BQ, BQ));
    const __m512i sq   = _mm512_permutex2var_epi8(vals, _mm512_load_si512(RayLaneOf[ksq].data()),
                                                  _mm512_setzero_si512());
    _mm512_storeu_si512(out, _mm512_or_si512(sq, _mm512_loadu_si512(StepCheck[c][ksq].data())));
}

// StepLesser[c][s]: a 64-byte vector with PAWN on the squares a pawn of colour
// c on s attacks, else 7; StepLesser[2][s]: KNIGHT on the squares a knight on
// s attacks, else 7 (for Position::lesser_threats: a min with it adds the
// piece's attacks)
// StepLesser[3][s]: KING on the squares a king on s attacks, else 7;
// StepLesser[4][s]: all 7 (both used by piece_attack_mask for the attack table).
alignas(64) inline constexpr auto StepLesser = []() {
    std::array<std::array<std::array<u8, SQUARE_NB>, SQUARE_NB>, 5> t{};
    for (int s = 0; s < 64; ++s)
    {
        for (int i = 0; i < 64; ++i)
            t[0][s][i] = t[1][s][i] = t[2][s][i] = t[3][s][i] = t[4][s][i] = 7;
        for (int n = 0; KingTo[s][n] >= 0; ++n)
            t[3][s][KingTo[s][n]] = KING;
        for (int c = 0; c < 2; ++c)
            for (int n = 0; PawnAttTo[c][s][n] >= 0; ++n)
                t[c][s][PawnAttTo[c][s][n]] = PAWN;
        for (int n = 0; KnightTo[s][n] >= 0; ++n)
            t[2][s][KnightTo[s][n]] = KNIGHT;
    }
    return t;
}();

// The squares a piece pc on s attacks on the board bv (the attack table,
// Position::attacks), as a 64-bit mask over the square lanes of a vector: a
// SIMD predicate that lives only in registers while the table is updated (the
// table itself is a per-square array). Steppers: one compare of their
// StepLesser vector. Sliders: the ray gather of fronts(), every lane up to
// and including each front of the piece's own directions, mapped back to
// squares by the RayLaneOf permute.
// Branch-free: every piece does both parts, the stepper part reads an
// all-7 vector for sliders (StepLesser[4]) and the slider part keeps no
// direction for steppers (AttDirs 0), so the piece type costs no branch
// mispredictions.
// Per piece code: the StepLesser kind (white pawn 0, black pawn 1, knight 2,
// king 3, slider 4) and the slider's ray lanes (rook rays 0-3, bishop 4-7)
inline constexpr u8 AttStepKind[PIECE_NB] = {4, 0, 2, 4, 4, 4, 3, 4, 4, 1, 2, 4, 4, 4, 3, 4};
inline constexpr u64 AttDirs[PIECE_NB] = {
  0, 0, 0, 0xFFFFFFFF00000000ULL, 0x00000000FFFFFFFFULL, ~0ULL, 0, 0,
  0, 0, 0, 0xFFFFFFFF00000000ULL, 0x00000000FFFFFFFFULL, ~0ULL, 0, 0};

inline u64 piece_attack_mask(const __m512i& bv, Piece pc, Square s) {
    const u64       step  = _mm512_cmpneq_epi8_mask(_mm512_load_si512(StepLesser[AttStepKind[pc]][s].data()),
                                                    _mm512_set1_epi8(7));
    const __m512i   idx   = _mm512_loadu_si512(Rays[s].data());
    const __m512i   g     = _mm512_permutex2var_epi8(bv, idx, _mm512_set1_epi8(char(OFFBOARD)));
    const __mmask64 k     = _mm512_test_epi8_mask(g, g);
    const __mmask64 first = k & ~(k - 0x0101010101010101ULL);
    const __mmask64 upto  = (first | (first - 0x0101010101010101ULL)) & AttDirs[pc];
    const __m512i   sqv   = _mm512_permutex2var_epi8(_mm512_movm_epi8(upto), _mm512_load_si512(RayLaneOf[s].data()),
                                                     _mm512_setzero_si512());
    return step | _mm512_test_epi8_mask(sqv, sqv);
}
#endif

// True when a, b and c lie on one rank, file or diagonal (a != b, a != c)
inline bool on_line(Square a, Square b, Square c) {
    return LineId[a][b] >= 0 && LineId[a][b] == LineId[a][c];
}

// Whether a pawn of colour c on square from attacks square to
constexpr bool pawn_attacks(Color c, Square from, Square to) {
    int df = int(to % 8) - int(from % 8);
    return (df == 1 || df == -1) && int(to) - int(from) == (c == WHITE ? 8 : -8) + df;
}

// Whether a piece of type pt on from attacks to on an EMPTY board
// (Stockfish's PseudoAttacks; pawns need a colour, use pawn_attacks()).
constexpr bool pseudo_attacks(PieceType pt, Square from, Square to) {
    if (from == to)
        return false;
    switch (pt)
    {
    case KNIGHT :
        return StepFlags[from][to] & STEP_KNIGHT;
    case KING :
        return StepFlags[from][to] & STEP_KING;
    case BISHOP :
        return DirTo[from][to] >= 4;
    case ROOK :
        return DirTo[from][to] >= 0 && DirTo[from][to] < 4;
    case QUEEN :
        return DirTo[from][to] >= 0;
    default :
        return false;
    }
}

// Number of squares a piece of type pt attacks from s on an empty board
constexpr int pseudo_attack_count(PieceType pt, Square s) {
    int n = 0;
    for (int t = 0; t < 64; ++t)
        n += pseudo_attacks(pt, s, Square(t));
    return n;
}

constexpr int edge_distance(File f) { return f < FILE_H - f ? int(f) : int(FILE_H - f); }

}  // namespace Stockfish::Mailbox

#endif  // #ifndef MAILBOX_H_INCLUDED
