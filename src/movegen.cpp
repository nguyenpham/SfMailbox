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
#include <array>
#include <cassert>
#include <cstring>
#include <initializer_list>

#include "mailbox.h"
#include "position.h"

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


#if defined(MB_SIMD) && !defined(MB_NO_ATT) && !defined(MB_ATT_T)
// Quiet moves of the knights, bishops, rooks, queens and the king from the
// attack table: a piece's targets are the empty squares whose entry has its
// slot bit (two 16-bit lane tests), packed with one compress of the square
// numbers and written with one masked store.
template<Color Us, GenType Type>
Move* pieces_from_table(const Position& pos, Move* moveList) {
    alignas(64) static constexpr auto Iota = []() {
        std::array<u8, 64> t{};
        for (int i = 0; i < 64; ++i)
            t[i] = u8(i);
        return t;
    }();
    const u16*    att   = pos.attacks(Us);
    const __m512i lo    = _mm512_load_si512(att), hi = _mm512_load_si512(att + 32);
    const __m512i bv    = _mm512_loadu_si512(pos.raw_board());
    const u64     empty = _mm512_testn_epi8_mask(bv, bv);
    const u64     black = _mm512_test_epi8_mask(bv, _mm512_set1_epi8(8));
    // QUIETS: the empty squares; CAPTURES: the enemy pieces
    const u64     want  = Type == QUIETS ? empty : Us == WHITE ? black : ~empty & ~black;
    const __m512i iota  = _mm512_load_si512(Iota.data());
    for (PieceType pt : {KNIGHT, BISHOP, ROOK, QUEEN, KING})
    {
        const Piece   pc = make_piece(Us, pt);
        const Square* sq = pos.squares(pc);
        for (int i = 0, n = pos.count(pc); i < n; ++i)
        {
            const Square  from = sq[i];
            const __m512i bit  = _mm512_set1_epi16(short(1 << pos.slot_of(from)));
            const u64     t    = (u64(_mm512_test_epi16_mask(lo, bit)) | u64(_mm512_test_epi16_mask(hi, bit)) << 32)
                           & want;
            if constexpr (Type == CAPTURES)
            {
                // usually 0-2 targets: a bit loop
                for (u64 x = t; x; x &= x - 1)
                    *moveList++ = Move(from, Square(__builtin_ctzll(x)));
                continue;
            }
            const int     k    = __builtin_popcountll(t);
            const __m512i tos  = _mm512_maskz_compress_epi8(t, iota);
            const __m512i mv   = _mm512_add_epi16(_mm512_cvtepu8_epi16(_mm512_castsi512_si256(tos)),
                                                  _mm512_set1_epi16(short(from << 6)));
            _mm512_mask_storeu_epi16(moveList, __mmask32((1ULL << k) - 1), mv);
            moveList += k;
        }
    }
    return moveList;
}
#endif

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
#if !defined(MB_NO_ATT) && defined(MB_ATT_EVASIONS)
        if constexpr (Type == EVASIONS)
        {
            // Attack table (in check it is always there: the checkers come
            // from it): the knights, bishops, rooks and queens that can go to
            // a target square are the ones attacking it (for an empty square
            // an attack is a move; the checker's square is a capture)
            const u16  pieces = pos.slots(Us) & ~pos.slots(Us, PAWN) & ~pos.slots(Us, KING);
            const Square chk  = pos.checker_sq(0);
            const int    d    = DirTo[ksq][chk];
            auto add = [&](Square t) {
                if (const u16 a = pos.attackers_mask(Us, t) & pieces)
                {
                    Square    sq[16];
                    const int n = pos.slot_squares(Us, a, sq);
                    for (int i = 0; i < n; ++i)
                        *moveList++ = Move(sq[i], t);
                }
            };
            add(chk);
            if (d >= 0)
                for (const i8* r = ray(ksq, d); *r != chk; ++r)
                    add(Square(*r));
        }
        else
#endif
#if defined(MB_SIMD) && !defined(MB_NO_ATT) && defined(MB_ATT_QUIETS) && !defined(MB_ATT_T)
        if constexpr (Type == QUIETS)
            moveList = pieces_from_table<Us, QUIETS>(pos, moveList);
        else
#endif
#if defined(MB_SIMD) && !defined(MB_NO_ATT) && defined(MB_ATT_CAPTURES) && !defined(MB_ATT_T)
        if constexpr (Type == CAPTURES)
            moveList = pieces_from_table<Us, CAPTURES>(pos, moveList);
        else
#endif
        {
        moveList = generate_moves<Us, Type, KNIGHT>(pos, moveList, evTarget);
        moveList = generate_moves<Us, Type, BISHOP>(pos, moveList, evTarget);
        moveList = generate_moves<Us, Type, ROOK>(pos, moveList, evTarget);
        moveList = generate_moves<Us, Type, QUEEN>(pos, moveList, evTarget);
        }
    }

    // King moves. SF: attacks_bb<KING>(ksq) & (Type == EVASIONS ? ~pieces(Us) : target)
#if defined(MB_SIMD) && !defined(MB_NO_ATT) && defined(MB_ATT_QUIETS) && !defined(MB_ATT_T)
    if constexpr (Type == QUIETS)
        ;  // done by pieces_from_table
    else
#endif
#if defined(MB_SIMD) && !defined(MB_NO_ATT) && defined(MB_ATT_CAPTURES) && !defined(MB_ATT_T)
    if constexpr (Type == CAPTURES)
        ;  // done by pieces_from_table
    else
#endif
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
    Move* last = us == WHITE ? generate_all<WHITE, Type>(pos, moveList)
                             : generate_all<BLACK, Type>(pos, moveList);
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
