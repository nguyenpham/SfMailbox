/*
  SfMailbox, branch `hybrid`: bitboard tables on top of the SIMD mailbox.

  The position still keeps no bitboards: the board is the 64-byte mailbox. In
  the AVX-512 build it fits in one zmm register, and one compare of that
  register gives a 64-bit set of squares (all occupied squares, the white
  knights, ...). This file brings Stockfish's attack tables so that such sets,
  made on the fly, can be used the way Stockfish uses its bitboards:

    PseudoAtt[pt][s]   knight / bishop / rook / queen / king attacks on an empty board
    PawnAtt[c][s]      pawn captures
    LineBB[a][b]       the whole line through a and b (0 when not aligned)
    BetweenBB[a][b]    the squares between a and b, plus b (Stockfish's definition)
    rook_att / bishop_att / queen_att(s, occ)   slider attacks, PEXT-indexed tables

  This is the "hybrid" of docs/hybrid.md: it breaks rule 1 of docs/design.md
  (no LineBB / BetweenBB / magic tables) on purpose, to measure how much of the
  gap to Stockfish comes from the bitboard tables alone. Its results are
  reported as the hybrid's, never as the mailbox's.

  Build: on by default in the SIMD build of this branch (MB_HYBRID);
  -DMB_NO_HYBRID gives the plain SIMD mailbox of `main`.
*/

#ifndef HYBRID_H_INCLUDED
#define HYBRID_H_INCLUDED

#include "bitops.h"
#include "mailbox.h"

#if defined(MB_SIMD) && !defined(MB_NO_HYBRID)
    #define MB_HYBRID 1
#endif

#ifdef MB_HYBRID

    #include <immintrin.h>

namespace Stockfish::Hybrid {

using BB = u64;

extern BB  PseudoAtt[PIECE_TYPE_NB][SQUARE_NB];
extern BB  PawnAtt[COLOR_NB][SQUARE_NB];
extern BB  LineBB[SQUARE_NB][SQUARE_NB];
extern BB  BetweenBB[SQUARE_NB][SQUARE_NB];
extern BB  RookMask[SQUARE_NB], BishopMask[SQUARE_NB];
extern BB* RookAtt[SQUARE_NB];
extern BB* BishopAtt[SQUARE_NB];

void init();

constexpr BB sq_bb(Square s) { return 1ULL << s; }

inline BB rook_att(Square s, BB occ) { return RookAtt[s][_pext_u64(occ, RookMask[s])]; }
inline BB bishop_att(Square s, BB occ) { return BishopAtt[s][_pext_u64(occ, BishopMask[s])]; }
inline BB queen_att(Square s, BB occ) { return rook_att(s, occ) | bishop_att(s, occ); }

// Attacks of a piece type (not a pawn) from s with the occupancy occ
inline BB attacks(PieceType pt, Square s, BB occ) {
    switch (pt)
    {
    case BISHOP :
        return bishop_att(s, occ);
    case ROOK :
        return rook_att(s, occ);
    case QUEEN :
        return queen_att(s, occ);
    default :
        return PseudoAtt[pt][s];
    }
}

inline bool aligned(Square a, Square b, Square c) { return LineBB[a][b] & sq_bb(c); }

// Sets of squares made from the board register. The board bytes: 0 = empty,
// 1..6 white pawn..king, 9..14 black pawn..king (bit 3 = black).
inline __m512i board_reg(const Piece* bd) { return _mm512_loadu_si512(bd); }
inline BB occupied(__m512i v) { return _mm512_test_epi8_mask(v, v); }
inline BB black(__m512i v) { return _mm512_test_epi8_mask(v, _mm512_set1_epi8(8)); }
inline BB of_colour(__m512i v, Color c) {
    return c == BLACK ? black(v) : occupied(v) & ~black(v);
}
inline BB of_piece(__m512i v, Piece pc) { return _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8(char(pc))); }
inline BB of_type(__m512i v, PieceType pt) {
    return _mm512_cmpeq_epi8_mask(_mm512_and_si512(v, _mm512_set1_epi8(7)), _mm512_set1_epi8(char(pt)));
}

// All the sets one search function usually needs, made in one go
// (about ten compares of the same register)
struct View {
    BB occ;
    BB col[COLOR_NB];
    BB type[PIECE_TYPE_NB];  // both colours; index PAWN..KING

    explicit View(const Piece* bd) {
        const __m512i v  = board_reg(bd);
        const __m512i t  = _mm512_and_si512(v, _mm512_set1_epi8(7));
        occ              = occupied(v);
        col[BLACK]       = black(v);
        col[WHITE]       = occ & ~col[BLACK];
        type[NO_PIECE_TYPE] = 0;
        for (PieceType pt = PAWN; pt <= KING; ++pt)
            type[pt] = _mm512_cmpeq_epi8_mask(t, _mm512_set1_epi8(char(pt)));
        type[7] = 0;
    }
    BB pieces(Color c, PieceType pt) const { return col[c] & type[pt]; }
    BB pieces(Color c, PieceType a, PieceType b) const { return col[c] & (type[a] | type[b]); }
    BB diag() const { return type[BISHOP] | type[QUEEN]; }
    BB orth() const { return type[ROOK] | type[QUEEN]; }

    // Stockfish's attackers_to(s, occupied), both colours
    BB attackers_to(Square s, BB o) const {
        return (rook_att(s, o) & orth()) | (bishop_att(s, o) & diag())
             | (PawnAtt[BLACK][s] & pieces(WHITE, PAWN)) | (PawnAtt[WHITE][s] & pieces(BLACK, PAWN))
             | (PseudoAtt[KNIGHT][s] & type[KNIGHT]) | (PseudoAtt[KING][s] & type[KING]);
    }
    // Stockfish's attackers_to_exist(s, occupied, c)
    bool attacked(Square s, BB o, Color c) const {
        return ((rook_att(s, o) & orth()) | (bishop_att(s, o) & diag())
                | (PawnAtt[~c][s] & type[PAWN]) | (PseudoAtt[KNIGHT][s] & type[KNIGHT])
                | (PseudoAtt[KING][s] & type[KING]))
             & col[c];
    }
};

}  // namespace Stockfish::Hybrid

#endif  // MB_HYBRID
#endif  // HYBRID_H_INCLUDED
