/*
  SfMailbox, branch `hybrid`: the bitboard attack tables (see hybrid.h).
  Made once at start-up by walking rays on an empty board, the same tables
  Stockfish 19 makes (its PEXT variant for the sliders: Zen 4/5 and Intel
  since Haswell run PEXT in one cycle).
*/

#include "hybrid.h"

#ifdef MB_HYBRID

    #include <vector>

namespace Stockfish::Hybrid {

BB  PseudoAtt[PIECE_TYPE_NB][SQUARE_NB];
BB  PawnAtt[COLOR_NB][SQUARE_NB];
BB  LineBB[SQUARE_NB][SQUARE_NB];
BB  BetweenBB[SQUARE_NB][SQUARE_NB];
BB  RookMask[SQUARE_NB], BishopMask[SQUARE_NB];
BB* RookAtt[SQUARE_NB];
BB* BishopAtt[SQUARE_NB];

namespace {

// 102,400 rook and 5,248 bishop entries, as Stockfish's tables
BB RookTable[0x19000];
BB BishopTable[0x1480];

constexpr int RookDirs[4][2]   = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
constexpr int BishopDirs[4][2] = {{1, 1}, {1, -1}, {-1, 1}, {-1, -1}};

bool on_board(int f, int r) { return f >= 0 && f < 8 && r >= 0 && r < 8; }

// Slider attacks from s with the occupancy occ, by walking the rays
BB slide(const int (*dirs)[2], Square s, BB occ) {
    BB res = 0;
    for (int d = 0; d < 4; ++d)
    {
        int f = file_of(s) + dirs[d][0], r = rank_of(s) + dirs[d][1];
        while (on_board(f, r))
        {
            const BB b = sq_bb(make_square(File(f), Rank(r)));
            res |= b;
            if (occ & b)
                break;
            f += dirs[d][0], r += dirs[d][1];
        }
    }
    return res;
}

// The relevant occupancy mask: the rays without their last square
BB relevant(const int (*dirs)[2], Square s) {
    BB res = 0;
    for (int d = 0; d < 4; ++d)
    {
        int f = file_of(s) + dirs[d][0], r = rank_of(s) + dirs[d][1];
        while (on_board(f + dirs[d][0], r + dirs[d][1]))
        {
            res |= sq_bb(make_square(File(f), Rank(r)));
            f += dirs[d][0], r += dirs[d][1];
        }
    }
    return res;
}

void init_slider(const int (*dirs)[2], BB* table, BB* mask, BB** att) {
    BB* next = table;
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
    {
        mask[s] = relevant(dirs, s);
        att[s]  = next;
        // Carry-Rippler enumeration of every subset of the mask
        BB b = 0;
        do
        {
            att[s][_pext_u64(b, mask[s])] = slide(dirs, s, b);
            b                             = (b - mask[s]) & mask[s];
        } while (b);
        next += 1ULL << __builtin_popcountll(mask[s]);
    }
}

BB steps(Square s, const int (*st)[2], int n) {
    BB res = 0;
    for (int i = 0; i < n; ++i)
    {
        const int f = file_of(s) + st[i][0], r = rank_of(s) + st[i][1];
        if (on_board(f, r))
            res |= sq_bb(make_square(File(f), Rank(r)));
    }
    return res;
}

}  // namespace

void init() {

    init_slider(RookDirs, RookTable, RookMask, RookAtt);
    init_slider(BishopDirs, BishopTable, BishopMask, BishopAtt);

    constexpr int Knight[8][2] = {{1, 2}, {2, 1}, {2, -1}, {1, -2}, {-1, -2}, {-2, -1}, {-2, 1}, {-1, 2}};
    constexpr int King[8][2]   = {{1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1}};
    constexpr int WPawn[2][2]  = {{-1, 1}, {1, 1}};
    constexpr int BPawn[2][2]  = {{-1, -1}, {1, -1}};

    for (Square s = SQ_A1; s <= SQ_H8; ++s)
    {
        PawnAtt[WHITE][s]      = steps(s, WPawn, 2);
        PawnAtt[BLACK][s]      = steps(s, BPawn, 2);
        PseudoAtt[KNIGHT][s]   = steps(s, Knight, 8);
        PseudoAtt[KING][s]     = steps(s, King, 8);
        PseudoAtt[BISHOP][s]   = bishop_att(s, 0);
        PseudoAtt[ROOK][s]     = rook_att(s, 0);
        PseudoAtt[QUEEN][s]    = PseudoAtt[BISHOP][s] | PseudoAtt[ROOK][s];
    }

    for (Square a = SQ_A1; a <= SQ_H8; ++a)
        for (Square b = SQ_A1; b <= SQ_H8; ++b)
        {
            LineBB[a][b]    = 0;
            BetweenBB[a][b] = sq_bb(b);  // Stockfish: between_bb(a, b) includes b
            for (PieceType pt : {BISHOP, ROOK})
                if (PseudoAtt[pt][a] & sq_bb(b))
                {
                    LineBB[a][b] = (attacks(pt, a, 0) & attacks(pt, b, 0)) | sq_bb(a) | sq_bb(b);
                    BetweenBB[a][b] |= attacks(pt, a, sq_bb(b)) & attacks(pt, b, sq_bb(a));
                }
        }
}

}  // namespace Stockfish::Hybrid

#endif  // MB_HYBRID
