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

#include "pp_3wide.h"

#include <algorithm>
#include <cassert>
#include <cstdint>

#include "full_threats.h"
#include "../../misc.h"
#include "../../position.h"
#include "../../types.h"
#include "../nnue_common.h"

namespace Stockfish::Eval::NNUE::Features {

constexpr IndexType make_pawn_id(Color color, Square square) {
    assert(square >= SQ_A2 && square <= SQ_H7);
    return 48 * int(color) + square - SQ_A2;
}


sf_always_inline IndexType PP_3Wide::make_index(
  Color perspective, Color color, Square from, Square to, Color pairedColor, Square ksq) {
    const i8 orientation   = FullThreats::OrientTBL[ksq] ^ (56 * perspective);
    unsigned from_oriented = u8(from) ^ orientation;
    unsigned to_oriented   = u8(to) ^ orientation;

    Color color_oriented       = Color(color ^ perspective);
    Color pairedColor_oriented = Color(pairedColor ^ perspective);

    assert(from_oriented >= SQ_A2 && from_oriented <= SQ_H7);
    assert(to_oriented >= SQ_A2 && to_oriented <= SQ_H7);

    const IndexType idA = make_pawn_id(color_oriented, Square(from_oriented));
    const IndexType idB = make_pawn_id(pairedColor_oriented, Square(to_oriented));
    const IndexType hi  = std::max(idA, idB);
    const IndexType lo  = std::min(idA, idB);

    return hi * (hi - 1) / 2 + lo + IndexBase;
}

// SfMailbox: pawn pairs are pawns (of any colours) on ranks 2-7 within one
// file of each other. Every unordered pair is listed once (lower square first).
void PP_3Wide::append_active_indices(Color perspective, const Position& pos, IndexList& active) {
    const Square ksq   = pos.square<KING>(perspective);
    const auto&  board = pos.piece_array();

#ifdef MB_SIMD
    // SIMD mailbox: the up to 16 pawns as byte lanes (white 0-7, black 8-15);
    // for each pawn a, one compare of all lanes gives its partners b > a on
    // the same or an adjacent file.
    {
        alignas(16) u8 sqs[16];
        const int      nw = pos.count(W_PAWN), nb = pos.count(B_PAWN);
        // (each piece list has 16 entries, so the 8-byte loads stay inside it)
        const __mmask16 valid = __mmask16(((1u << nw) - 1) | (((1u << nb) - 1) << 8));
        const __m128i   v     = _mm_mask_mov_epi8(
          _mm_set1_epi8(char(0xFF)), valid,
          _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i*) pos.squares(W_PAWN)),
                             _mm_loadl_epi64((const __m128i*) pos.squares(B_PAWN))));
        _mm_store_si128((__m128i*) sqs, v);
        const __m128i   files = _mm_and_si128(v, _mm_set1_epi8(7));
        for (unsigned ai = valid; ai; ai &= ai - 1)
        {
            const int    la = __builtin_ctz(ai);
            const Square a  = Square(sqs[la]);
            // |file(b) - file(a)| <= 1  <=>  file(b) - file(a) + 1 <= 2 (unsigned)
            const __m128i  df   = _mm_sub_epi8(files, _mm_set1_epi8(char((a & 7) - 1)));
            const unsigned near = _mm_cmple_epu8_mask(df, _mm_set1_epi8(2));
            const unsigned gt   = _mm_cmpgt_epu8_mask(v, _mm_set1_epi8(char(a)));
            for (unsigned m = near & gt & valid; m; m &= m - 1)
            {
                const int lb = __builtin_ctz(m);
                active.push_back(make_index(perspective, Color(la >> 3), a, Square(sqs[lb]),
                                            Color(lb >> 3), ksq));
            }
        }
        (void) board;
        return;
    }
#endif

    for (Color c : {WHITE, BLACK})
    {
        const Piece   pawn = make_piece(c, PAWN);
        const Square* ps   = pos.squares(pawn);
        for (int i = 0; i < pos.count(pawn); ++i)
        {
            const Square a = ps[i];
            const int    f = file_of(a);
            for (int ff = std::max(f - 1, 0); ff <= std::min(f + 1, 7); ++ff)
                for (int r = 1; r <= 6; ++r)
                {
                    const Square b = make_square(File(ff), Rank(r));
                    if (b > a && type_of(board[b]) == PAWN)
                        active.push_back(make_index(perspective, c, a, b, color_of(board[b]), ksq));
                }
        }
    }
}

