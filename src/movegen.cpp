/*
  Stockfish, a UCI chess playing engine derived from Glaurung 2.1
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

// SfMailbox move generator. Pieces are taken from the piece lists, targets are
// found by walking the mailbox: step tables for pawns, knights and the king,
// rays for sliders (stop at the first occupied square). It produces exactly
// the same move SETS as Stockfish 19 for each GenType; only the order differs.
// Building with -DMB_CANONICAL_ORDER sorts every list by raw move value (the
// same flag exists in baseline/), which makes both engines search the very
// same tree, so their bench node counts must be equal.

#include "movegen.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <initializer_list>

#include "bitops.h"
#include "mailbox.h"
#include "position.h"

#if defined(MB_SIMD) && !defined(MB_NO_SQORDER)
    #define MB_SQORDER 1
#endif

namespace Stockfish {

using namespace Mailbox;

namespace {

template<GenType Type, bool Enemy>
Move* make_promotions(Move* moveList, Square from, Square to) {

    constexpr bool all = Type == EVASIONS || Type == NON_EVASIONS;

    if constexpr (Type == CAPTURES || all)
        *moveList++ = Move::make<PROMOTION>(from, to, QUEEN);

    if constexpr ((Type == CAPTURES && Enemy) || (Type == QUIETS && !Enemy) || all)
    {
        *moveList++ = Move::make<PROMOTION>(from, to, ROOK);
        *moveList++ = Move::make<PROMOTION>(from, to, BISHOP);
        *moveList++ = Move::make<PROMOTION>(from, to, KNIGHT);
    }

    return moveList;
}

template<Color Us, GenType Type>
Move* generate_pawn_moves(const Position& pos, Move* moveList, const u8* evTarget) {

    constexpr Color     Them = ~Us;
    constexpr Direction Up   = pawn_push(Us);
    constexpr Piece     OurP = make_piece(Us, PAWN);

    const Square* pawns = pos.squares(OurP);
    const int     n     = pos.count(OurP);
    const Square  chk   = Type == EVASIONS ? pos.checker_sq(0) : SQ_NONE;

    // An enemy piece that may be captured (SF: enemies = checkers() for evasions)
    auto enemy = [&](Square t) {
        if constexpr (Type == EVASIONS)
            return t == chk;
        else
            return pos.piece_on(t) != NO_PIECE && color_of(pos.piece_on(t)) == Them;
    };

#ifdef MB_SIMD
    // SIMD mailbox, every GenType but EVASIONS: all pawns not on the 7th rank
    // at once. The pawn squares (piece list, at most 8) sit in byte lanes; the
    // board is gathered at the push and capture targets (byte permutes), lane
    // masks select the moves, and each kind of move (push, double push,
    // capture left, capture right) is written with one compress and one masked
    // store. Promotions and en passant are left to the scalar code below.
    unsigned r7 = 0;  // lanes of the pawns on the 7th rank
    if constexpr (Type != EVASIONS)
    {
        const __m512i  B     = _mm512_loadu_si512(pos.raw_board());
        const __m128i  from  = _mm_loadl_epi64((const __m128i*) pawns);
        const unsigned valid = (1u << n) - 1;
        const __m128i  rank  = _mm_srli_epi16(_mm_and_si128(from, _mm_set1_epi8(0x38)), 3);  // 0..7
        const __m128i  file  = _mm_and_si128(from, _mm_set1_epi8(7));
        r7 = _mm_cmpeq_epi8_mask(rank, _mm_set1_epi8(Us == WHITE ? 6 : 1)) & valid;
        const unsigned norm = valid & ~r7;
        // the move from -> from as 16 bits (from << 6 | from); adding delta
        // gives the move to from + delta (no carry: the target is on the board)
        const __m128i  from16 = _mm_or_si128(_mm_slli_epi16(_mm_cvtepu8_epi16(from), 6), _mm_cvtepu8_epi16(from));

        // board content at from + delta, as byte lanes (indices taken mod 64;
        // lanes whose target is off the board are masked out by the caller)
        auto at = [&](int delta) {
            return _mm512_castsi512_si128(_mm512_permutexvar_epi8(
              _mm512_castsi128_si512(_mm_add_epi8(from, _mm_set1_epi8(char(delta)))), B));
        };
        auto emit = [&](int delta, unsigned m) {
            const __m128i mv  = _mm_add_epi16(from16, _mm_set1_epi16(short(delta)));
            const int     cnt = __builtin_popcount(m);
            _mm_mask_storeu_epi16(moveList, __mmask8((1u << cnt) - 1), _mm_maskz_compress_epi16(__mmask8(m), mv));
            moveList += cnt;
        };
        auto enemyMask = [&](__m128i x) {
            const unsigned blk = _mm_test_epi8_mask(x, _mm_set1_epi8(8));
            return Us == WHITE ? blk : _mm_test_epi8_mask(x, x) & ~blk;
        };

        if constexpr (Type != CAPTURES)
        {
            const unsigned single = norm & _mm_cmpeq_epi8_mask(at(Up), _mm_setzero_si128());
            const unsigned dbl    = single & _mm_cmpeq_epi8_mask(rank, _mm_set1_epi8(Us == WHITE ? 1 : 6))
                               & _mm_cmpeq_epi8_mask(at(2 * Up), _mm_setzero_si128());
            emit(Up, single);
            emit(2 * Up, dbl);
        }
        if constexpr (Type == CAPTURES || Type == NON_EVASIONS)
        {
            // towards file A (Up - 1) and towards file H (Up + 1)
            const unsigned notA = ~_mm_cmpeq_epi8_mask(file, _mm_setzero_si128());
            const unsigned notH = ~_mm_cmpeq_epi8_mask(file, _mm_set1_epi8(7));
            emit(Up - 1, norm & notA & enemyMask(at(Up - 1)));
            emit(Up + 1, norm & notH & enemyMask(at(Up + 1)));
        }
    }
#endif

    for (int i = 0; i < n; ++i)
    {
#ifdef MB_SIMD
        if (Type != EVASIONS && !((r7 >> i) & 1))
            continue;  // done above
#endif
        const Square from = pawns[i];
        const Square to   = from + Up;

        if (relative_rank(Us, from) == RANK_7)
        {
            // Promotions and underpromotions
            for (const i8* t = PawnAttTo[Us][from].data(); *t >= 0; ++t)
                if (enemy(Square(*t)))
                    moveList = make_promotions<Type, true>(moveList, from, Square(*t));

            if (pos.empty(to) && (Type != EVASIONS || evTarget[to]))
                moveList = make_promotions<Type, false>(moveList, from, to);
            continue;
        }

        // Single and double pawn pushes, no promotions
        if constexpr (Type != CAPTURES)
        {
            if (pos.empty(to))
            {
                if (Type != EVASIONS || evTarget[to])
                    *moveList++ = Move(from, to);

                if (relative_rank(Us, from) == RANK_2 && pos.empty(to + Up)
                    && (Type != EVASIONS || evTarget[to + Up]))
                    *moveList++ = Move(from, to + Up);
            }
        }

        // Standard captures
        if constexpr (Type == CAPTURES || Type == EVASIONS || Type == NON_EVASIONS)
            for (const i8* t = PawnAttTo[Us][from].data(); *t >= 0; ++t)
                if (enemy(Square(*t)))
                    *moveList++ = Move(from, Square(*t));
    }

    // En passant captures
    if constexpr (Type == CAPTURES || Type == EVASIONS || Type == NON_EVASIONS)
    {
        const Square ep = pos.ep_square();
        if (ep != SQ_NONE)
        {
            assert(rank_of(ep) == relative_rank(Us, RANK_6));

            // An en passant capture cannot resolve a discovered check
            // SF: if (Type == EVASIONS && (target & (ep + Up))) return
            if (Type == EVASIONS && evTarget[ep + Up])
                return moveList;

            // SF: pawnsNotOn7 & attacks_bb<PAWN>(ep, Them)
            for (const i8* t = PawnAttTo[Them][ep].data(); *t >= 0; ++t)
                if (pos.piece_on(Square(*t)) == OurP)
                    *moveList++ = Move::make<EN_PASSANT>(Square(*t), ep);
        }
    }

    return moveList;
}

#ifdef MB_SIMD
// Stepper moves (knight: StepIdx lanes 0-7, king: lanes 16-23, see mailbox.h)
// with the SIMD mailbox, for every GenType but EVASIONS: gather the target
// squares' contents, keep the empty ones (quiets) and/or the enemy ones
// (captures), and write the moves of a precomputed move table (the target
// squares plus from << 6) with one compress and one masked store.
template<Color Us, GenType Type, int Lane0>
inline Move* step_moves_simd(const Piece* bd, Square from, Move* moveList) {
    const __m512i   idx   = _mm512_loadu_si512(StepIdx[from].data());
    const __m512i   g     = _mm512_permutex2var_epi8(_mm512_loadu_si512(bd), idx, _mm512_set1_epi8(char(OFFBOARD)));
    const __mmask64 occ   = _mm512_test_epi8_mask(g, g);
    const __mmask64 off   = _mm512_cmpeq_epi8_mask(g, _mm512_set1_epi8(char(OFFBOARD)));
    const __mmask64 black = _mm512_test_epi8_mask(g, _mm512_set1_epi8(8));
    const __mmask64 enemy = Us == WHITE ? black : occ & ~black & ~off;
    __mmask64       t     = 0;
    if constexpr (Type == QUIETS || Type == NON_EVASIONS)
        t |= ~occ;
    if constexpr (Type == CAPTURES || Type == NON_EVASIONS)
        t |= enemy;
    unsigned m = unsigned(t >> Lane0) & 0xFF;
    if constexpr (Type == CAPTURES)
    {
        // few targets: a bit loop instead of the compress
        const i8* ts = StepIdx[from].data() + Lane0;
        for (; m; m &= m - 1)
            *moveList++ = Move(from, Square(ts[__builtin_ctz(m)]));
        return moveList;
    }
    const int n = __builtin_popcount(m);
    // the 8 target squares as 16-bit moves from 'from'
    const __m128i mv = _mm_add_epi16(
      _mm_cvtepu8_epi16(_mm_loadl_epi64((const __m128i*) (StepIdx[from].data() + Lane0))),
      _mm_set1_epi16(short(from << 6)));
    _mm_mask_storeu_epi16(moveList, __mmask8((1u << n) - 1), _mm_maskz_compress_epi16(__mmask8(m), mv));
    return moveList + n;
}
#endif

// Whether a move to square t with content x is wanted for this GenType
template<Color Us, GenType Type>
inline bool wanted(Piece x, Square t, const u8* evTarget) {
    if constexpr (Type == EVASIONS)
        return evTarget[t];
    else if constexpr (Type == CAPTURES)
        return x != NO_PIECE && color_of(x) != Us;
    else if constexpr (Type == QUIETS)
        return x == NO_PIECE;
    else
        return x == NO_PIECE || color_of(x) != Us;
}

template<Color Us, GenType Type, PieceType Pt>
Move* generate_moves(const Position& pos, Move* moveList, const u8* evTarget) {

    static_assert(Pt != KING && Pt != PAWN, "Unsupported piece type in generate_moves()");

    constexpr Piece Pc = make_piece(Us, Pt);
    const Square*   sq = pos.squares(Pc);
    const int       n  = pos.count(Pc);

    for (int i = 0; i < n; ++i)
    {
        const Square from = sq[i];

        if constexpr (Pt == KNIGHT)
        {
#ifdef MB_SIMD
            if constexpr (Type != EVASIONS)
            {
                moveList = step_moves_simd<Us, Type, 0>(pos.raw_board(), from, moveList);
                continue;
            }
#endif
            for (const i8* t = KnightTo[from].data(); *t >= 0; ++t)
                if (wanted<Us, Type>(pos.piece_on(Square(*t)), Square(*t), evTarget))
                    *moveList++ = Move(from, Square(*t));
        }
        else
        {
            constexpr int d0 = Pt == BISHOP ? 4 : 0;
            constexpr int d1 = Pt == ROOK ? 4 : 8;

            const Piece* bd = pos.raw_board();
#ifdef MB_SIMD
            if constexpr (Type != EVASIONS)
            {
                // SIMD mailbox (see fronts() in mailbox.h): gather the board
                // along the 8 rays, keep the empty lanes before each front
                // (quiet targets) and the fronts holding an enemy (captures),
                // pack the target squares with compress and write the moves
                // with one masked store.
                static_assert(sizeof(Move) == 2);
                const __m512i   idx = _mm512_loadu_si512(Rays[from].data());
                const __m512i   g   = _mm512_permutex2var_epi8(
                  _mm512_loadu_si512(bd), idx, _mm512_set1_epi8(char(OFFBOARD)));
                const __mmask64 k     = _mm512_test_epi8_mask(g, g);
                const __mmask64 first = k & ~(k - 0x0101010101010101ULL);
                const __mmask64 black = _mm512_test_epi8_mask(g, _mm512_set1_epi8(8));
                const __mmask64 enemy =
                  Us == WHITE ? black
                              : k & ~black & ~_mm512_cmpeq_epi8_mask(g, _mm512_set1_epi8(char(OFFBOARD)));
                constexpr u64 dirs = Pt == ROOK   ? 0x00000000FFFFFFFFULL
                                   : Pt == BISHOP ? 0xFFFFFFFF00000000ULL
                                                  : ~0ULL;
                __mmask64 t = 0;
                if constexpr (Type == QUIETS || Type == NON_EVASIONS)
                    t |= (first - 0x0101010101010101ULL) & dirs;  // lanes before the front
                if constexpr (Type == CAPTURES || Type == NON_EVASIONS)
                    t |= first & enemy & dirs;
                if constexpr (Type == CAPTURES)
                {
                    // At most 8 targets, usually 0-2: a bit loop reading the
                    // squares from Rays[] is cheaper than the compress
                    const i8* rs = Rays[from][0].data();
                    for (; t; t &= t - 1)
                        *moveList++ = Move(from, Square(rs[__builtin_ctzll(t)]));
                    continue;
                }
                const int     n  = __builtin_popcountll(t);  // at most 27
                const __m512i sq = _mm512_maskz_compress_epi8(t, idx);
                const __m512i mv = _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm512_castsi512_si256(sq)),
                                                    _mm512_set1_epi16(short(from << 6)));
                _mm512_mask_storeu_epi16(moveList, __mmask32((1ULL << n) - 1), mv);
                moveList += n;
                continue;
            }
#endif
            for (int d = d0; d < d1; ++d)
            {
                const i8* r = ray(from, d);
                for (; bd[*r] == NO_PIECE; ++r)
                    if constexpr (Type == QUIETS || Type == NON_EVASIONS)
                        *moveList++ = Move(from, Square(*r));
                    else if constexpr (Type == EVASIONS)
                    {
                        if (evTarget[*r])
                            *moveList++ = Move(from, Square(*r));
                    }
                if (*r != RAY_END && wanted<Us, Type>(bd[*r], Square(*r), evTarget))
                    *moveList++ = Move(from, Square(*r));
            }
        }
    }

    return moveList;
}


template<Color Us, GenType Type>
Move* generate_all(const Position& pos, Move* moveList) {

    static_assert(Type != LEGAL, "Unsupported type in generate_all()");

    const Square ksq = pos.square<KING>(Us);

    // For evasions: the squares between the king and the checker, plus the
    // checker (SF: target = between_bb(ksq, lsb(checkers())))
    u8  evBuf[SQUARE_NB];
    u8* evTarget = nullptr;

    // Skip generating non-king moves when in double check
    if (Type != EVASIONS || pos.checkers() == 1)
    {
        if constexpr (Type == EVASIONS)
        {
            std::memset(evBuf, 0, sizeof(evBuf));
            const Square chk = pos.checker_sq(0);
            evBuf[chk]       = 1;
            const int d      = DirTo[ksq][chk];
            if (d >= 0)
                for (const i8* r = ray(ksq, d); *r != chk; ++r)
                    evBuf[*r] = 1;
            evTarget = evBuf;
        }

        moveList = generate_pawn_moves<Us, Type>(pos, moveList, evTarget);
        moveList = generate_moves<Us, Type, KNIGHT>(pos, moveList, evTarget);
        moveList = generate_moves<Us, Type, BISHOP>(pos, moveList, evTarget);
        moveList = generate_moves<Us, Type, ROOK>(pos, moveList, evTarget);
        moveList = generate_moves<Us, Type, QUEEN>(pos, moveList, evTarget);
    }

    // King moves. SF: attacks_bb<KING>(ksq) & (Type == EVASIONS ? ~pieces(Us) : target)
#ifdef MB_SIMD
    if constexpr (Type != EVASIONS)
        moveList = step_moves_simd<Us, Type, 16>(pos.raw_board(), ksq, moveList);
    else
#endif
    for (const i8* t = KingTo[ksq].data(); *t >= 0; ++t)
    {
        const Piece x = pos.piece_on(Square(*t));
        bool        ok;
        if constexpr (Type == EVASIONS)
            ok = x == NO_PIECE || color_of(x) != Us;
        else
            ok = wanted<Us, Type>(x, Square(*t), nullptr);
        if (ok)
            *moveList++ = Move(ksq, Square(*t));
    }

    if ((Type == QUIETS || Type == NON_EVASIONS) && pos.can_castle(Us & ANY_CASTLING))
        for (CastlingRights cr : {Us & KING_SIDE, Us & QUEEN_SIDE})
            if (!pos.castling_impeded(cr) && pos.can_castle(cr))
                *moveList++ = Move::make<CASTLING>(ksq, pos.castling_rook_square(cr));

    return moveList;
}

#ifdef MB_SQORDER
// Square-order generator (docs/sqorder.md): Stockfish 19's generator and its
// move order, with the mailbox's own means. Sets of squares are made in
// registers from the board (one compare of the 64 board bytes) and from the
// ray / step gathers of the mailbox, turned into squares by the lane tables
// RayLaneOf / StepLaneOf (mailbox.h); no bitboard tables. The pieces are taken
// in square order and every piece's targets in square order, as Stockfish
// pops its bitboards, so the release build searches Stockfish 19's tree.
// The moves are written with Stockfish's AVX-512 "splat" stores.
namespace Sq {

using BB = u64;

inline BB sq_bb(Square s) { return 1ULL << s; }

// Sets made from the board register
struct View {
    __m512i bv;
    BB      occ, col[COLOR_NB];
    explicit View(const Piece* bd) {
        bv         = _mm512_loadu_si512(bd);
        occ        = _mm512_test_epi8_mask(bv, bv);
        col[BLACK] = _mm512_test_epi8_mask(bv, _mm512_set1_epi8(8));
        col[WHITE] = occ & ~col[BLACK];
    }
    BB pieces(Color c, PieceType pt) const {
        return _mm512_cmpeq_epi8_mask(bv, _mm512_set1_epi8(char(make_piece(c, pt))));
    }
};

// The squares a piece of type pt on s attacks (not a pawn)
template<PieceType Pt>
inline BB attacks(const View& v, Square s) {
    if constexpr (Pt == KNIGHT)
        return lanes_to_squares(0xFFULL, StepLaneOf[0][s].data());
    else if constexpr (Pt == KING)
        return lanes_to_squares(0xFFULL << 16, StepLaneOf[1][s].data());
    else if constexpr (Pt == BISHOP)
        return slider_squares(v.bv, s, 0xFFFFFFFF00000000ULL);
    else if constexpr (Pt == ROOK)
        return slider_squares(v.bv, s, 0x00000000FFFFFFFFULL);
    else
        return slider_squares(v.bv, s, ~0ULL);
}

constexpr BB Rank2 = 0xFF00ULL, Rank3 = 0xFF0000ULL, Rank6 = 0xFF0000000000ULL,
             Rank7 = 0xFF000000000000ULL;
constexpr BB FileA = 0x0101010101010101ULL, FileH = FileA << 7;

template<Direction D>
constexpr BB shift(BB b) {
    return D == NORTH         ? b << 8
         : D == SOUTH         ? b >> 8
         : D == NORTH_EAST    ? (b & ~FileH) << 9
         : D == NORTH_WEST    ? (b & ~FileA) << 7
         : D == SOUTH_EAST    ? (b & ~FileH) >> 7
         : D == SOUTH_WEST    ? (b & ~FileA) >> 9
                              : 0;
}

template<Direction offset>
inline Move* splat_pawn_moves(Move* moveList, BB to_bb) {
    const __m128i toSquares =
      _mm_cvtepi8_epi16(_mm512_castsi512_si128(_mm512_maskz_compress_epi8(to_bb, AllSquares)));
    const __m128i fromSquares = _mm_subs_epi16(toSquares, _mm_set1_epi16(offset));
    const __m128i moves       = _mm_or_si128(_mm_slli_epi16(fromSquares, Move::FromSqShift),
                                             _mm_slli_epi16(toSquares, Move::ToSqShift));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(moveList), moves);
    return moveList + popcount(to_bb);
}

inline Move* splat_moves(Move* moveList, Square from, BB to_bb) {
    const __m512i fromVec = _mm512_set1_epi16(Move(from, SQUARE_ZERO).raw());
    const __m512i toSquares =
      _mm512_cvtepi8_epi16(_mm512_castsi512_si256(_mm512_maskz_compress_epi8(to_bb, AllSquares)));
    const __m512i moves = _mm512_or_si512(fromVec, _mm512_slli_epi16(toSquares, Move::ToSqShift));
    _mm512_storeu_si512(moveList, moves);
    return moveList + popcount(to_bb);
}

template<GenType Type, Direction D, bool Enemy>
Move* make_promotions(Move* moveList, [[maybe_unused]] Square to) {

    constexpr bool          all  = Type == EVASIONS || Type == NON_EVASIONS;
    [[maybe_unused]] Square from = to - D;

    if constexpr (Type == CAPTURES || all)
        *moveList++ = Move::make<PROMOTION>(from, to, QUEEN);

    if constexpr ((Type == CAPTURES && Enemy) || (Type == QUIETS && !Enemy) || all)
    {
        *moveList++ = Move::make<PROMOTION>(from, to, ROOK);
        *moveList++ = Move::make<PROMOTION>(from, to, BISHOP);
        *moveList++ = Move::make<PROMOTION>(from, to, KNIGHT);
    }
    return moveList;
}

template<Color Us, GenType Type>
Move* pawn_moves(const Position& pos, const View& v, Move* moveList, BB target, BB checkers) {

    constexpr Color     Them     = ~Us;
    constexpr BB        TRank7BB = (Us == WHITE ? Rank7 : Rank2);
    constexpr BB        TRank3BB = (Us == WHITE ? Rank3 : Rank6);
    constexpr Direction Up       = pawn_push(Us);
    constexpr Direction UpRight  = (Us == WHITE ? NORTH_EAST : SOUTH_WEST);
    constexpr Direction UpLeft   = (Us == WHITE ? NORTH_WEST : SOUTH_EAST);

    const BB emptySquares = ~v.occ;
    const BB enemies      = Type == EVASIONS ? checkers : v.col[Them];

    const BB pawns       = v.pieces(Us, PAWN);
    const BB pawnsOn7    = pawns & TRank7BB;
    const BB pawnsNotOn7 = pawns & ~TRank7BB;

    if constexpr (Type != CAPTURES)
    {
        BB b1 = shift<Up>(pawnsNotOn7) & emptySquares;
        BB b2 = shift<Up>(b1 & TRank3BB) & emptySquares;

        if constexpr (Type == EVASIONS)
        {
            b1 &= target;
            b2 &= target;
        }
        moveList = splat_pawn_moves<Up>(moveList, b1);
        moveList = splat_pawn_moves<Up + Up>(moveList, b2);
    }

    if (pawnsOn7)
    {
        BB b1 = shift<UpRight>(pawnsOn7) & enemies;
        BB b2 = shift<UpLeft>(pawnsOn7) & enemies;
        BB b3 = shift<Up>(pawnsOn7) & emptySquares;

        if constexpr (Type == EVASIONS)
            b3 &= target;

        while (b1)
            moveList = make_promotions<Type, UpRight, true>(moveList, Square(pop_lsb(b1)));
        while (b2)
            moveList = make_promotions<Type, UpLeft, true>(moveList, Square(pop_lsb(b2)));
        while (b3)
            moveList = make_promotions<Type, Up, false>(moveList, Square(pop_lsb(b3)));
    }

    if constexpr (Type == CAPTURES || Type == EVASIONS || Type == NON_EVASIONS)
    {
        BB b1 = shift<UpRight>(pawnsNotOn7) & enemies;
        BB b2 = shift<UpLeft>(pawnsNotOn7) & enemies;

        moveList = splat_pawn_moves<UpRight>(moveList, b1);
        moveList = splat_pawn_moves<UpLeft>(moveList, b2);

        if (pos.ep_square() != SQ_NONE)
        {
            // An en passant capture cannot resolve a discovered check
            if (Type == EVASIONS && (target & sq_bb(pos.ep_square() + Up)))
                return moveList;

            b1 = 0;
            for (const i8* t = PawnAttTo[Them][pos.ep_square()].data(); *t >= 0; ++t)
                b1 |= sq_bb(Square(*t));
            b1 &= pawnsNotOn7;
            while (b1)
                *moveList++ = Move::make<EN_PASSANT>(Square(pop_lsb(b1)), pos.ep_square());
        }
    }
    return moveList;
}

template<Color Us, PieceType Pt>
Move* piece_moves(const View& v, Move* moveList, BB target) {
    BB bb = v.pieces(Us, Pt);
    while (bb)
    {
        const Square from = Square(pop_lsb(bb));
        moveList          = splat_moves(moveList, from, attacks<Pt>(v, from) & target);
    }
    return moveList;
}

template<Color Us, GenType Type>
Move* generate_all(const Position& pos, Move* moveList) {

    const View         v(pos.raw_board());
    const Square       ksq = pos.square<KING>(Us);
    BB                 checkers = 0;

    if (Type != EVASIONS || pos.checkers() == 1)
    {
        BB target;
        if constexpr (Type == EVASIONS)
        {
            const Square chk = pos.checker_sq(0);
            checkers         = sq_bb(chk);
            // Stockfish's between_bb(ksq, chk): the squares between, plus chk
            target           = sq_bb(chk);
            const int d      = DirTo[ksq][chk];
            if (d >= 0)
                for (const i8* r = ray(ksq, d); *r != chk; ++r)
                    target |= sq_bb(Square(*r));
        }
        else
            target = Type == NON_EVASIONS ? ~v.col[Us] : Type == CAPTURES ? v.col[~Us] : ~v.occ;

        moveList = pawn_moves<Us, Type>(pos, v, moveList, target, checkers);
        moveList = piece_moves<Us, KNIGHT>(v, moveList, target);
        moveList = piece_moves<Us, BISHOP>(v, moveList, target);
        moveList = piece_moves<Us, ROOK>(v, moveList, target);
        moveList = piece_moves<Us, QUEEN>(v, moveList, target);
    }

    const BB kt = Type == EVASIONS     ? ~v.col[Us]
                : Type == NON_EVASIONS ? ~v.col[Us]
                : Type == CAPTURES     ? v.col[~Us]
                                       : ~v.occ;
    moveList = splat_moves(moveList, ksq, attacks<KING>(v, ksq) & kt);

    if ((Type == QUIETS || Type == NON_EVASIONS) && pos.can_castle(Us & ANY_CASTLING))
        for (CastlingRights cr : {Us & KING_SIDE, Us & QUEEN_SIDE})
            if (!pos.castling_impeded(cr) && pos.can_castle(cr))
                *moveList++ = Move::make<CASTLING>(ksq, pos.castling_rook_square(cr));

    return moveList;
}

}  // namespace Sq
#endif  // MB_SQORDER

}  // namespace


// <CAPTURES>     Generates all pseudo-legal captures plus queen promotions
// <QUIETS>       Generates all pseudo-legal non-captures and underpromotions
// <EVASIONS>     Generates all pseudo-legal check evasions
// <NON_EVASIONS> Generates all pseudo-legal captures and non-captures
//
// Returns a pointer to the end of the move list.
template<GenType Type>
Move* generate(const Position& pos, Move* moveList) {

    static_assert(Type != LEGAL, "Unsupported type in generate()");
    assert((Type == EVASIONS) == bool(pos.checkers()));

    Color us   = pos.side_to_move();
#ifdef MB_SQORDER
    Move* last = us == WHITE ? Sq::generate_all<WHITE, Type>(pos, moveList)
                             : Sq::generate_all<BLACK, Type>(pos, moveList);
#else
    Move* last = us == WHITE ? generate_all<WHITE, Type>(pos, moveList)
                             : generate_all<BLACK, Type>(pos, moveList);
#endif
#ifdef MB_CANONICAL_ORDER
    std::sort(moveList, last, [](Move a, Move b) { return a.raw() < b.raw(); });
#endif
    return last;
}

// Explicit template instantiations
template Move* generate<CAPTURES>(const Position&, Move*);
template Move* generate<QUIETS>(const Position&, Move*);
template Move* generate<EVASIONS>(const Position&, Move*);
template Move* generate<NON_EVASIONS>(const Position&, Move*);


// generate<LEGAL> generates all the legal moves in the given position

template<>
Move* generate<LEGAL>(const Position& pos, Move* moveList) {

    Color  us  = pos.side_to_move();
    Square ksq = pos.square<KING>(us);
    Move*  cur = moveList;

    moveList =
      pos.checkers() ? generate<EVASIONS>(pos, moveList) : generate<NON_EVASIONS>(pos, moveList);
    while (cur != moveList)
        if ((pos.is_blocker(us, cur->from_sq()) || cur->from_sq() == ksq
             || cur->type_of() == EN_PASSANT)
            && !pos.legal(*cur))
            *cur = *(--moveList);
        else
            ++cur;

    return moveList;
}

}  // namespace Stockfish