namespace {

// Calls emit(a, aCol, b, bCol, add) for every pawn pair that the move recorded
// in d removed (add = false) or added (add = true). A pair is two pawns of any
// colours on the same or adjacent files (pawns are always on ranks 2-7, the
// rest of Stockfish's 3-wide band). a is the changed pawn, as in Stockfish.
//  - the board before the move has the pawns after it, minus the moved pawn
//    on 'to', plus the pawn on 'from' and the captured pawn on 'capSq';
//  - removed: the pairs of 'from', then those of 'capSq' (without 'from',
//    already listed); added: the pairs of 'to' after the move.
template<typename F>
inline void for_each_changed_pair(const DirtyPawnPairs& d, F&& emit) {

    const Color us = d.mover, them = ~us;

#ifdef MB_SIMD
    // SIMD mailbox: the pawns after the move as 16 byte lanes (d.pawns is
    // [2][8], contiguous: white 0-7, black 8-15); each scan is one file compare
    // of all lanes and a loop over the matching ones. Same pairs, same order.
    {
        const __m128i  v     = _mm_loadu_si128((const __m128i*) &d.pawns[0][0]);
        const unsigned valid = ((1u << d.n[WHITE]) - 1) | (((1u << d.n[BLACK]) - 1) << 8);
        // without the moved pawn on 'to'
        const unsigned keep = valid
                            & ~(unsigned(_mm_cmpeq_epi8_mask(v, _mm_set1_epi8(char(d.to))))
                                & (us == WHITE ? 0x00FFu : 0xFF00u));
        const __m128i files = _mm_and_si128(v, _mm_set1_epi8(7));
        auto          scan  = [&](Square a, Color aCol, bool add) {
            const __m128i df = _mm_sub_epi8(files, _mm_set1_epi8(char((a & 7) - 1)));
            for (unsigned m = _mm_cmple_epu8_mask(df, _mm_set1_epi8(2)) & keep; m; m &= m - 1)
            {
                const int l = __builtin_ctz(m);
                emit(a, aCol, (&d.pawns[0][0])[l], Color(l >> 3), add);
            }
        };
        if (d.from != SQ_NONE)
        {
            scan(d.from, us, false);
            if (d.capSq != SQ_NONE && unsigned(int(d.from & 7) - int(d.capSq & 7) + 1) <= 2)
                emit(d.from, us, d.capSq, them, false);
        }
        if (d.capSq != SQ_NONE)
            scan(d.capSq, them, false);
        if (d.to != SQ_NONE)
            scan(d.to, us, true);
        return;
    }
#endif
    auto near = [](Square a, Square b) { return unsigned(int(a & 7) - int(b & 7) + 1) <= 2; };
    auto scan = [&](Square a, Color aCol, bool add) {
        for (Color c : {WHITE, BLACK})
            for (int i = 0; i < d.n[c]; ++i)
            {
                const Square b = d.pawns[c][i];
                if (c == us && b == d.to)  // the moved pawn (or a itself when a == to)
                    continue;
                if (near(a, b))
                    emit(a, aCol, b, c, add);
            }
    };

    if (d.from != SQ_NONE)
    {
        scan(d.from, us, false);
        if (d.capSq != SQ_NONE && near(d.from, d.capSq))
            emit(d.from, us, d.capSq, them, false);
    }
    if (d.capSq != SQ_NONE)
        scan(d.capSq, them, false);
    if (d.to != SQ_NONE)
        scan(d.to, us, true);
}

}  // namespace

// The changed pairs come from the lazy record of Position::do_move (see
// DirtyPawnPairs in types.h)
void PP_3Wide::append_changed_indices(Color                                    perspective,
                                      Square                                   ksq,
                                      const DiffType&                          diff,
                                      IndexList&                               removed,
                                      IndexList&                               added,
                                      [[maybe_unused]] const ThreatWeightType* prefetchBase,
                                      [[maybe_unused]] IndexType               prefetchStride) {

    for_each_changed_pair(diff, [&](Square a, Color aCol, Square b, Color bCol, bool add) {
        const IndexType index = make_index(perspective, aCol, a, b, bCol, ksq);
        if (prefetchBase)
            prefetch<PrefetchRw::READ, PrefetchLoc::LOW>(reinterpret_cast<const void*>(
              reinterpret_cast<uintptr_t>(prefetchBase) + uintptr_t(index) * prefetchStride));
        (add ? added : removed).push_back(index);
    });
}

void PP_3Wide::append_changed_indices_both(Square                  white_ksq,
                                           Square                  black_ksq,
                                           const DiffType&         diff,
                                           IndexList&              white_removed,
                                           IndexList&              white_added,
                                           IndexList&              black_removed,
                                           IndexList&              black_added,
                                           const ThreatWeightType* prefetchBase,
                                           IndexType               prefetchStride) {

    for_each_changed_pair(diff, [&](Square a, Color aCol, Square b, Color bCol, bool add) {
        const IndexType wi = make_index(WHITE, aCol, a, b, bCol, white_ksq);
        const IndexType bi = make_index(BLACK, aCol, a, b, bCol, black_ksq);

        if (prefetchBase)
        {
            prefetch<PrefetchRw::READ, PrefetchLoc::LOW>(reinterpret_cast<const void*>(
              reinterpret_cast<uintptr_t>(prefetchBase) + uintptr_t(wi) * prefetchStride));
            prefetch<PrefetchRw::READ, PrefetchLoc::LOW>(reinterpret_cast<const void*>(
              reinterpret_cast<uintptr_t>(prefetchBase) + uintptr_t(bi) * prefetchStride));
        }

        (add ? white_added : white_removed).push_back(wi);
        (add ? black_added : black_removed).push_back(bi);
    });
}

}  // namespace Stockfish::Eval::NNUE::Features
