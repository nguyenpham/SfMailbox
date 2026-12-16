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

// SfMailbox: Position on a mailbox board. Every function that Stockfish 19
// implements with bitboards (attackers_to, update_slider_blockers, legal,
// pseudo_legal, gives_check, see_ge, update_piece_threats, the en-passant
// tests, upcoming_repetition) is rewritten here with ray walks over board[],
// keeping the exact Stockfish semantics. Comments marked "SF:" quote the
// bitboard expression that a piece of code replaces.

#include "position.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <array>
#include <cassert>
#include <cctype>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string_view>
#include <utility>

#include "history.h"
#include "misc.h"
#include "movegen.h"
#include "syzygy/tbprobe.h"
#include "tt.h"
#include "uci.h"

using std::string;

namespace Stockfish {

using namespace Mailbox;

namespace Zobrist {

Key psq[PIECE_NB][SQUARE_NB];
Key enpassant[FILE_NB];
Key castling[CASTLING_RIGHT_NB];
Key side, noPawns;

}

namespace {

constexpr std::string_view PieceToChar(" PNBRQK  pnbrqk");

static constexpr Piece Pieces[] = {W_PAWN, W_KNIGHT, W_BISHOP, W_ROOK, W_QUEEN, W_KING,
                                   B_PAWN, B_KNIGHT, B_BISHOP, B_ROOK, B_QUEEN, B_KING};

// True when x is on the segment from a (excluded) to b (included).
// SF: between_bb(a, b) & x
inline bool between_incl(Square a, Square b, Square x) {
    if (x == b)
        return true;
    const int d = DirTo[a][b];
    return d >= 0 && DirTo[a][x] == d && DirTo[x][b] == d;
}

// True when all squares strictly between a and b are empty on board b
// (a and b are aligned, or adjacent/unaligned in which case there is nothing between).
inline bool path_clear(const Piece* bd, Square a, Square b) {
    const int d = DirTo[a][b];
    if (d < 0)
        return true;
    const int delta = DirDelta[d];
    for (int s = a + delta; s != b; s += delta)
        if (bd[s] != NO_PIECE)
            return false;
    return true;
}

// Whether a piece of type pt on 'from' attacks 'to' on board bd, where the
// square 'vacated' (may be SQ_NONE) counts as empty.
// SF: attacks_bb(pt, from, occupied) & to
inline bool piece_attacks(const Piece* bd, PieceType pt, Square from, Square to, Square vacated) {
    switch (pt)
    {
    case KNIGHT :
        return StepFlags[from][to] & STEP_KNIGHT;
    case KING :
        return StepFlags[from][to] & STEP_KING;
    default : {
        const int d = DirTo[from][to];
        if (d < 0 || (pt == BISHOP && d < 4) || (pt == ROOK && d >= 4))
            return false;
        const int delta = DirDelta[d];
        for (int s = from + delta; s != to; s += delta)
            if (bd[s] != NO_PIECE && s != vacated)
                return false;
        return true;
    }
    }
}

constexpr bool can_slider_threat(Piece pc, Piece slider) {
    return type_of(pc) != QUEEN || type_of(slider) == QUEEN;
}

}  // namespace


// Returns an ASCII representation of the position
std::ostream& operator<<(std::ostream& os, const Position& pos) {

    os << "\n +---+---+---+---+---+---+---+---+\n";

    for (Rank r = RANK_8;; --r)
    {
        for (File f = FILE_A; f <= FILE_H; ++f)
            os << " | " << PieceToChar[pos.piece_on(make_square(f, r))];

        os << " | " << (1 + r) << "\n +---+---+---+---+---+---+---+---+\n";

        if (r == RANK_1)
            break;
    }

    os << "   a   b   c   d   e   f   g   h\n"
       << "\nFen: " << pos.fen() << "\nKey: " << std::hex << std::uppercase << std::setfill('0')
       << std::setw(16) << pos.key() << std::setfill(' ') << std::dec << "\nCheckers: ";

    for (int i = 0; i < pos.checkers(); ++i)
        os << UCIEngine::square(pos.checker_sq(i)) << " ";

    if (Tablebases::MaxCardinality >= pos.count<ALL_PIECES>() && !pos.can_castle(ANY_CASTLING))
    {
        StateInfo st;

        Position p;
        p.set(pos.fen(), pos.is_chess960(), &st);
        Tablebases::ProbeState s1, s2;
        Tablebases::WDLScore   wdl = Tablebases::probe_wdl(p, &s1);
        int                    dtz = Tablebases::probe_dtz(p, &s2);
        os << "\nTablebases WDL: " << std::setw(4) << wdl << " (" << s1 << ")"
           << "\nTablebases DTZ: " << std::setw(4) << dtz << " (" << s2 << ")";
    }

    return os;
}


// Implements Marcel van Kervinck's cuckoo algorithm to detect repetition of positions
// for 3-fold repetition draws. The algorithm uses two hash tables with Zobrist hashes
// to allow fast detection of recurring positions. For details see:
// http://web.archive.org/web/20201107002606/https://marcelk.net/2013-04-06/paper/upcoming-rep-v2.pdf

// First and second hash functions for indexing the cuckoo tables
inline int H1(Key h) { return h & 0x1fff; }
inline int H2(Key h) { return (h >> 16) & 0x1fff; }

// Cuckoo tables with Zobrist hashes of valid reversible moves, and the moves themselves
static std::array<Key, 8192>  cuckoo;
static std::array<Move, 8192> cuckooMove;

// Initializes at startup the various arrays used to compute hash keys
void Position::init() {

    PRNG rng(1070372);

    for (Piece pc : Pieces)
        for (Square s = SQ_A1; s <= SQ_H8; ++s)
            Zobrist::psq[pc][s] = rng.rand<Key>();
    // pawns on these squares will promote
    std::fill_n(Zobrist::psq[W_PAWN] + SQ_A8, 8, 0);
    std::fill_n(Zobrist::psq[B_PAWN], 8, 0);

    for (File f = FILE_A; f <= FILE_H; ++f)
        Zobrist::enpassant[f] = rng.rand<Key>();

    for (int cr = NO_CASTLING; cr <= ANY_CASTLING; ++cr)
        Zobrist::castling[cr] = rng.rand<Key>();

    Zobrist::side    = rng.rand<Key>();
    Zobrist::noPawns = rng.rand<Key>();

    // Prepare the cuckoo tables
    cuckoo.fill(0);
    cuckooMove.fill(Move::none());
    [[maybe_unused]] int count = 0;
    for (Piece pc : Pieces)
        for (Square s1 = SQ_A1; s1 <= SQ_H8; ++s1)
            for (Square s2 = Square(s1 + 1); s2 <= SQ_H8; ++s2)
                if ((type_of(pc) != PAWN) && pseudo_attacks(type_of(pc), s1, s2))
                {
                    Move move = Move(s1, s2);
                    Key  key  = Zobrist::psq[pc][s1] ^ Zobrist::psq[pc][s2] ^ Zobrist::side;
                    int  i    = H1(key);
                    while (true)
                    {
                        std::swap(cuckoo[i], key);
                        std::swap(cuckooMove[i], move);
                        if (move == Move::none())  // Arrived at empty slot?
                            break;
                        i = (i == H1(key)) ? H2(key) : H1(key);  // Push victim to alternative slot
                    }
                    count++;
                }
    assert(count == 3668);
}


// Initializes the position object with the given FEN string.
// The FEN string is strictly validated; if it is invalid or inconsistent,
// a PositionSetError describing the problem is returned, otherwise std::nullopt.
// (See Stockfish's position.cpp for the description of the FEN fields.)
std::optional<PositionSetError>
Position::set(const string& fenStr, bool isChess960, StateInfo* si) {

    unsigned char      token;
    std::istringstream ss(fenStr);

    std::memset(reinterpret_cast<char*>(this), 0, sizeof(Position));
    std::memset(si, 0, sizeof(StateInfo));
    st = si;
    board[RAY_END] = OFFBOARD;
    {
        // A new owner id for the attack tables (see StateInfo::att)
        static std::atomic<u64> nextPosId{1};
        posId = nextPosId.fetch_add(1, std::memory_order_relaxed);
    }

    ss >> std::noskipws;

    int numPieces = 0;
    int file      = FILE_A;
    int rank      = RANK_8;

    // 1. Piece placement
    for (;;)
    {
        if (!(ss >> token))
            return PositionSetError("Invalid FEN. Unexpected end of stream.");

        if (isspace(token))
            break;

        if (isdigit(token))
        {
            const int diff = (token - '0');
            if (diff < 1 || diff > 8)
                return PositionSetError("Invalid FEN. Invalid number of squares to skip.");

            file += diff;

            if (file > FILE_NB)
                return PositionSetError("Invalid FEN. Invalid file reached.");
        }

        else if (token == '/')
        {
            if (file != FILE_NB)
                return PositionSetError(
                  "Invalid FEN. Trying to end rank when not at the end of it.");

            --rank;
            file = FILE_A;

            if (rank < RANK_1)
                return PositionSetError("Invalid FEN. Invalid rank reached.");
        }

        else
        {
            if (file >= FILE_NB)
                return PositionSetError("Invalid FEN. Invalid file reached.");

            const usize idx = PieceToChar.find(token);
            if (idx == string::npos)
                return PositionSetError(std::string("Invalid FEN. Invalid piece: ")
                                        + std::string(1, token));

            if (++numPieces > 32)
                return PositionSetError("Invalid FEN. More than 32 pieces on the board.");

            const Square sq = make_square(File(file), Rank(rank));
            // At most 16 pieces per colour: the attack-table slots (Stockfish
            // asserts the same in pos_is_ok)
            if (pieceCount[make_piece(color_of(Piece(idx)), ALL_PIECES)] >= 16)
                return PositionSetError("Invalid FEN. More than 16 pieces of one colour.");
            put_piece(Piece(idx), sq);
            ++file;
        }
    }

    if (rank != RANK_1 || file != FILE_NB)
        return PositionSetError("Invalid FEN. Board state encoding ended but cursor not at end.");

    // SF: pieces(PAWN) & (Rank1BB | Rank8BB)
    for (Color c : {WHITE, BLACK})
        for (int i = 0; i < count<PAWN>(c); ++i)
        {
            Rank r = rank_of(pieceList[make_piece(c, PAWN)][i]);
            if (r == RANK_1 || r == RANK_8)
                return PositionSetError("Unsupported position. Pawns on the first or eighth rank.");
        }

    if (count<KING>(WHITE) != 1 || count<KING>(BLACK) != 1)
        return PositionSetError("Unsupported position. Incorrect number of kings.");

    for (Color c : {WHITE, BLACK})
    {
        if (count<PAWN>(c) > 8)
            return PositionSetError(std::string("Unsupported position. ")
                                    + (c == WHITE ? "WHITE" : "BLACK") + " has more than 8 pawns.");

        int additional = std::max(count<KNIGHT>(c) - 2, 0) + std::max(count<BISHOP>(c) - 2, 0)
                       + std::max(count<ROOK>(c) - 2, 0) + std::max(count<QUEEN>(c) - 1, 0);
        if (additional > 8 - count<PAWN>(c))
            return PositionSetError(std::string("Unsupported position. Too many pieces for ")
                                    + (c == WHITE ? "WHITE." : "BLACK."));
    }

    // 2. Active color
    if (!(ss >> token))
        return PositionSetError("Invalid FEN. Unexpected end of stream.");

    if (token != 'w' && token != 'b')
        return PositionSetError(std::string("Invalid FEN. Invalid side to move: ")
                                + std::string(1, token));

    sideToMove = (token == 'w' ? WHITE : BLACK);

    if (!(ss >> token) || !isspace(token) || ss.eof())
        return PositionSetError("Invalid FEN. Expected whitespace after side to move.");

    // 3. Castling availability (normal FEN, Shredder-FEN and X-FEN)
    int num_castling_rights = 0;
    for (;;)
    {
        if (!(ss >> token))
            break;

        if (isspace(token))
            break;

        if (num_castling_rights == 0 && token == '-')
        {
            ss >> std::ws;
            break;
        }

        if (++num_castling_rights > 4)
            return PositionSetError("Invalid FEN. Maximum of 4 castling rights can be specified.");

        Square rsq  = SQ_NONE;
        Square ksq  = SQ_NONE;
        Color  c    = islower(token) ? BLACK : WHITE;
        Piece  rook = make_piece(c, ROOK);
        Piece  king = make_piece(c, KING);

        token = char(toupper(token));

        if (token == 'K' || token == 'Q')
        {
            const int dir = token == 'K' ? -1 : 1;
            Square    sq  = relative_square(c, token == 'K' ? SQ_H1 : SQ_A1);

            for (int i = 0; i < 7; ++i, sq = Square(sq + dir))
            {
                const Piece pc = piece_on(sq);
                if (pc == king)
                {
                    ksq = sq;
                    break;
                }
                else if (pc == rook && rsq == SQ_NONE)
                {
                    rsq = sq;
                }
            }
        }
        else if (token >= 'A' && token <= 'H')
        {
            const Square rsqCandidate = make_square(File(token - 'A'), relative_rank(c, RANK_1));
            if (piece_on(rsqCandidate) == rook)
                rsq = rsqCandidate;

            Square sq = relative_square(c, SQ_B1);
            for (int i = 0; i < 6; ++i, ++sq)
            {
                if (piece_on(sq) == king)
                    ksq = sq;
            }
        }
        else
        {
            return PositionSetError(std::string("Invalid FEN. Expected castling rights. Got: ")
                                    + std::string(1, token));
        }

        if (ksq != SQ_NONE && rsq != SQ_NONE)
            set_castling_right(c, rsq);
    }

    // 4. En passant square.
    // Ignore if square is invalid or not on side to move relative rank 6.
    bool          enpassant = false, legalEP = false;
    unsigned char col = '-', row;
    ss >> col;
    if (col != '-')
    {
        if (!(ss >> row))
            return PositionSetError("Invalid FEN. Unexpected end of stream.");

        if ((col >= 'a' && col <= 'h') && (row == (sideToMove == WHITE ? '6' : '3')))
        {
            st->epSquare        = make_square(File(col - 'a'), Rank(row - '1'));
            const Square ep     = st->epSquare;
            const Square target = ep + pawn_push(~sideToMove);  // the pawn that just moved
            const Piece  ourP   = make_piece(sideToMove, PAWN);

            // SF: pawns = attacks_bb<PAWN>(ep, ~stm) & pieces(stm, PAWN)
            Square pawns[2];
            int    np = 0;
            for (int i = 0; PawnAttTo[~sideToMove][ep][i] >= 0; ++i)
                if (board[PawnAttTo[~sideToMove][ep][i]] == ourP)
                    pawns[np++] = Square(PawnAttTo[~sideToMove][ep][i]);

            const bool hasTarget = board[target] == make_piece(~sideToMove, PAWN);

            // En passant square will be considered only if
            // a) side to move have a pawn threatening epSquare
            // b) there is an enemy pawn in front of epSquare
            // c) there is no piece on epSquare or behind epSquare
            enpassant = np && hasTarget && empty(ep) && empty(ep + pawn_push(sideToMove));

            // If no pawn can execute the en passant capture without leaving the king in check,
            // don't record the epSquare. SF: attackers_to(ksq, occ ^ pawn) & pieces(~stm) & ~target
            if (enpassant)
                for (int i = 0; i < np; ++i)
                {
                    PieceArray b = board;  // a copy, with the OFFBOARD sentinel b[64]
                    b[target]   = NO_PIECE;
                    b[pawns[i]] = NO_PIECE;
                    b[ep]       = ourP;
                    legalEP |= !attacked_on_board(b, ~sideToMove, square<KING>(sideToMove));
                }
        }
        else
            return PositionSetError("Invalid FEN. Invalid en-passant square.");
    }

    if (!enpassant || !legalEP)
        st->epSquare = SQ_NONE;

    // 5-6. Halfmove clock and fullmove number
    ss >> std::skipws >> st->rule50 >> gamePly;

    if (st->rule50 < 0 || st->rule50 > 32767)
        return PositionSetError("Unsupported position. Rule50 counter out of range.");

    if (gamePly < 0 || gamePly > 100000)
        return PositionSetError("Unsupported position. Game ply out of range.");

    gamePly = std::max(2 * (gamePly - 1), 0) + (sideToMove == BLACK);

    chess960 = isChess960;
    set_state();

    if (attacked_by(sideToMove, square<KING>(~sideToMove)))
        return PositionSetError("Unsupported position. King can be captured.");

    assert(pos_is_ok());

    return std::nullopt;
}


// Helper function used to set castling
// rights given the corresponding color and the rook starting square.
void Position::set_castling_right(Color c, Square rfrom) {

    Square         kfrom = square<KING>(c);
    CastlingRights cr    = c & (kfrom < rfrom ? KING_SIDE : QUEEN_SIDE);

    st->castlingRights |= cr;
    castlingRightsMask[kfrom] |= cr;
    castlingRightsMask[rfrom] |= cr;
    castlingRookSquare[cr] = rfrom;

    Square kto = relative_square(c, cr & KING_SIDE ? SQ_G1 : SQ_C1);
    Square rto = relative_square(c, cr & KING_SIDE ? SQ_F1 : SQ_D1);

    // SF: (between_bb(rfrom, rto) | between_bb(kfrom, kto)) & ~(kfrom | rfrom)
    // All squares are on the back rank, so this is the union of the two
    // closed ranges minus kfrom and rfrom.
    castlingPathLen[cr] = 0;
    for (Square s = std::min(std::min(rfrom, rto), std::min(kfrom, kto));
         s <= std::max(std::max(rfrom, rto), std::max(kfrom, kto)); ++s)
    {
        bool inR = s >= std::min(rfrom, rto) && s <= std::max(rfrom, rto);
        bool inK = s >= std::min(kfrom, kto) && s <= std::max(kfrom, kto);
        if ((inR || inK) && s != kfrom && s != rfrom)
            castlingPath[cr][castlingPathLen[cr]++] = s;
    }
}


// Computes the check information of both kings (Stockfish: blockers, pinners
// and check squares; check squares are tested on demand in SfMailbox).
void Position::set_check_info() const {

    update_slider_blockers(WHITE);  // (they set blockerAt too)
    update_slider_blockers(BLACK);
    st->blockersValid = 3;
    st->checkSqValid  = 0;
}


// Computes the attackers of the side to move's king (SF: st->checkersBB)
void Position::compute_checkers() const {

#ifndef MB_NO_ATT
    // From the attack table: the slots of ~sideToMove attacking our king
    {
        const Color them = ~sideToMove;
        const u16   a    = attackers_mask(them, square<KING>(sideToMove));
        st->checkersCnt  = u8(std::min(popcount(a), 2));
        if (a)
        {
            Square sq[16];
            slot_squares(them, a, sq);
            st->checkerSq[0] = sq[0];
            if (st->checkersCnt > 1)
                st->checkerSq[1] = sq[1];
        }
        return;
    }
#endif
    Square tmp[16];
    int    n       = attackers_of(~sideToMove, square<KING>(sideToMove), tmp);
    st->checkersCnt = u8(std::min(n, 2));
    for (int i = 0; i < st->checkersCnt; ++i)
        st->checkerSq[i] = tmp[i];
}


// Computes the hash keys of the position, and other
// data that once computed is updated incrementally as moves are made.
// The function is only used when a new position is set up
void Position::set_state() const {

    st->key               = 0;
    st->minorPieceKey     = 0;
    st->nonPawnKey[WHITE] = st->nonPawnKey[BLACK] = 0;
    st->pawnKey                                   = Zobrist::noPawns;
    st->nonPawnMaterial[WHITE] = st->nonPawnMaterial[BLACK] = VALUE_ZERO;

    st->attValid = 0;
    st->attOwner = posId;
    compute_checkers();
    set_check_info();

    for (Square s = SQ_A1; s <= SQ_H8; ++s)
    {
        Piece pc = piece_on(s);
        if (pc == NO_PIECE)
            continue;

        st->key ^= Zobrist::psq[pc][s];

        if (type_of(pc) == PAWN)
            st->pawnKey ^= Zobrist::psq[pc][s];

        else
        {
            st->nonPawnKey[color_of(pc)] ^= Zobrist::psq[pc][s];

            if (type_of(pc) != KING)
            {
                st->nonPawnMaterial[color_of(pc)] += PieceValue[pc];

                if (type_of(pc) <= BISHOP)
                    st->minorPieceKey ^= Zobrist::psq[pc][s];
            }
        }
    }

    if (st->epSquare != SQ_NONE)
        st->key ^= Zobrist::enpassant[file_of(st->epSquare)];

    if (sideToMove == BLACK)
        st->key ^= Zobrist::side;

    st->key ^= Zobrist::castling[st->castlingRights];
    st->materialKey = compute_material_key();
}

Key Position::compute_material_key() const {
    Key k = 0;
    for (Piece pc : Pieces)
        for (int cnt = 0; cnt < pieceCount[pc]; ++cnt)
            k ^= Zobrist::psq[pc][8 + cnt];
    return k;
}


// Overload to initialize the position object with the given endgame code string
// like "KBPKN". It's mainly a helper to get the material key out of an endgame code.
std::optional<PositionSetError> Position::set(const string& code, Color c, StateInfo* si) {

    assert(code[0] == 'K');

    string sides[] = {code.substr(code.find('K', 1)),                                // Weak
                      code.substr(0, std::min(code.find('v'), code.find('K', 1)))};  // Strong

    assert(sides[0].length() > 0 && sides[0].length() < 8);
    assert(sides[1].length() > 0 && sides[1].length() < 8);

    std::transform(sides[c].begin(), sides[c].end(), sides[c].begin(), tolower);

    string fenStr = "8/" + sides[0] + char(8 - sides[0].length() + '0') + "/8/8/8/8/" + sides[1]
                  + char(8 - sides[1].length() + '0') + "/8 w - - 0 10";

    return set(fenStr, false, si);
}


// Returns a FEN representation of the position. In case of
// Chess960 the Shredder-FEN notation is used. This is mainly a debugging function.
string Position::fen() const {

    int                emptyCnt;
    std::ostringstream ss;

    for (Rank r = RANK_8;; --r)
    {
        for (File f = FILE_A; f <= FILE_H; ++f)
        {
            for (emptyCnt = 0; f <= FILE_H && empty(make_square(f, r)); ++f)
                ++emptyCnt;

            if (emptyCnt)
                ss << emptyCnt;

            if (f <= FILE_H)
                ss << PieceToChar[piece_on(make_square(f, r))];
        }

        if (r == RANK_1)
            break;
        ss << '/';
    }

    ss << (sideToMove == WHITE ? " w " : " b ");

    if (can_castle(WHITE_OO))
        ss << (chess960 ? char('A' + file_of(castling_rook_square(WHITE_OO))) : 'K');

    if (can_castle(WHITE_OOO))
        ss << (chess960 ? char('A' + file_of(castling_rook_square(WHITE_OOO))) : 'Q');

    if (can_castle(BLACK_OO))
        ss << (chess960 ? char('a' + file_of(castling_rook_square(BLACK_OO))) : 'k');

    if (can_castle(BLACK_OOO))
        ss << (chess960 ? char('a' + file_of(castling_rook_square(BLACK_OOO))) : 'q');

    if (!can_castle(ANY_CASTLING))
        ss << '-';

    ss << (ep_square() == SQ_NONE ? " - " : " " + UCIEngine::square(ep_square()) + " ")
       << st->rule50 << " " << 1 + (gamePly - (sideToMove == BLACK)) / 2;

    return ss.str();
}


// Calculates st->blocker[c][]: the pieces preventing king of color c from
// being in check (Stockfish: st->blockersForKing[c]).
//
// Stockfish removes all "snipers" (enemy sliders on a line with the king) from
// the occupancy and calls a piece a blocker when it is the only piece between
// the king and a sniper. Walking one ray, that means: enemy sliders of the
// right kind are transparent; the first other piece is the candidate blocker;
// a sniper met after exactly one other piece makes it the blocker; a second
// other piece ends the ray. (Stockfish's pinners[~c] are the snipers met after
// a blocker of colour c; pinners_of() finds them on demand for see_ge().)
void Position::scan_blocker(Color c, Square ksq, int d) const {

    const Color them = ~c;
    const bool  diag = is_diagonal(d);
    Square      cand = SQ_NONE;

    st->blocker[c][d] = SQ_NONE;

    for (const i8* r = ray(ksq, d);; ++r)
    {
        r = next_occupied(board.data(), r);
        if (*r == RAY_END)
            return;

        const Piece pc = board[*r];

        if (color_of(pc) == them && SliderOn[pc][diag])  // a sniper
        {
            if (cand != SQ_NONE)
            {
                st->blocker[c][d] = cand;
                return;
            }
            continue;
        }

        if (cand != SQ_NONE)
            return;

        cand = Square(*r);
    }
}

void Position::update_slider_blockers(Color c) const {

    const Square ksq = square<KING>(c);
#ifdef MB_SIMD
    // SIMD mailbox: all 8 rays from the king at once (see fronts() in
    // mailbox.h). Per ray: sn = the snipers (enemy sliders moving along that
    // ray), ns = the other pieces, plus the sentinel lane 7 so no byte is
    // zero; f1/f2 = the first and second lane of ns. The ray has a blocker
    // (f1) when a sniper lies between f1 and f2: exactly scan_blocker().
    constexpr u64 Ones = 0x0101010101010101ULL, High = 0x8080808080808080ULL;
    const __m512i idx  = _mm512_loadu_si512(Rays[ksq].data());
    const __m512i g =
      _mm512_permutex2var_epi8(_mm512_loadu_si512(board.data()), idx, _mm512_set1_epi8(char(OFFBOARD)));
    const Color them = ~c;
    // Pieces of 'them' that slide orthogonally (rook, queen) / diagonally (bishop, queen)
    const __m512i   t   = _mm512_and_si512(g, _mm512_set1_epi8(7));
    const __mmask64 own = _mm512_cmpeq_epi8_mask(_mm512_and_si512(g, _mm512_set1_epi8(8)),
                                                 _mm512_set1_epi8(char(them << 3)));
    const __mmask64 q   = _mm512_cmpeq_epi8_mask(t, _mm512_set1_epi8(QUEEN));
    const __mmask64 orth = (_mm512_cmpeq_epi8_mask(t, _mm512_set1_epi8(ROOK)) | q) & own;
    const __mmask64 diag = (_mm512_cmpeq_epi8_mask(t, _mm512_set1_epi8(BISHOP)) | q) & own;
    const __mmask64 sn   = (orth & 0x00000000FFFFFFFFULL) | (diag & 0xFFFFFFFF00000000ULL);
    const __mmask64 occ  = _mm512_test_epi8_mask(g, g) & ~_mm512_cmpeq_epi8_mask(g, _mm512_set1_epi8(char(OFFBOARD)));
    const u64 ns  = (occ & ~sn) | High;
    const u64 f1  = ns & ~(ns - Ones);
    const u64 ns2 = (ns & ~f1) | High;
    const u64 f2  = ns2 & ~(ns2 - Ones);
    const u64 hit = sn & (f2 - f1) & ~f1;  // snipers strictly between f1 and f2
    // per ray: high bit set when the ray's byte of hit is non-zero
    const u64 any = (hit | ((hit & ~High) + ~High)) & High;
    // The blocker lane of each ray that has one (0xFF bytes from the high
    // bits: each byte of any >> 7 is 0 or 1, so the product has no carries)
    const u64 sel = f1 & ((any >> 7) * 0xFF);
    // blocker[c][d]: without a compress (slow on Zen): the selected lane's
    // square summed per ray (SAD), narrowed to bytes, SQ_NONE where none
    const __m512i   selv = _mm512_movm_epi8(sel);
    const __mmask8  has  = _mm512_test_epi64_mask(selv, selv);
    const __m128i   sqs  = _mm512_cvtepi64_epi8(_mm512_sad_epu8(_mm512_maskz_mov_epi8(sel, idx), _mm512_setzero_si512()));
    static_assert(sizeof(Square) == 1 && sizeof(st->blocker[c]) == 8);
    _mm_storel_epi64((__m128i*) st->blocker[c], _mm_mask_mov_epi8(_mm_set1_epi8(char(SQ_NONE)), has, sqs));
    // blockerAt bit c: the selected lanes mapped back to squares
    const __m512i   sqv = _mm512_permutex2var_epi8(selv, _mm512_load_si512(RayLaneOf[ksq].data()), _mm512_setzero_si512());
    const __m512i   bit = _mm512_set1_epi8(char(1 << c));
    _mm512_store_si512(st->blockerAt, _mm512_or_si512(_mm512_andnot_si512(bit, _mm512_load_si512(st->blockerAt)),
                                                      _mm512_and_si512(sqv, bit)));
#else
    for (int d = 0; d < DIR_NB; ++d)
        scan_blocker(c, ksq, d);
    set_blocker_flags(c);
#endif
}

// After a move that did not move king c: blockers can only change on the rays
// from the king that pass through a square whose content changed, so start
// from the previous state's blockers and rescan only those rays.
void Position::update_blockers_after_move(Color c, const Square* changed, int n) const {

#ifdef MB_SIMD
    // If no changed square is on a line through the king the blockers are
    // the previous ones; otherwise one gather recomputes all 8 rays, cheaper
    // than the incremental rescans.
    {
        const Square ksq = square<KING>(c);
        bool         any = false;
        for (int i = 0; i < n; ++i)
            any |= DirTo[ksq][changed[i]] >= 0;
        if (any)
            update_slider_blockers(c);
        else
        {
            std::memcpy(st->blocker[c], st->previous->blocker[c], sizeof(st->blocker[c]));
            // bit c of the flags from the previous state too
            const __m512i bit = _mm512_set1_epi8(char(1 << c));
            _mm512_store_si512(st->blockerAt,
                               _mm512_ternarylogic_epi32(bit, _mm512_load_si512(st->previous->blockerAt),
                                                         _mm512_load_si512(st->blockerAt), 0xCA));
        }
        return;
    }
#endif
    const Square ksq = square<KING>(c);
    std::memcpy(st->blocker[c], st->previous->blocker[c], sizeof(st->blocker[c]));

    unsigned dirs = 0;
    for (int i = 0; i < n; ++i)
    {
        const int d = DirTo[ksq][changed[i]];
        if (d >= 0)
            dirs |= 1u << d;
    }
    for (; dirs; dirs &= dirs - 1)
        scan_blocker(c, ksq, __builtin_ctz(dirs));
    set_blocker_flags(c);
}

// Computes blocker[c] of the current state on first use (see StateInfo):
// incrementally from the previous state when its blockers are known and king c
// did not move, else in full.
void Position::compute_blockers(Color c) const {

    const StateInfo* prev = st->previous;
    if (!(st->blockersFull & (1 << c)) && prev && (prev->blockersValid & (1 << c)))
        update_blockers_after_move(c, st->changedSq, st->nChanged);
    else
        update_slider_blockers(c);  // both set blockerAt bit c too
    st->blockersValid |= u8(1 << c);
}

// st->blockerAt from st->blocker[c] (bit c only)
void Position::set_blocker_flags(Color c) const {
#ifdef MB_SIMD
    // In a register: clear bit c everywhere, then a masked byte add of the bit
    // on each blocker square (one store, no byte stores to forward)
    const __m512i bit = _mm512_set1_epi8(char(1 << c));
    __m512i       v   = _mm512_andnot_si512(bit, _mm512_load_si512(st->blockerAt));
    for (int d = 0; d < DIR_NB; ++d)
        if (st->blocker[c][d] != SQ_NONE)
            v = _mm512_mask_add_epi8(v, __mmask64(1ULL << st->blocker[c][d]), v, bit);
    _mm512_store_si512(st->blockerAt, v);
#else
    for (int s = 0; s < SQUARE_NB; ++s)
        st->blockerAt[s] &= u8(~(1 << c));
    for (int d = 0; d < DIR_NB; ++d)
        if (st->blocker[c][d] != SQ_NONE)
            st->blockerAt[st->blocker[c][d]] |= u8(1 << c);
#endif
}

// Writes the sliders of colour ~c that pin a piece of colour c to king c
// (Stockfish: st->pinners[~c]); returns how many. Every sniper behind a
// blocker of colour c counts, as in Stockfish.
int Position::pinners_of(Color c, Square* out) const {

    const Square ksq = square<KING>(c);
    int          n   = 0;

    const Square* bl = blockers(c);
    for (int d = 0; d < DIR_NB; ++d)
    {
        const Square bsq = bl[d];
        if (bsq == SQ_NONE || color_of(board[bsq]) != c)
            continue;

        const i8* r = ray(ksq, d);
        while (*r != bsq)
            ++r;
        for (++r;; ++r)
        {
            r = next_occupied(board.data(), r);
            if (*r == RAY_END)
                break;
            const Piece pc = board[*r];
            if (color_of(pc) == ~c && SliderOn[pc][is_diagonal(d)])
                out[n++] = Square(*r);
            else
                break;
        }
    }
    return n;
}


// Whether any slider of colour c attacks s on board bd (occupancy = bd).
bool Position::slider_hits_on_board(const PieceArray& bd, Color c, Square s) const {

#ifdef MB_SIMD
    return slider_attacks_simd(board_vec(bd.data()), c, s, SQ_NONE);
#endif
    Fronts f;
    fronts<false>(bd.data(), s, SQ_NONE, f);
    for (int d = 0; d < DIR_NB; ++d)
    {
        const Piece pc = f.pc[d];
        if (color_of(pc) == c && SliderOn[pc][is_diagonal(d)])
            return true;
    }
    return false;
}

// Whether square s is attacked by colour c on board bd.
// SF: attackers_to_exist(s, occupied, c), with occupancy and pieces both from bd
bool Position::attacked_on_board(const PieceArray& bd, Color c, Square s) const {

#ifdef MB_SIMD
    const BoardVec bv = board_vec(bd.data());
    return stepper_attacks_simd(bv, c, s) || slider_attacks_simd(bv, c, s, SQ_NONE);
#endif
    const Piece p = make_piece(c, PAWN), n = make_piece(c, KNIGHT), k = make_piece(c, KING);

    for (const i8* t = PawnAttTo[~c][s].data(); *t >= 0; ++t)
        if (bd[*t] == p)
            return true;
    for (const i8* t = KnightTo[s].data(); *t >= 0; ++t)
        if (bd[*t] == n)
            return true;
    for (const i8* t = KingTo[s].data(); *t >= 0; ++t)
        if (bd[*t] == k)
            return true;
    return slider_hits_on_board(bd, c, s);
}

// Whether square s is attacked by colour c (SF: attackers_to_exist(s, pieces(), c))
bool Position::attacked_by(Color c, Square s) const {
#ifndef MB_NO_ATT
    return attackers_mask(c, s) != 0;
#endif
    return attacked_on_board(board, c, s);
}

// Same, with the square 'vacated' treated as empty
// (SF: attackers_to_exist(s, pieces() ^ vacated, c), used for king moves)
bool Position::attacked_by(Color c, Square s, Square vacated) const {

#ifndef MB_NO_ATT
    // Attack table: s is attacked with 'vacated' empty when it is attacked
    // now, or when a slider of colour c attacking 'vacated' would go on
    // through it to s. Only for s next to 'vacated' (king moves).
    {
        assert(StepFlags[vacated][s] & STEP_KING);
        if (attackers_mask(c, s))
            return true;
        const u16 a = attackers_mask(c, vacated);
        if (!a)
            return false;
        const u16 sl = a & slider_slots(c);
        if (!sl)
            return false;
        Square    sq[16];
        const int n = slot_squares(c, sl, sq);
        const int d = DirTo[vacated][s];
        for (int i = 0; i < n; ++i)
            if (DirTo[sq[i]][vacated] == d)
                return true;
        return false;
    }
#endif

#ifdef MB_SIMD
    const BoardVec bv = board_vec(board.data());
    return stepper_attacks_simd(bv, c, s) || slider_attacks_simd(bv, c, s, vacated);
#endif
    const Piece p = make_piece(c, PAWN), n = make_piece(c, KNIGHT), k = make_piece(c, KING);

    for (const i8* t = PawnAttTo[~c][s].data(); *t >= 0; ++t)
        if (board[*t] == p)
            return true;
    for (const i8* t = KnightTo[s].data(); *t >= 0; ++t)
        if (board[*t] == n)
            return true;
    for (const i8* t = KingTo[s].data(); *t >= 0; ++t)
        if (board[*t] == k)
            return true;

    Fronts f;
    fronts<false>(board.data(), s, vacated, f);
    for (int d = 0; d < DIR_NB; ++d)
        if (color_of(f.pc[d]) == c && SliderOn[f.pc[d]][is_diagonal(d)])
            return true;
    return false;
}

// Writes the squares of all pieces of colour c attacking s; returns how many.
// SF: attackers_to(s) & pieces(c)
int Position::attackers_of(Color c, Square s, Square* out) const {

    int         n = 0;
    const Piece p = make_piece(c, PAWN), kn = make_piece(c, KNIGHT), k = make_piece(c, KING);

    for (const i8* t = PawnAttTo[~c][s].data(); *t >= 0; ++t)
        if (board[*t] == p)
            out[n++] = Square(*t);
    for (const i8* t = KnightTo[s].data(); *t >= 0; ++t)
        if (board[*t] == kn)
            out[n++] = Square(*t);
    for (const i8* t = KingTo[s].data(); *t >= 0; ++t)
        if (board[*t] == k)
            out[n++] = Square(*t);

    Fronts f;
    fronts<false>(board.data(), s, SQ_NONE, f);
    for (int d = 0; d < DIR_NB; ++d)
        if (color_of(f.pc[d]) == c && SliderOn[f.pc[d]][is_diagonal(d)])
            out[n++] = f.sq[d];
    return n;
}

// For the move picker: out[s] = the lowest piece type among the pawns,
// knights, bishops and rooks of colour c that attack s, or 7 when none does.
// SF: the threatByLesser[] bitboards built from attacks_by<PAWN..ROOK>(c)
void Position::lesser_threats(Color c, u8* out) const {

#if defined(MB_SIMD) && !defined(MB_NO_ATT) && defined(MB_ATT_T)
    // Transposed attack table: per type (rook, bishop, knight, pawn: the lower
    // ones overwrite) the union of the attack sets of its slots, one masked
    // OR reduction per half of the table
    {
        const u64*    a   = attack_sets(c);
        const __m512i lo  = _mm512_load_si512(a), hi = _mm512_load_si512(a + 8);
        __m512i       acc = _mm512_set1_epi8(7);
        for (PieceType pt : {ROOK, BISHOP, KNIGHT, PAWN})
        {
            const u16 sl = slots(c, pt);
            const u64 m  = u64(_mm512_mask_reduce_or_epi64(__mmask8(sl), lo))
                        | u64(_mm512_mask_reduce_or_epi64(__mmask8(sl >> 8), hi));
            acc          = _mm512_mask_mov_epi8(acc, m, _mm512_set1_epi8(char(pt)));
        }
        _mm512_storeu_si512(out, acc);
        return;
    }
#elif defined(MB_SIMD) && !defined(MB_NO_ATT)
    // Attack table: per type (rook, bishop, knight, pawn: the lower ones
    // overwrite) the squares whose entry has a slot of that type, one 16-bit
    // lane test per half of the table
    {
        const u16*    t   = attacks(c);
        const __m512i lo  = _mm512_load_si512(t), hi = _mm512_load_si512(t + 32);
        __m512i       acc = _mm512_set1_epi8(7);
        for (PieceType pt : {ROOK, BISHOP, KNIGHT, PAWN})
        {
            const __m512i ts = _mm512_set1_epi16(short(slots(c, pt)));
            const u64     m  = u64(_mm512_test_epi16_mask(lo, ts)) | u64(_mm512_test_epi16_mask(hi, ts)) << 32;
            acc              = _mm512_mask_mov_epi8(acc, m, _mm512_set1_epi8(char(pt)));
        }
        _mm512_storeu_si512(out, acc);
        return;
    }
#endif

#ifdef MB_SIMD
    // SIMD mailbox: the 64 entries stay in a register. A rook or bishop: the
    // ray gather from its square, its lanes up to and including each front
    // (of its own 4 directions) set to its type, mapped back to squares by the
    // RayLaneOf permute (7 elsewhere) and min'ed in. Knights and pawns: a min
    // with their StepLesser vector.
    {
        const __m512i bv    = board_vec(board.data());
        const __m512i Off   = _mm512_set1_epi8(char(OFFBOARD));
        const __m512i Seven = _mm512_set1_epi8(7);
        __m512i       acc   = Seven;
        for (PieceType pt : {ROOK, BISHOP})
        {
            const Piece   pc   = make_piece(c, pt);
            const u64     dirs = pt == ROOK ? 0x00000000FFFFFFFFULL : 0xFFFFFFFF00000000ULL;
            const __m512i val  = _mm512_set1_epi8(char(pt));
            for (int i = 0; i < pieceCount[pc]; ++i)
            {
                const Square    s     = pieceList[pc][i];
                const __m512i   idx   = _mm512_loadu_si512(Rays[s].data());
                const __m512i   g     = _mm512_permutex2var_epi8(bv, idx, Off);
                const __mmask64 k     = _mm512_test_epi8_mask(g, g);
                const __mmask64 first = k & ~(k - 0x0101010101010101ULL);
                const __mmask64 upto  = (first | (first - 0x0101010101010101ULL)) & dirs;
                const __m512i   lanes = _mm512_mask_mov_epi8(Seven, upto, val);
                acc                   = _mm512_min_epu8(
                  acc, _mm512_permutex2var_epi8(lanes, _mm512_load_si512(RayLaneOf[s].data()), Seven));
            }
        }
        const Piece kn = make_piece(c, KNIGHT);
        for (int i = 0; i < pieceCount[kn]; ++i)
            acc = _mm512_min_epu8(acc, _mm512_load_si512(StepLesser[2][pieceList[kn][i]].data()));
        const Piece p = make_piece(c, PAWN);
        for (int i = 0; i < pieceCount[p]; ++i)
            acc = _mm512_min_epu8(acc, _mm512_load_si512(StepLesser[c][pieceList[p][i]].data()));
        _mm512_storeu_si512(out, acc);
        return;
    }
#endif

#if !defined(MB_NO_ATT) && defined(MB_ATT_T)
    // Transposed attack table, scalar: the union of each type's attack sets
    {
        const u64* a = attack_sets(c);
        std::memset(out, 7, SQUARE_NB);
        for (PieceType pt : {ROOK, BISHOP, KNIGHT, PAWN})
        {
            u64 m = 0;
            for (unsigned sl = slots(c, pt); sl; sl &= sl - 1)
                m |= a[__builtin_ctz(sl)];
            for (; m; m &= m - 1)
                out[__builtin_ctzll(m)] = u8(pt);
        }
        return;
    }
#elif !defined(MB_NO_ATT)
    // Attack table, scalar: the lowest type among the slots of each entry
    {
        const u16* t = attacks(c);
        const u16  P = slots(c, PAWN), N = slots(c, KNIGHT), B = slots(c, BISHOP), R = slots(c, ROOK);
        for (int s = 0; s < SQUARE_NB; ++s)
            out[s] = t[s] & P ? PAWN : t[s] & N ? KNIGHT : t[s] & B ? BISHOP : t[s] & R ? ROOK : 7;
        return;
    }
#endif
    std::memset(out, 7, SQUARE_NB);

    for (PieceType pt : {ROOK, BISHOP})
    {
        const Piece   pc = make_piece(c, pt);
        const Square* sq = pieceList[pc];
        const int     d0 = pt == ROOK ? 0 : 4;
        for (int i = 0; i < pieceCount[pc]; ++i)
            for (int d = d0; d < d0 + 4; ++d)
            {
                const i8* r = ray(sq[i], d);
                for (; board[*r] == NO_PIECE; ++r)
                    out[*r] = std::min<u8>(out[*r], u8(pt));
                if (*r != RAY_END)
                    out[*r] = std::min<u8>(out[*r], u8(pt));
            }
    }

    const Piece kn = make_piece(c, KNIGHT);
    for (int i = 0; i < pieceCount[kn]; ++i)
        for (const i8* t = KnightTo[pieceList[kn][i]].data(); *t >= 0; ++t)
            out[*t] = std::min<u8>(out[*t], u8(KNIGHT));

    const Piece p = make_piece(c, PAWN);
    for (int i = 0; i < pieceCount[p]; ++i)
        for (const i8* t = PawnAttTo[c][pieceList[p][i]].data(); *t >= 0; ++t)
            out[*t] = u8(PAWN);
}

// Whether colour c has a pawn with an empty square in front of it
// SF: pawn_single_push_bb(c, pieces(c, PAWN)) & ~pieces()
bool Position::has_pawn_push(Color c) const {
    const Piece p = make_piece(c, PAWN);
    for (int i = 0; i < pieceCount[p]; ++i)
        if (board[pieceList[p][i] + pawn_push(c)] == NO_PIECE)
            return true;
    return false;
}

// Whether a piece of colour ~sideToMove... no: whether a piece of type pt of the
// side to move placed on 'to' would attack the enemy king, with the current
// occupancy. SF: check_squares(pt) & to
bool Position::gives_direct_check(PieceType pt, Square to) const {

#ifdef MB_SIMD
    if (!st->checkSqValid)
        compute_check_squares();
    return (st->checkSq[to] >> pt) & 1;  // the king's bit (1 << KING) is never set
#endif
    return gives_direct_check_scalar(pt, to);
}

// The scalar test (also the reference for pos_is_ok in debug builds)
bool Position::gives_direct_check_scalar(PieceType pt, Square to) const {

    const Square ksq = square<KING>(~sideToMove);
    switch (pt)
    {
    case PAWN :
        return pawn_attacks(sideToMove, to, ksq);
    case KING :
        return false;
    default :
        return piece_attacks(board.data(), pt, to, ksq, SQ_NONE);
    }
}

// Fills st->checkSq (SIMD mailbox), see StateInfo
void Position::compute_check_squares() const {
#ifdef MB_SIMD
    check_squares_simd(board_vec(board.data()), sideToMove, square<KING>(~sideToMove), st->checkSq);
    st->checkSqValid = 1;
#endif
}

// ---------------------------------------------------------------------------
// Attack table ("who attacks whom", docs/attack-tables.md)
//
// st->att[c][s] (16 bits): bit i set when the piece in slot i of colour c
// attacks square s (for pawns: the two capture squares; for sliders: every
// square up to and including the first occupied one on each of its rays).
// It is computed lazily, the first time a state needs it:
//  - from the nearest earlier state of this Position that has a table (at
//    most MaxAttDepth moves back), plus the squares changed by the moves in
//    between (StateInfo::changedSq). Only the pieces whose attacks may have
//    changed are redone: the pieces now standing on a changed square (moved,
//    promoted, castled), the sliders that attacked a changed square in the
//    old table (their rays were opened or cut there), and the slots that
//    appeared or disappeared (captures). The others keep their bits.
//    Why this is enough: a slider's attacks change only when a square on its
//    current attacks changes; the first such change in the chain is on its
//    attacks of the old table, and the slider is redone with the current
//    board anyway. A stepper's attacks change only when it moves.
//  - else in full: every piece.
// ---------------------------------------------------------------------------

#ifdef MB_ATT_STATS
// Statistics of the attack-table computation (an instrumented build only)
AttStats attStats;
#endif

#ifdef MB_SIMD
// The squares of colour c whose slot is in sl, as a mask over the square
// lanes of the board vector: slotOf as byte lanes, a byte permute through the
// 16 slot bits expanded to bytes, and only the squares holding a piece of c
inline u64 slot_square_mask(const __m512i& bv, const u8* slotOf, Color c, u16 sl) {
    const __m512i bits = _mm512_permutexvar_epi8(_mm512_load_si512(slotOf), _mm512_movm_epi8(sl));
    const u64     occ  = _mm512_test_epi8_mask(bv, bv);
    const u64     blk  = _mm512_test_epi8_mask(bv, _mm512_set1_epi8(8));
    return _mm512_test_epi8_mask(bits, bits) & occ & (c == WHITE ? ~blk : blk);
}
#endif

int Position::slot_squares(Color c, u16 sl, Square* out) const {
    int n = 0;
#ifdef MB_SIMD
    for (u64 m = slot_square_mask(board_vec(board.data()), slotOf, c, sl); m; m &= m - 1)
        out[n++] = Square(__builtin_ctzll(m));
#else
    // Scalar: the piece in each slot is known, so its square is found in that
    // piece's list (at most 10 entries, usually 1-2)
    for (unsigned m = sl; m; m &= m - 1)
        out[n++] = slot_square_scalar(c, __builtin_ctz(m));
#endif
    return n;
}

#ifdef MB_ATT_T
// Transposed table (atk[c][slot] = attack set of the piece in the slot).
// Same lazy, incremental scheme as the per-square form below: the dirty slots
// are the ones that appeared or disappeared, the pieces of c now on a changed
// square, and the sliders whose old attack set contains a changed square (one
// vector test per half of the table against the changed squares). Each dirty
// slot in use gets its new set (piece_attack_mask), unused slots 0.
void Position::compute_attacks(Color c) const {

    const u8         bitC = u8(1 << c);
    const StateInfo* a    = st;
    u64              chm  = 0;

    for (int depth = 0;; ++depth)
    {
        if ((a->attValid & bitC) && a->attOwner == posId)
            break;
        if (depth == MaxAttDepth || !a->previous || a->attOwner != posId)
        {
#ifdef MB_ATT_STATS
            attStats.full++;
#endif
            attacks_from(nullptr, c, slotUsed[c]);
            return;
        }
        for (int i = 0; i < a->nChanged; ++i)
            chm |= 1ULL << a->changedSq[i];
        a = a->previous;
    }

    u16 dirty = (a->attAlive[c] ^ slotUsed[c]) | (sets_meeting(a->atk[c], chm) & slider_slots(c));
#ifdef MB_SIMD
    // the pieces of c standing on a changed square (moved, promoted,
    // castled): their slots (at most 2-4 squares, a short loop)
    const __m512i   bv  = board_vec(board.data());
    const u64       blk = _mm512_test_epi8_mask(bv, _mm512_set1_epi8(8));
    const u64       occ = _mm512_test_epi8_mask(bv, bv);
    for (u64 m = chm & occ & (c == WHITE ? ~blk : blk); m; m &= m - 1)
        dirty |= u16(1 << slotOf[__builtin_ctzll(m)]);
#else
    for (u64 m = chm; m; m &= m - 1)
    {
        const Square x = Square(__builtin_ctzll(m));
        if (board[x] != NO_PIECE && color_of(board[x]) == c)
            dirty |= u16(1 << slotOf[x]);
    }
#endif
#ifdef MB_ATT_STATS
    {
        int depth = 0;
        for (const StateInfo* x = st; x != a; x = x->previous)
            depth++;
        attStats.depth[depth]++;
        attStats.dirty += popcount(dirty & slotUsed[c]);
    }
#endif
    attacks_from(a, c, dirty);
}

void Position::attacks_from(const StateInfo* anc, Color c, u16 dirty) const {

#ifdef MB_SIMD
    // The 16 sets of a colour are 2 vector registers; a dirty slot's lane is
    // replaced by a masked broadcast of its new set, unused slots are zeroed
    const u16     used = slotUsed[c];
    __m512i       lo   = anc ? _mm512_load_si512(anc->atk[c]) : _mm512_setzero_si512();
    __m512i       hi   = anc ? _mm512_load_si512(anc->atk[c] + 8) : _mm512_setzero_si512();
    const __m512i bv   = board_vec(board.data());
    for (u64 d = slot_square_mask(bv, slotOf, c, dirty); d; d &= d - 1)
    {
        const Square sq = Square(__builtin_ctzll(d));
        const int    i  = slotOf[sq];
        const long long m = (long long) piece_attack_mask(bv, board[sq], sq);
        if (i < 8)
            lo = _mm512_mask_set1_epi64(lo, __mmask8(1 << i), m);
        else
            hi = _mm512_mask_set1_epi64(hi, __mmask8(1 << (i - 8)), m);
    }
    _mm512_store_si512(st->atk[c], _mm512_maskz_mov_epi64(__mmask8(used), lo));
    _mm512_store_si512(st->atk[c] + 8, _mm512_maskz_mov_epi64(__mmask8(used >> 8), hi));
#else
    for (int i = 0; i < 16; ++i)
        st->atk[c][i] = anc && !(dirty >> i & 1) && (slotUsed[c] >> i & 1) ? anc->atk[c][i] : 0;
    for (unsigned dm = dirty & slotUsed[c]; dm; dm &= dm - 1)
    {
        const int    i  = __builtin_ctz(dm);
        const Square sq = slot_square_scalar(c, i);
        const Piece  pc = board[sq];
        u64          m  = 0;
        switch (type_of(pc))
        {
        case PAWN :
            for (const i8* x = PawnAttTo[c][sq].data(); *x >= 0; ++x)
                m |= 1ULL << *x;
            break;
        case KNIGHT :
            for (const i8* x = KnightTo[sq].data(); *x >= 0; ++x)
                m |= 1ULL << *x;
            break;
        case KING :
            for (const i8* x = KingTo[sq].data(); *x >= 0; ++x)
                m |= 1ULL << *x;
            break;
        default : {
            const PieceType pt = type_of(pc);
            for (int dd = pt == BISHOP ? 4 : 0; dd < (pt == ROOK ? 4 : 8); ++dd)
            {
                const i8* r = ray(sq, dd);
                for (; board[*r] == NO_PIECE; ++r)
                    m |= 1ULL << *r;
                if (*r != RAY_END)
                    m |= 1ULL << *r;
            }
        }
        }
        st->atk[c][i] = m;
    }
#endif
    st->attAlive[c] = slotUsed[c];
    st->attValid |= u8(1 << c);
}

// The transposed table computed the slow and obvious way, for pos_is_ok()
void Position::reference_attacks(u64 (*out)[16]) const {

    std::memset(out, 0, sizeof(u64) * COLOR_NB * 16);
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
    {
        const Piece pc = board[s];
        if (pc == NO_PIECE)
            continue;
        for (Square t = SQ_A1; t <= SQ_H8; ++t)
        {
            const bool hit = type_of(pc) == PAWN ? pawn_attacks(color_of(pc), s, t)
                                                 : s != t && piece_attacks(board.data(), type_of(pc), s, t, SQ_NONE);
            if (hit)
                out[color_of(pc)][slotOf[s]] |= 1ULL << t;
        }
    }
}

#else  // per-square table

void Position::compute_attacks(Color c) const {

    // Each colour's table is lazy on its own: the search asks only about the
    // pieces of the side not to move (checkers, king-move legality, threats by
    // lesser pieces, the SEE shortcut), so most positions make one colour only
    const u8         bitC = u8(1 << c);
    const StateInfo* a    = st;
    u16              dirty;
    Square           ch[4 * MaxAttDepth];
    int              n = 0;

    for (int depth = 0;; ++depth)
    {
        if ((a->attValid & bitC) && a->attOwner == posId)
            break;
        if (depth == MaxAttDepth || !a->previous || a->attOwner != posId)
        {
#ifdef MB_ATT_STATS
            attStats.full++;
#endif
            attacks_from(nullptr, c, slotUsed[c]);
            return;
        }
        for (int i = 0; i < a->nChanged; ++i)
            ch[n++] = a->changedSq[i];
        a = a->previous;
    }

    const u16 sliders = slider_slots(c);

    dirty = a->attAlive[c] ^ slotUsed[c];
    for (int i = 0; i < n; ++i)
    {
        const Square x = ch[i];
        dirty |= a->att[c][x] & sliders;
        if (board[x] != NO_PIECE && color_of(board[x]) == c)
            dirty |= u16(1 << slotOf[x]);
    }
#ifdef MB_ATT_STATS
    {
        int depth = 0;
        for (const StateInfo* x = st; x != a; x = x->previous)
            depth++;
        attStats.depth[depth]++;
        attStats.dirty += popcount(dirty & slotUsed[c]);
    }
#endif
    attacks_from(a, c, dirty);
}

// st->att[c] = anc->att[c] (zero when anc is null) with the bits of the dirty
// slots cleared and the attacks of the dirty slots in use added
void Position::attacks_from(const StateInfo* anc, Color c, u16 dirty) const {

#ifdef MB_SIMD
    // The table of a colour is 2 vector registers: squares 0-31 / 32-63 as
    // 16-bit lanes. A slot's attacks come as a 64-bit lane mask
    // (piece_attack_mask); adding them is one masked add per half (the bit is
    // known to be clear).
    const __m512i keep = _mm512_set1_epi16(short(~dirty));
    __m512i       lo   = anc ? _mm512_and_si512(_mm512_load_si512(anc->att[c]), keep) : _mm512_setzero_si512();
    __m512i       hi   = anc ? _mm512_and_si512(_mm512_load_si512(anc->att[c] + 32), keep) : _mm512_setzero_si512();
    const __m512i bv   = board_vec(board.data());
    for (u64 d = slot_square_mask(bv, slotOf, c, dirty); d; d &= d - 1)
    {
        const Square  sq  = Square(__builtin_ctzll(d));
        const u64     m   = piece_attack_mask(bv, board[sq], sq);
        const __m512i bit = _mm512_set1_epi16(short(1 << slotOf[sq]));
        lo                = _mm512_mask_add_epi16(lo, __mmask32(m), lo, bit);
        hi                = _mm512_mask_add_epi16(hi, __mmask32(m >> 32), hi, bit);
    }
    _mm512_store_si512(st->att[c], lo);
    _mm512_store_si512(st->att[c] + 32, hi);
#else
    if (anc)
        for (int s = 0; s < SQUARE_NB; ++s)
            st->att[c][s] = anc->att[c][s] & ~dirty;
    else
        std::memset(st->att[c], 0, sizeof(st->att[c]));
    for (unsigned dm = dirty & slotUsed[c]; dm; dm &= dm - 1)
    {
        const int    i   = __builtin_ctz(dm);
        const Square sq  = slot_square_scalar(c, i);
        const Piece  pc  = board[sq];
        const u16    bit = u16(1 << i);
        u16*         t   = st->att[c];
        switch (type_of(pc))
        {
        case PAWN :
            for (const i8* x = PawnAttTo[c][sq].data(); *x >= 0; ++x)
                t[*x] |= bit;
            break;
        case KNIGHT :
            for (const i8* x = KnightTo[sq].data(); *x >= 0; ++x)
                t[*x] |= bit;
            break;
        case KING :
            for (const i8* x = KingTo[sq].data(); *x >= 0; ++x)
                t[*x] |= bit;
            break;
        default : {
            const PieceType pt = type_of(pc);
            for (int dd = pt == BISHOP ? 4 : 0; dd < (pt == ROOK ? 4 : 8); ++dd)
            {
                const i8* r = ray(sq, dd);
                for (; board[*r] == NO_PIECE; ++r)
                    t[*r] |= bit;
                if (*r != RAY_END)
                    t[*r] |= bit;
            }
        }
        }
    }
#endif
    st->attAlive[c] = slotUsed[c];
    st->attValid |= u8(1 << c);
}

// The attack table computed the slow and obvious way, for pos_is_ok()
void Position::reference_attacks(u16 (*out)[SQUARE_NB]) const {

    std::memset(out, 0, sizeof(u16) * COLOR_NB * SQUARE_NB);
    for (Square s = SQ_A1; s <= SQ_H8; ++s)
    {
        const Piece pc = board[s];
        if (pc == NO_PIECE)
            continue;
        for (Square t = SQ_A1; t <= SQ_H8; ++t)
        {
            const bool hit = type_of(pc) == PAWN ? pawn_attacks(color_of(pc), s, t)
                                                 : s != t && piece_attacks(board.data(), type_of(pc), s, t, SQ_NONE);
            if (hit)
                out[color_of(pc)][t] |= u16(1 << slotOf[s]);
        }
    }
}

#endif  // MB_ATT_T

// Tests whether a pseudo-legal move is legal
bool Position::legal(Move m) const {

    assert(m.is_ok());

    Color  us   = sideToMove;
    Square from = m.from_sq();
    Square to   = m.to_sq();

    assert(color_of(moved_piece(m)) == us);
    assert(piece_on(square<KING>(us)) == make_piece(us, KING));

    // Castling moves generation does not check if the castling path is clear of
    // enemy attacks, it is delayed at a later time: now!
    if (m.type_of() == CASTLING)
    {
        // After castling, the rook and king final positions are the same in
        // Chess960 as they would be in standard chess.
        to             = relative_square(us, to > from ? SQ_G1 : SQ_C1);
        Direction step = to > from ? WEST : EAST;

        for (Square s = to; s != from; s += step)
            if (attacked_by(~us, s))
                return false;

        // In case of Chess960, verify if the Rook blocks some checks.
        // For instance an enemy queen in SQ_A1 when castling rook is in SQ_B1.
        return !chess960 || !is_blocker(us, m.to_sq());
    }

    // If the moving piece is a king, check whether the destination square is
    // attacked by the opponent.
    if (type_of(piece_on(from)) == KING)
        return !attacked_by(~us, to, from);

    // A non-king move is legal if and only if it is not pinned or it
    // is moving along the ray towards or away from the king.
    // SF: !(blockers_for_king(us) & from) || line_bb(from, to) & pieces(us, KING)
    return !is_blocker(us, from) || on_line(from, to, square<KING>(us));
}


// Takes a random move and tests whether the move is
// pseudo-legal. It is used to validate moves from TT that can be corrupted
// due to SMP concurrent access or hash position key aliasing.
bool Position::pseudo_legal(const Move m) const {

    Color  us   = sideToMove;
    Square from = m.from_sq();
    Square to   = m.to_sq();
    Piece  pc   = moved_piece(m);

    // Use a slower but simpler function for uncommon cases
    // yet we skip the legality check of MoveList<LEGAL>().
    if (m.type_of() != NORMAL)
        return checkers() ? MoveList<EVASIONS>(*this).contains(m)
                          : MoveList<NON_EVASIONS>(*this).contains(m);

    // Is not a promotion, so the promotion piece must be empty
    assert(m.promotion_type() - KNIGHT == NO_PIECE_TYPE);

    // If the 'from' square is not occupied by a piece belonging to the side to
    // move, the move is obviously not legal.
    if (pc == NO_PIECE || color_of(pc) != us)
        return false;

    // The destination square cannot be occupied by a friendly piece
    if (board[to] != NO_PIECE && color_of(board[to]) == us)
        return false;

    // Handle the special case of a pawn move
    if (type_of(pc) == PAWN)
    {
        // We have already handled promotion moves, so destination cannot be on the 8th/1st rank
        if (rank_of(to) == RANK_8 || rank_of(to) == RANK_1)
            return false;

        // Check if it's a valid capture, single push, or double push
        const bool isCapture = pawn_attacks(us, from, to) && board[to] != NO_PIECE
                            && color_of(board[to]) == ~us;
        const bool isSinglePush = (from + pawn_push(us) == to) && empty(to);
        const bool isDoublePush = (from + 2 * pawn_push(us) == to)
                               && (relative_rank(us, from) == RANK_2) && empty(to)
                               && empty(to - pawn_push(us));

        if (!(isCapture || isSinglePush || isDoublePush))
            return false;
    }
    else if (!piece_attacks(board.data(), type_of(pc), from, to, SQ_NONE))
        return false;

    if (checkers() && type_of(pc) != KING)
    {
        // In double check, only a king move can evade
        if (checkers() > 1)
            return false;

        // The move must block the check or capture the checker
        if (!between_incl(square<KING>(us), checker_sq(0), to))
            return false;
    }

    return true;
}


// Tests whether a pseudo-legal move gives a check
bool Position::gives_check(Move m) const {

    assert(m.is_ok());
    assert(color_of(moved_piece(m)) == sideToMove);

    Square from = m.from_sq();
    Square to   = m.to_sq();
    Square ksq  = square<KING>(~sideToMove);

    // Is there a direct check?
    if (gives_direct_check(type_of(piece_on(from)), to))
        return true;

    // Is there a discovered check?
    if (is_blocker(~sideToMove, from))
        return !on_line(from, to, ksq) || m.type_of() == CASTLING;

    switch (m.type_of())
    {
    case NORMAL :
        return false;

    case PROMOTION :
        // SF: attacks_bb(promotion, to, pieces() ^ from) & ksq
        return piece_attacks(board.data(), m.promotion_type(), to, ksq, from);

    // En passant capture with check? We have already handled the case of direct
    // checks and ordinary discovered check, so the only case we need to handle
    // is the unusual case of a discovered check through the captured pawn.
    case EN_PASSANT : {
        Square capsq = make_square(file_of(to), rank_of(from));
        PieceArray b = board;  // a copy, with the OFFBOARD sentinel b[64]
        b[to]    = b[from];
        b[from]  = NO_PIECE;
        b[capsq] = NO_PIECE;
        return slider_hits_on_board(b, sideToMove, ksq);
    }
    default :  //CASTLING
    {
        // Castling is encoded as 'king captures the rook'
        Square rto = relative_square(sideToMove, to > from ? SQ_F1 : SQ_D1);
        return gives_direct_check(ROOK, rto);
    }
    }
}


// Makes a move, and saves all information necessary
// to a StateInfo object. The move is assumed to be legal. Pseudo-legal
// moves should be filtered out before this function is called.
// If a pointer to the TT table is passed, the entry for the new position
// will be prefetched, and likewise for shared history.
void Position::do_move(Move                      m,
                       StateInfo&                newSt,
                       int                       givesCheck,
                       Dirties&                  dirties,
                       const TranspositionTable* tt      = nullptr,
                       const SharedHistories*    history = nullptr) {

    assert(m.is_ok());
    assert(&newSt != st);

    Key k = st->key ^ Zobrist::side;

    // Copy some fields of the old state to our new StateInfo object except the
    // ones which are going to be recalculated from scratch anyway and then switch
    // our state pointer to point to the new (ready to be updated) state.
    std::memcpy(&newSt, st, offsetof(StateInfo, key));
    newSt.previous = st;
    newSt.attValid = 0;  // the attack table is computed on first use
    newSt.attOwner = posId;
    st             = &newSt;

    // Increment ply counters. In particular, rule50 will be reset to zero later on
    // in case of a capture or a pawn move.
    ++gamePly;
    ++st->rule50;
    ++st->pliesFromNull;

    auto& dpps = dirties.dirtyPawnPairs;
    auto& dts  = dirties.dirtyThreats;
    auto& dp   = dirties.dirtyPiece;

    Color  us       = sideToMove;
    Color  them     = ~us;
    Square from     = m.from_sq();
    Square to       = m.to_sq();
    Piece  pc       = piece_on(from);
    Piece  captured = m.type_of() == EN_PASSANT ? make_piece(them, PAWN) : piece_on(to);

    dp.pc     = pc;
    dp.from   = from;
    dp.to     = to;
    dp.add_sq = SQ_NONE;

    assert(color_of(pc) == us);
    assert(captured == NO_PIECE || color_of(captured) == (m.type_of() != CASTLING ? them : us));
    assert(type_of(captured) != KING);

    // Pawn-pair features: only note which pawns change (see DirtyPawnPairs);
    // the pawn lists are copied after the move, below.
    dpps.mover = us;
    dpps.from  = SQ_NONE;
    dpps.to    = SQ_NONE;
    dpps.capSq = SQ_NONE;
    if (type_of(pc) == PAWN)
    {
        dpps.from = from;
        dpps.to   = m.type_of() == PROMOTION ? SQ_NONE : to;
    }
    if (type_of(captured) == PAWN)
        dpps.capSq = m.type_of() == EN_PASSANT ? to - pawn_push(us) : to;

    Square rfrom = SQ_NONE, rto = SQ_NONE;  // castling rook squares

    if (m.type_of() == CASTLING)
    {
        assert(pc == make_piece(us, KING));
        assert(captured == make_piece(us, ROOK));

        // Note: do_castling() turns 'to' into the king's landing square
        do_castling<true>(us, from, to, rfrom, rto, &dts, &dp);

        k ^= Zobrist::psq[captured][rfrom] ^ Zobrist::psq[captured][rto];
        st->nonPawnKey[us] ^= Zobrist::psq[captured][rfrom] ^ Zobrist::psq[captured][rto];
        captured = NO_PIECE;
    }
    else if (captured)
    {
        Square capsq = to;

        // If the captured piece is a pawn, update pawn hash key, otherwise
        // update non-pawn material.
        if (type_of(captured) == PAWN)
        {
            if (m.type_of() == EN_PASSANT)
            {
                capsq -= pawn_push(us);

                assert(pc == make_piece(us, PAWN));
                assert(to == st->epSquare);
                assert(relative_rank(us, to) == RANK_6);
                assert(piece_on(to) == NO_PIECE);
                assert(piece_on(capsq) == make_piece(them, PAWN));

                // Update board and piece lists in ep case, normal captures are updated later
                st->capturedSlot = slotOf[capsq];
                remove_piece(capsq, &dts);
            }

            st->pawnKey ^= Zobrist::psq[captured][capsq];
        }
        else
        {
            st->nonPawnMaterial[them] -= PieceValue[captured];
            st->nonPawnKey[them] ^= Zobrist::psq[captured][capsq];

            if (type_of(captured) <= BISHOP)
                st->minorPieceKey ^= Zobrist::psq[captured][capsq];
        }

        dp.remove_pc = captured;
        dp.remove_sq = capsq;

        k ^= Zobrist::psq[captured][capsq];
        st->materialKey ^=
          Zobrist::psq[captured][8 + pieceCount[captured] - (m.type_of() != EN_PASSANT)];

        // Reset rule 50 counter
        st->rule50 = 0;
    }
    else
        dp.remove_sq = SQ_NONE;

    // Update hash key
    k ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];

    // Reset en passant square
    if (st->epSquare != SQ_NONE)
    {
        k ^= Zobrist::enpassant[file_of(st->epSquare)];
        st->epSquare = SQ_NONE;
    }

    // Update castling rights.
    k ^= Zobrist::castling[st->castlingRights];
    st->castlingRights &= ~(castlingRightsMask[from] | castlingRightsMask[to]);
    k ^= Zobrist::castling[st->castlingRights];

    // If the moving piece is a pawn do some special extra work
    if (type_of(pc) == PAWN)
    {
        // Check if the en passant square needs to be set. Accurate e.p. info is needed
        // for correct zobrist key generation and 3-fold checking.
        if ((int(to) ^ int(from)) == 16)
        {
            Square      epSquare = to - pawn_push(us);
            const Piece theirP   = make_piece(them, PAWN);

            // SF: pawns = attacks_bb<PAWN>(epSquare, us) & pieces(them, PAWN)
            Square pawns[2];
            int    np = 0;
            for (const i8* t = PawnAttTo[us][epSquare].data(); *t >= 0; ++t)
                if (board[*t] == theirP)
                    pawns[np++] = Square(*t);

            // If there are no pawns attacking the ep square, ep is not possible.
            if (np)
            {
                Square     ksq  = square<KING>(them);
                StateInfo* prev = st->previous;

                // The enemy blockers of the position before the move; the
                // board is not changed yet, so they can be computed now
                if (!(prev->blockersValid & (1 << them)))
                {
                    st = prev;
                    compute_blockers(them);
                    st = &newSt;
                }

                // SF: blockersForKing[them] of the position before the move
                auto wasBlocker = [&](Square s) {
                    const int d = DirTo[ksq][s];
                    return d >= 0 && prev->blocker[them][d] == s;
                };

                bool noDiscovery = !wasBlocker(from) || file_of(from) == file_of(ksq);

                // If the pawn gives discovered check, ep is never legal. Else, if at least one
                // pawn was not a blocker for the enemy king or lies on the same line as the
                // enemy king and en passant square, a legal capture exists.
                bool ok = false;
                for (int i = 0; i < np; ++i)
                    ok |= !wasBlocker(pawns[i]) || on_line(epSquare, ksq, pawns[i]);

                if (noDiscovery && ok)
                {
                    st->epSquare = epSquare;
                    k ^= Zobrist::enpassant[file_of(epSquare)];
                }
            }
        }

        else if (m.type_of() == PROMOTION)
        {
            PieceType pt        = m.promotion_type();
            Piece     promotion = make_piece(us, pt);

            assert(relative_rank(us, to) == RANK_8);
            assert(pt >= KNIGHT && pt <= QUEEN);

            dp.add_pc = promotion;
            dp.add_sq = to;
            dp.to     = SQ_NONE;

            // Update hash keys
            // Zobrist::psq[pc][to] is zero, so we don't need to clear it
            k ^= Zobrist::psq[promotion][to];
            st->materialKey ^= Zobrist::psq[promotion][8 + pieceCount[promotion]]
                             ^ Zobrist::psq[pc][8 + pieceCount[pc] - 1];
            st->nonPawnKey[us] ^= Zobrist::psq[promotion][to];

            if (pt <= BISHOP)
                st->minorPieceKey ^= Zobrist::psq[promotion][to];

            // Update material
            st->nonPawnMaterial[us] += PieceValue[promotion];
        }

        // Update pawn hash key
        st->pawnKey ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];

        // Reset rule 50 draw counter
        st->rule50 = 0;
    }

    else
    {
        st->nonPawnKey[us] ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];

        if (type_of(pc) <= BISHOP)
            st->minorPieceKey ^= Zobrist::psq[pc][from] ^ Zobrist::psq[pc][to];
    }

    if (tt)
        prefetch(tt->first_entry(adjust_key50(k)));

    // Update the key with the final value
    st->key = k;

    if (history)
    {
        prefetch(&history->pawn_entry(*this)[pc][to]);
        prefetch(&history->pawn_correction_entry(*this));
        prefetch(&history->minor_piece_correction_entry(*this));
        prefetch(&history->nonpawn_correction_entry<WHITE>(*this));
        prefetch(&history->nonpawn_correction_entry<BLACK>(*this));
    }

    // Move the piece. The tricky Chess960 castling is handled earlier
    if (m.type_of() != CASTLING)
    {
        Piece toPc = pc;
        if (m.type_of() == PROMOTION)
            toPc = make_piece(us, m.promotion_type());

        if (captured && m.type_of() != EN_PASSANT)
        {
            st->capturedSlot = slotOf[to];
            capture_piece(from, to, toPc, &dts);
        }
        else if (pc == toPc)
            move_piece(from, to, &dts);
        else
        {
            const int slot = slotOf[from];  // the promoted piece keeps the pawn's slot
            remove_piece(from, &dts);
            put_piece(toPc, to, &dts, slot);
        }
    }

    // The pawns after the move, for the lazy pawn-pair update
    if (dpps.from != SQ_NONE || dpps.capSq != SQ_NONE)
        for (Color c : {WHITE, BLACK})
        {
            const Piece p = make_piece(c, PAWN);
            dpps.n[c]     = u8(pieceCount[p]);
            std::memcpy(dpps.pawns[c], pieceList[p], sizeof(dpps.pawns[c]));
        }

    // Set capture piece
    st->capturedPiece = captured;

    sideToMove = ~sideToMove;

    // The blockers and the attack table are computed when first needed (see
    // StateInfo): note the squares whose content changed, and whether our king
    // moved. Done before the checkers, which use the attack table.
    {
        st->blockersValid = 0;
        st->checkSqValid  = 0;
        st->blockersFull  = type_of(pc) == KING ? u8(1 << us) : 0;
        st->changedSq[0]  = from;
        st->changedSq[1]  = to;
        int n             = 2;
        if (m.type_of() == EN_PASSANT)
            st->changedSq[n++] = to - pawn_push(us);
        else if (m.type_of() == CASTLING)
        {
            // 'to' is already the king's landing square
            st->changedSq[n++] = rfrom;
            st->changedSq[n++] = rto;
        }
        st->nChanged = u8(n);
    }

    // Calculate checkers (if move gives check). SF: attackers_to(ksq(them)) & pieces(us)
    if (givesCheck > 0)
        compute_checkers();
    else
        st->checkersCnt = givesCheck < 0 ? StateInfo::CheckersUnknown : 0;

    // Calculate the repetition info. It is the ply distance from the previous
    // occurrence of the same position, negative in the 3-fold case, or zero
    // if the position was not repeated.
    st->repetition = 0;
    int end        = std::min(st->rule50, st->pliesFromNull);
    if (end >= 4)
    {
        StateInfo* stp = st->previous->previous;
        for (int i = 4; i <= end; i += 2)
        {
            stp = stp->previous->previous;
            if (stp->key == st->key)
            {
                st->repetition = stp->repetition ? -i : i;
                break;
            }
        }
    }

    assert(pos_is_ok());

    assert(dp.pc != NO_PIECE);
    assert(!(bool(captured) || m.type_of() == CASTLING) ^ (dp.remove_sq != SQ_NONE));
    assert(dp.from != SQ_NONE);
    assert(!(dp.add_sq != SQ_NONE) ^ (m.type_of() == PROMOTION || m.type_of() == CASTLING));
}


// Unmakes a move. When it returns, the position should
// be restored to exactly the same state as before the move was made.
void Position::undo_move(Move m) {

    assert(m.is_ok());

    sideToMove = ~sideToMove;

    Color  us   = sideToMove;
    Square from = m.from_sq();
    Square to   = m.to_sq();
    Piece  pc   = piece_on(to);

    assert(empty(from) || m.type_of() == CASTLING);
    assert(type_of(st->capturedPiece) != KING);

    if (m.type_of() == PROMOTION)
    {
        assert(relative_rank(us, to) == RANK_8);
        assert(type_of(pc) == m.promotion_type());
        assert(type_of(pc) >= KNIGHT && type_of(pc) <= QUEEN);

        pc = make_piece(us, PAWN);
        swap_piece(to, pc);
    }

    if (m.type_of() == CASTLING)
    {
        Square rfrom, rto;
        do_castling<false>(us, from, to, rfrom, rto);
    }
    else
    {
        move_piece(to, from);  // Put the piece back at the source square

        if (st->capturedPiece)
        {
            Square capsq = to;

            if (m.type_of() == EN_PASSANT)
            {
                capsq -= pawn_push(us);

                assert(type_of(pc) == PAWN);
                assert(to == st->previous->epSquare);
                assert(relative_rank(us, to) == RANK_6);
                assert(piece_on(capsq) == NO_PIECE);
                assert(st->capturedPiece == make_piece(~us, PAWN));
            }

            put_piece(st->capturedPiece, capsq, nullptr, st->capturedSlot);  // Restore the captured piece, in its slot
        }
    }

    // Finally point our state pointer back to the previous state
    st = st->previous;
    --gamePly;

    assert(pos_is_ok());
}


inline void add_dirty_threat(DirtyThreats* const dts,
                             bool                putPiece,
                             Piece               pc,
                             Piece               threatened,
                             Square              s,
                             Square              threatenedSq) {
    dts->list.push_back({pc, threatened, s, threatenedSq, putPiece});
}


// Records the NNUE threat features that change when piece pc is put on
// (putPiece) or taken off square s. Mailbox version of Stockfish's function:
//  - first[d]: the first occupied square from s in each direction d
//  - a slider on first[d] that slides along d attacks s; when ComputeRay is
//    set the piece first[opposite(d)] behind s becomes attacked (put) or
//    unattacked (remove) by that slider ("discovered" threat), unless it is a
//    king, or both rayFrom and rayTo lie on the slider's ray through s
//    (SF: noRaysContaining = from | to for move_piece)
//  - the piece's own attacks and the knight/pawn attacks on s are direct threats
template<bool ComputeRay>
void Position::update_piece_threats(const BoardVec&     bv,
                                    Piece               pc,
                                    bool                putPiece,
                                    Square              s,
                                    DirtyThreats* const dts,
                                    Square              rayFrom,
                                    Square              rayTo) const {
#ifdef MB_EXP_NOTHREATS
    // Experiment only (docs/results.md): no NNUE threat features, to measure
    // their share of the perft time. The evaluation is wrong in such a build.
    return;
#endif
    ThreatFronts fr;
    threat_fronts(board.data(), s, fr, bv);
    emit_piece_threats<ComputeRay>(bv, pc, putPiece, s, dts, fr, rayFrom, rayTo);
}

// The body of update_piece_threats(), given the fronts of s (threat_fronts()
// in mailbox.h: per direction d the nearest occupied square from s, or
// SQ_NONE, the piece there, or OFFBOARD, and front_lane(fr, d), its lane).
template<bool ComputeRay>
void Position::emit_piece_threats([[maybe_unused]] const BoardVec& bv,
                                  Piece               pc,
                                  bool                putPiece,
                                  Square              s,
                                  DirtyThreats* const dts,
                                  const ThreatFronts& fr,
                                  Square              rayFrom,
                                  Square              rayTo) const {

    const PieceType pt = type_of(pc);

#ifdef MB_SIMD
    {
        // SIMD mailbox version of the code below. Every threat entry
        // (DirtyThreat: add << 31 | attacker << 20 | victim << 16 |
        // victimSq << 8 | attackerSq) is built in a vector, one lane per
        // front (8 lanes, by direction; the fronts arrive in 64-bit lanes,
        // see threat_fronts()) or per knight/pawn step square (16 lanes, of
        // which 0-11 are used, from the StepIdx gather); lane masks select
        // the threats and each vector is compress-stored at the end of the
        // list. No branch per threat. The order differs from the scalar code;
        // the accumulator update is a sum, so it does not matter.
        const __m512i  OFF  = _mm512_set1_epi8(char(OFFBOARD));
        const __m512i  P    = fr.pc;
        const __m512i  T    = _mm512_and_si512(P, _mm512_set1_epi64(7));
        const unsigned real = _mm512_test_epi64_mask(P, P) & ~_mm512_cmpeq_epi64_mask(P, _mm512_set1_epi64(OFFBOARD));
        const unsigned isQ  = _mm512_cmpeq_epi64_mask(T, _mm512_set1_epi64(QUEEN));
        const unsigned isK  = _mm512_cmpeq_epi64_mask(T, _mm512_set1_epi64(KING));
        // the mask of the opposite directions (d ^ 1)
        auto opp = [](unsigned m) { return ((m & 0x55) << 1) | ((m >> 1) & 0x55); };

        // Bit d set in SlideDirs[pc] when pc slides along direction d (a byte
        // shuffle; the upper bytes of each 64-bit lane are 0 and read entry 0)
        const __m512i  SlideDirs = _mm512_broadcast_i32x4(_mm_setr_epi8(
          0, 0, 0, char(0xF0), 0x0F, char(0xFF), 0, 0, 0, 0, 0, char(0xF0), 0x0F, char(0xFF), 0, 0));
        const __m512i  DirBit = _mm512_setr_epi64(1, 2, 4, 8, 16, 32, 64, 128);
        const unsigned hits   = _mm512_test_epi64_mask(_mm512_shuffle_epi8(SlideDirs, P), DirBit);

        const __m256i fsq = _mm512_cvtepi64_epi32(fr.sq);
        const __m256i fpc = _mm512_cvtepi64_epi32(P);
        const u32     add = u32(putPiece) << 31;
        // pc as the victim on s / as the attacker from s
        const u32 vic = add | u32(pc) << 16 | u32(s) << 8, att = add | u32(pc) << 20 | u32(s);

        // The list's size is read once and written back once at the end (a
        // read-modify-write of it per store made a dependency chain)
        DirtyThreat* const dst = dts->list.end_mut();
        unsigned           n   = 0;
        auto store = [&](__m512i v, unsigned m) {
            _mm512_storeu_si512(dst + n, _mm512_maskz_compress_epi32(__mmask16(m), v));
            n += __builtin_popcount(m);
        };
        auto store8 = [&](__m256i v, unsigned m) {
            _mm256_storeu_si256((__m256i*) (dst + n), _mm256_maskz_compress_epi32(__mmask8(m), v));
            n += __builtin_popcount(m);
        };
        auto done = [&]() {
            dts->list.grow(n);
            assert(dts->list.size() <= MaxDirtyThreats);
        };

        // Discovered threats: a slider on front d, through s, onto the front
        // opposite(d) (not a king; on a queen only by a queen). Skipped when
        // both rayFrom and rayTo lie on the slider's ray through s, which (s
        // being one of them) means the other one, o, does: beyond s, or
        // between s and the slider (closer to s than the slider's lane).
        if constexpr (ComputeRay)
        {
            unsigned skip = 0;
            if (rayFrom != SQ_NONE)
            {
                const Square o  = s == rayFrom ? rayTo : rayFrom;
                const int    dO = DirTo[s][o];
                if (dO >= 0)
                {
                    const int dist = std::max(std::abs(file_of(o) - file_of(s)),
                                              std::abs(rank_of(o) - rank_of(s)));
                    skip = (1u << opposite(dO)) | (unsigned(dist - 1 < front_lane(fr, dO)) << dO);
                }
            }
            const unsigned m = hits & opp(real & ~isK) & ~skip & (opp(~isQ & 0xFF) | isQ);
            if (m)
            {
                const __m256i OppIdx = _mm256_setr_epi32(1, 0, 3, 2, 5, 4, 7, 6);
                const __m256i v      = _mm256_or_si256(
                  _mm256_or_si256(_mm256_set1_epi32(int(add ^ (1u << 31))), _mm256_slli_epi32(fpc, 20)),
                  _mm256_or_si256(_mm256_or_si256(_mm256_slli_epi32(_mm256_permutevar8x32_epi32(fpc, OppIdx), 16),
                                                  _mm256_slli_epi32(_mm256_permutevar8x32_epi32(fsq, OppIdx), 8)),
                                  fsq));
                store8(v, m);
            }
        }

        if (pt == KING)
            return done();

        // Sliders on the fronts attacking pc (a queen only by a queen)
        if (const unsigned m = hits & (pt == QUEEN ? isQ : 0xFF))
            store8(_mm256_or_si256(_mm256_set1_epi32(int(vic)), _mm256_or_si256(_mm256_slli_epi32(fpc, 20), fsq)), m);

        // pc as a slider attacking its fronts (not kings; queens only as a queen)
        if (pt == BISHOP || pt == ROOK || pt == QUEEN)
        {
            const unsigned m = real & ~isK & (pt == ROOK ? 0x0F : pt == BISHOP ? 0xF0 : 0xFF)
                             & (pt == QUEEN ? 0xFF : ~isQ);
            if (m)
                store8(_mm256_or_si256(_mm256_set1_epi32(int(att)),
                                       _mm256_or_si256(_mm256_slli_epi32(fpc, 16), _mm256_slli_epi32(fsq, 8))),
                       m);
        }

        // Knight and pawn steps around s (StepIdx in mailbox.h): lanes 0-7
        // the knight squares, 8-9 / 10-11 the squares a white / black pawn
        // on s attacks (where a black / white pawn attacking s stands)
        const i8*     si = StepIdx[s].data();
        const __m128i G  = _mm512_castsi512_si128(
          _mm512_permutex2var_epi8(bv, _mm512_loadu_si512(si), OFF));
        const __m128i  GT    = _mm_and_si128(G, _mm_set1_epi8(7));
        const unsigned gReal = _mm_test_epi8_mask(G, G) & ~_mm_cmpeq_epi8_mask(G, _mm_set1_epi8(char(OFFBOARD)));
        const unsigned gKn   = _mm_cmpeq_epi8_mask(GT, _mm_set1_epi8(KNIGHT));
        const __m512i  gpc   = _mm512_cvtepu8_epi32(G);
        const __m512i  gsq   = _mm512_cvtepu8_epi32(_mm_loadu_si128((const __m128i*) si));

        // Threats of a knight or a pawn on s (a pawn: on knights and rooks)
        unsigned out = 0;
        if (pt == KNIGHT)
            out = gReal & ~_mm_cmpeq_epi8_mask(GT, _mm_set1_epi8(KING)) & 0xFF;
        else if (pt == PAWN)
            out = (gKn | _mm_cmpeq_epi8_mask(GT, _mm_set1_epi8(ROOK))) & (color_of(pc) == WHITE ? 0x300 : 0xC00);
        if (out)
            store(_mm512_or_si512(_mm512_set1_epi32(int(att)),
                                  _mm512_or_si512(_mm512_slli_epi32(gpc, 16), _mm512_slli_epi32(gsq, 8))),
                  out);

        // Knights (any colour) attacking pc, and pawns attacking a knight or
        // rook: a white pawn attacking s stands on lanes 10-11, a black one
        // on lanes 8-9
        unsigned in = gKn & 0xFF;
        if (pt == KNIGHT || pt == ROOK)
            in |= (_mm_cmpeq_epi8_mask(G, _mm_set1_epi8(W_PAWN)) & 0xC00)
                | (_mm_cmpeq_epi8_mask(G, _mm_set1_epi8(B_PAWN)) & 0x300);
        if (in)
            store(_mm512_or_si512(_mm512_set1_epi32(int(vic)), _mm512_or_si512(_mm512_slli_epi32(gpc, 20), gsq)), in);
        return done();
    }
#else
    const Square* first = fr.sq;

    // Sliders hitting s (SF: process_sliders)
    for (int d = 0; d < DIR_NB; ++d)
    {
        const Square sliderSq = first[d];
        if (sliderSq == SQ_NONE)
            continue;
        const Piece slider = board[sliderSq];
        if (!SliderOn[slider][is_diagonal(d)])
            continue;

        if constexpr (ComputeRay)
        {
            const Square q = first[opposite(d)];
            if (q != SQ_NONE && type_of(board[q]) != KING)
            {
                // ray_pass_bb(sliderSq, s): from the slider through s to the edge
                const int  away = opposite(d);
                const bool skip =
                  rayFrom != SQ_NONE && DirTo[sliderSq][rayFrom] == away && DirTo[sliderSq][rayTo] == away;
                if (!skip && can_slider_threat(board[q], slider))
                    add_dirty_threat(dts, !putPiece, slider, board[q], sliderSq, q);
            }
        }

        if (pt != KING && can_slider_threat(pc, slider))
            add_dirty_threat(dts, putPiece, slider, pc, sliderSq, s);
    }

    // Kings emit no direct threats
    if (pt == KING)
        return;

    // Outgoing threats of pc
    switch (pt)
    {
    case PAWN :
        for (const i8* t = PawnAttTo[color_of(pc)][s].data(); *t >= 0; ++t)
        {
            const Piece x = board[*t];
            if (type_of(x) == KNIGHT || type_of(x) == ROOK)
                add_dirty_threat(dts, putPiece, pc, x, s, Square(*t));
        }
        break;
    case KNIGHT :
        for (const i8* t = KnightTo[s].data(); *t >= 0; ++t)
        {
            const Piece x = board[*t];
            if (x != NO_PIECE && type_of(x) != KING)
                add_dirty_threat(dts, putPiece, pc, x, s, Square(*t));
        }
        break;
    default : {
        const int d0 = pt == BISHOP ? 4 : 0;
        const int d1 = pt == ROOK ? 4 : 8;
        for (int d = d0; d < d1; ++d)
        {
            const Square t = first[d];
            if (t == SQ_NONE)
                continue;
            const PieceType xt = type_of(board[t]);
            if (xt == KING || (xt == QUEEN && pt != QUEEN))
                continue;
            add_dirty_threat(dts, putPiece, pc, board[t], s, t);
        }
    }
    }

    // Incoming knight threats (any colour)
    for (const i8* t = KnightTo[s].data(); *t >= 0; ++t)
        if (type_of(board[*t]) == KNIGHT)
            add_dirty_threat(dts, putPiece, board[*t], pc, Square(*t), s);

    // Incoming pawn threats, only on knights and rooks
    if (pt == KNIGHT || pt == ROOK)
    {
        for (const i8* t = PawnAttTo[BLACK][s].data(); *t >= 0; ++t)
            if (board[*t] == W_PAWN)
                add_dirty_threat(dts, putPiece, W_PAWN, pc, Square(*t), s);
        for (const i8* t = PawnAttTo[WHITE][s].data(); *t >= 0; ++t)
            if (board[*t] == B_PAWN)
                add_dirty_threat(dts, putPiece, B_PAWN, pc, Square(*t), s);
    }
#endif
}

template void Position::update_piece_threats<true>(
  const BoardVec&, Piece, bool, Square, DirtyThreats* const, Square, Square) const;
template void Position::update_piece_threats<false>(
  const BoardVec&, Piece, bool, Square, DirtyThreats* const, Square, Square) const;

// Replaces the piece on s by pc (a capture or a promotion's undo). Stockfish
// updates the threats of the old piece (with s empty) and of the new piece,
// both without discovered rays; the rays from s are the same for both calls,
// so they are walked once.
void Position::swap_piece(Square s, Piece pc, DirtyThreats* const dts) {
    swap_piece_bv(s, pc, dts, board_vec(board.data()));
}

// swap_piece() with the board given as a vector too (its content on s does
// not matter: s is on none of its own rays and steps)
void Position::swap_piece_bv(Square s, Piece pc, DirtyThreats* const dts, const BoardVec& bv, int slot) {

    Piece old = board[s];
    if (slot < 0)
        slot = slotOf[s];  // the new piece takes the slot of the old one (promotion undo)

    remove_piece(s);

    ThreatFronts fr;
#ifdef MB_EXP_NOTHREATS
    if (false)
#else
    if (dts)
#endif
    {
        threat_fronts(board.data(), s, fr, bv);
        emit_piece_threats<false>(bv, old, false, s, dts, fr, SQ_NONE, SQ_NONE);
    }

    put_piece(pc, s, nullptr, slot);

#ifndef MB_EXP_NOTHREATS
    if (dts)
#else
    if (false)
#endif
        emit_piece_threats<false>(bv, pc, true, s, dts, fr, SQ_NONE, SQ_NONE);
}

// A capture: the piece on 'from' takes the piece on 'to' and becomes toPc
// there (a promotion, or the same piece). Stockfish: remove_piece(from, dts)
// then swap_piece(to, toPc, dts); here the board vector is loaded once.
void Position::capture_piece(Square from, Square to, Piece toPc, DirtyThreats* const dts) {

    BoardVec    bv = board_vec(board.data());
    const Piece pc = board[from];

    update_piece_threats(bv, pc, false, from, dts);
    const int slot = slotOf[from];  // the capturing piece keeps its slot
    board[from] = NO_PIECE;
    list_remove(pc, from);

    swap_piece_bv(to, toPc, dts, board_vec_set(bv, from, NO_PIECE), slot);
}


Key Position::prefetch_key(Move m) const {
    Square from     = m.from_sq();
    Square to       = m.to_sq();
    Piece  pc       = piece_on(from);
    Piece  captured = piece_on(to);
    Key    k        = st->key ^ Zobrist::side;

    k ^= Zobrist::psq[captured][to] ^ Zobrist::psq[pc][to] ^ Zobrist::psq[pc][from];

    if (captured || type_of(pc) == PAWN)
        return k;

    return adjust_key50<true>(k);
}

// Helper used to do/undo a castling move. This is a bit
// tricky in Chess960 where from/to squares can overlap.
template<bool Do>
void Position::do_castling(Color               us,
                           Square              from,
                           Square&             to,
                           Square&             rfrom,
                           Square&             rto,
                           DirtyThreats* const dts,
                           DirtyPiece* const   dp) {

    bool kingSide = to > from;
    rfrom         = to;  // Castling is encoded as "king captures friendly rook"
    rto           = relative_square(us, kingSide ? SQ_F1 : SQ_D1);
    to            = relative_square(us, kingSide ? SQ_G1 : SQ_C1);

    assert(!Do || dp);

    if (Do)
    {
        dp->to        = to;
        dp->remove_pc = dp->add_pc = make_piece(us, ROOK);
        dp->remove_sq              = rfrom;
        dp->add_sq                 = rto;
    }

    // Remove both pieces first since squares could overlap in Chess960. King
    // and rook keep their attack-table slots.
    const int kslot = slotOf[Do ? from : to], rslot = slotOf[Do ? rfrom : rto];
    remove_piece(Do ? from : to, dts);
    remove_piece(Do ? rfrom : rto, dts);
    put_piece(make_piece(us, KING), Do ? to : from, dts, kslot);
    put_piece(make_piece(us, ROOK), Do ? rto : rfrom, dts, rslot);
}


// Used to do a "null move": it flips
// the side to move without executing any move on the board.
void Position::do_null_move(StateInfo& newSt) {

    assert(!checkers());
    assert(&newSt != st);

    // The null move's state is a copy: make its blockers complete first
    blockers(WHITE);
    blockers(BLACK);

    std::memcpy(&newSt, st, sizeof(StateInfo));

    newSt.previous     = st;
    newSt.checkSqValid = 0;  // the other side moves now
    st                 = &newSt;

    if (st->epSquare != SQ_NONE)
    {
        st->key ^= Zobrist::enpassant[file_of(st->epSquare)];
        st->epSquare = SQ_NONE;
    }

    st->key ^= Zobrist::side;

    st->pliesFromNull = 0;
    st->capturedPiece = NO_PIECE;

    sideToMove = ~sideToMove;

    // The blockers do not depend on the side to move: they were copied with
    // the StateInfo above (Stockfish recomputes its check squares here).

    st->repetition = 0;

    assert(pos_is_ok());
}


// Must be used to undo a "null move"
void Position::undo_null_move() {

    assert(!checkers());

    st         = st->previous;
    sideToMove = ~sideToMove;
}


#ifdef MB_SIMD
// SIMD mailbox version. One byte gather of the board along the 8 rays from
// 'to' (as in fronts()) gives every lane's piece; everything after that is
// 64-bit lane-mask arithmetic, one bit per ray lane (a mask in ray order, not
// a set of squares):
//   k      occupied lanes ('from' and the used attackers taken out)
//   first  the front lane of each ray: k & ~(k - 0x01..01), no borrow across
//          rays because every ray's last lane is the OFFBOARD sentinel
//   canAtt lanes whose piece would attack 'to' if it were the front: a slider
//          moving along that ray, or on lane 0 a king or a pawn of the colour
//          that captures towards 'to'
//   att    = first & canAtt, the ray attackers now (recomputed after every
//          capture, which shows the X-ray attacker behind a used slider)
// Knights come from the StepIdx gather (lanes 0..7) as an 8-bit mask. The
// least valuable attacker is found from per-type lane masks; among equal
// types the lowest square is used, like Stockfish's lsb(). The pin test
// (Stockfish removes blockers_for_king(stm) from the attackers while a pinner
// of ~stm is still on the board) is done for the chosen attacker only: when
// it is pinned it is dropped for this turn and the next cheapest is taken,
// which picks the same piece as filtering all attackers first.
bool Position::see_ge(Move m, int threshold) const {

    assert(m.is_ok());

    // Only deal with normal moves, assume others pass a simple SEE
    if (m.type_of() != NORMAL)
        return VALUE_ZERO >= threshold;

    const Square from = m.from_sq(), to = m.to_sq();

    assert(piece_on(from) != NO_PIECE);

    int swap = PieceValue[piece_on(to)] - threshold;
    if (swap < 0)
        return false;

    swap = PieceValue[piece_on(from)] - swap;
    if (swap <= 0)
        return true;

    assert(color_of(piece_on(from)) == sideToMove);

#ifndef MB_NO_ATT
    // With an attack table already made for this position: no enemy piece
    // attacks 'to', and no enemy slider stands behind 'from' on the line
    // from 'to' (an X-ray once 'from' is vacated): the move is safe, as the
    // full exchange below would find (the opponent has no recapture)
#ifdef MB_ATT_SEE_FORCE
    if (true)
    {
        const Color them = ~sideToMove;
        if (!attackers_mask(them, to))
#else
    if (attack_known(~sideToMove))
    {
        const Color them = ~sideToMove;
        if (!known_attackers(them, to))
#endif
        {
            const u16 xs = known_attackers(them, from) & slider_slots(them);
            if (!xs)
                return true;
            Square    sq[16];
            const int n = slot_squares(them, xs, sq);
            const int d = DirTo[from][to];
            bool      x = false;
            for (int i = 0; i < n; ++i)
                x |= d >= 0 && DirTo[sq[i]][from] == d;
            if (!x)
                return true;
        }
    }
#endif

    constexpr u64 Lane0 = 0x0101010101010101ULL;
    const Piece*  bd    = board.data();
    const __m512i B     = _mm512_loadu_si512(bd);
    const __m512i Off   = _mm512_set1_epi8(char(OFFBOARD));
    const __m512i Seven = _mm512_set1_epi8(7);
    const __m512i Eight = _mm512_set1_epi8(8);
    const __m512i From  = _mm512_set1_epi8(char(from));

    // Rays: g = the board along the 8 rays
    const __m512i idx = _mm512_loadu_si512(Rays[to].data());
    const __m512i g   = _mm512_permutex2var_epi8(B, idx, Off);
    const __m512i T   = _mm512_and_si512(g, Seven);
    u64           k   = _mm512_test_epi8_mask(g, g) & ~_mm512_cmpeq_epi8_mask(idx, From);

    // Sliding directions of each piece (rook 0x0F, bishop 0xF0, queen 0xFF;
    // directions 0-3 are the rook ones) tested against each lane's ray bit
    const __m512i SlideDirs = _mm512_broadcast_i32x4(_mm_setr_epi8(
      0, 0, 0, char(0xF0), 0x0F, char(0xFF), 0, 0, 0, 0, 0, char(0xF0), 0x0F, char(0xFF), 0, 0));
    const __m512i DirOfLane = _mm512_setr_epi64(0x0101010101010101LL, 0x0202020202020202LL,
                                                0x0404040404040404LL, 0x0808080808080808LL,
                                                0x1010101010101010LL, 0x2020202020202020LL,
                                                0x4040404040404040LL, (long long) 0x8080808080808080ULL);
    const u64 slide = _mm512_test_epi8_mask(_mm512_shuffle_epi8(SlideDirs, g), DirOfLane);
    const u64 mK    = _mm512_cmpeq_epi8_mask(T, _mm512_set1_epi8(KING));
    // A white pawn attacking 'to' stands SW or SE of it (rays 5, 7), a black
    // one NE or NW (rays 4, 6), on lane 0
    const u64 pawnAdj = (_mm512_cmpeq_epi8_mask(g, _mm512_set1_epi8(W_PAWN)) & ((1ULL << 40) | (1ULL << 56)))
                      | (_mm512_cmpeq_epi8_mask(g, _mm512_set1_epi8(B_PAWN)) & ((1ULL << 32) | (1ULL << 48)));
    const u64 canAtt = slide | (Lane0 & (mK | pawnAdj));
    const u64 black  = _mm512_test_epi8_mask(g, Eight);
    const u64 rayCol[COLOR_NB] = {~black, black};

    // Knights: lanes 0..7 of the StepIdx gather
    const i8*      si = StepIdx[to].data();
    const __m512i  sx = _mm512_loadu_si512(si);
    const __m512i  G  = _mm512_permutex2var_epi8(B, sx, Off);
    unsigned       kn = unsigned(_mm512_cmpeq_epi8_mask(_mm512_and_si512(G, Seven), _mm512_set1_epi8(KNIGHT))
                           & ~_mm512_cmpeq_epi8_mask(sx, From))
                & 0xFF;
    const unsigned knBlack             = unsigned(_mm512_test_epi8_mask(G, Eight)) & 0xFF;
    const unsigned knCol[COLOR_NB]     = {~knBlack & 0xFF, knBlack};

    u64 first = k & ~(k - Lane0);
    u64 att   = first & canAtt;

    Color stm = sideToMove;

    // The opponent recaptures first; without any attacker of his the move is
    // safe (the usual case for a quiet move)
    if (!(att & rayCol[~stm]) && !(kn & knCol[~stm]))
        return true;

    // Lanes by piece type (after the early exit, which most calls take)
    const u64 mP = pawnAdj;
    const u64 mB = _mm512_cmpeq_epi8_mask(T, _mm512_set1_epi8(BISHOP));
    const u64 mR = _mm512_cmpeq_epi8_mask(T, _mm512_set1_epi8(ROOK));
    const u64 mQ = _mm512_cmpeq_epi8_mask(T, _mm512_set1_epi8(QUEEN));

    const i8* raySq = Rays[to][0].data();  // lane -> square (Rays[to] is 64 contiguous bytes)

    // The lane of the lowest square among the lanes in c (c != 0)
    auto lowest = [](u64 c, const i8* sqOf) {
        int lane = __builtin_ctzll(c);
        for (c &= c - 1; c; c &= c - 1)
        {
            const int l = __builtin_ctzll(c);
            if (sqOf[l] < sqOf[lane])
                lane = l;
        }
        return lane;
    };

    // Squares taken out of 'occupied' so far, besides from and to (only the
    // pin test needs them)
    Square used[32];
    int    nused   = 0;
    auto   removed = [&](Square s) {
        if (s == from || s == to)
            return true;
        for (int i = 0; i < nused; ++i)
            if (used[i] == s)
                return true;
        return false;
    };

    // Pinners per colour (Stockfish's st->pinners[]), found only when a chosen
    // attacker is a blocker (rare)
    Square pinners[COLOR_NB][16];
    int    npin[COLOR_NB] = {-1, -1};
    auto   pinned         = [&](Color c, Square s) {
        if (!is_blocker(c, s))
            return false;
        if (npin[~c] < 0)
            npin[~c] = pinners_of(c, pinners[~c]);
        for (int i = 0; i < npin[~c]; ++i)
            if (!removed(pinners[~c][i]))
                return true;
        return false;
    };

    int res = 1;

    while (true)
    {
        stm = ~stm;

        u64       ra = att & rayCol[stm];
        unsigned  na = kn & knCol[stm];
        PieceType pt;
        int       lane;
        Square    sq;

        // Least valuable attacker of stm that may take part
        while (true)
        {
            u64 c;
            if ((c = ra & mP))
                pt = PAWN, lane = lowest(c, raySq);
            else if (na)
                pt = KNIGHT, lane = lowest(na, si);
            else if ((c = ra & mB))
                pt = BISHOP, lane = lowest(c, raySq);
            else if ((c = ra & mR))
                pt = ROOK, lane = lowest(c, raySq);
            else if ((c = ra & mQ))
                pt = QUEEN, lane = lowest(c, raySq);
            else if ((c = ra & mK))
                pt = KING, lane = __builtin_ctzll(c);
            else
                return bool(res);  // stm has no more attackers: stm loses

            sq = Square(pt == KNIGHT ? si[lane] : raySq[lane]);
            if (!pinned(stm, sq))
                break;
            if (pt == KNIGHT)
                na &= ~(1u << lane);
            else
                ra &= ~(1ULL << lane);
        }

        res ^= 1;

        // If we "capture" with the king but the opponent still has attackers,
        // reverse the result.
        if (pt == KING)
            return (att & rayCol[~stm]) || (kn & knCol[~stm]) ? res ^ 1 : res;

        if (pt == QUEEN)
        {
            swap = QueenValue - swap;
            //  implies that the previous recapture was done by a higher rated piece than a Queen (King is excluded)
            assert(swap >= res);
        }
        else if ((swap = PieceValue[pt] - swap) < res)
            break;

        // Remove the attacker; a used ray piece uncovers the next lane of its ray
        used[nused++] = sq;
        if (pt == KNIGHT)
            kn &= ~(1u << lane);
        else
        {
            k &= ~(1ULL << lane);
            first = k & ~(k - Lane0);
            att   = first & canAtt;
        }
    }

    return bool(res);
}
#else
// Scalar mailbox version.
// Tests if the SEE (Static Exchange Evaluation)
// value of the move is greater or equal to the given threshold. We'll use an
// algorithm similar to alpha-beta pruning with a null window.
//
// Mailbox version: a local copy of the board plays the role of Stockfish's
// 'occupied' bitboard; for each of the 8 directions from 'to' we keep the
// front attacker of the ray (rescanning the ray when it is captured, which
// reveals x-rays exactly as Stockfish's recomputed slider attacks do), plus
// the knights that attack 'to'. Among the least valuable attackers the one on
// the lowest square is used, like Stockfish's lsb().
bool Position::see_ge(Move m, int threshold) const {

    assert(m.is_ok());

    // Only deal with normal moves, assume others pass a simple SEE
    if (m.type_of() != NORMAL)
        return VALUE_ZERO >= threshold;

    Square from = m.from_sq(), to = m.to_sq();

    assert(piece_on(from) != NO_PIECE);

    int swap = PieceValue[piece_on(to)] - threshold;
    if (swap < 0)
        return false;

    swap = PieceValue[piece_on(from)] - swap;
    if (swap <= 0)
        return true;

    assert(color_of(piece_on(from)) == sideToMove);

    // No board copy: the squares Stockfish takes out of 'occupied' are 'from',
    // 'to' and the attackers already used. Each direction from 'to' keeps a
    // cursor at its front piece; a used slider is passed by moving the cursor
    // on (the X-ray attacker behind it shows up), a used knight is dropped from
    // the knight list. 'from' and 'to' count as empty during the scans.
    const Piece* bd = board.data();
    const i8*    cur[DIR_NB];
    Square       front[DIR_NB];

    // Front attacker of ray d, scanning from r on, or SQ_NONE
    auto scan = [&](int d, const i8* r) -> Square {
        const i8* r0 = ray(to, d);
        do
            r = next_occupied(bd, r);
        while (*r == from && ++r);
        cur[d] = r;
        if (*r == RAY_END)
            return SQ_NONE;
        const Piece pc = bd[*r];
        if (SliderOn[pc][is_diagonal(d)])
            return Square(*r);
        if (r == r0
            && (type_of(pc) == KING
                || (type_of(pc) == PAWN && pawn_attacks(color_of(pc), Square(*r), to))))
            return Square(*r);
        return SQ_NONE;
    };

    Square knights[8];
    int    nk = 0;

    {
        // First scan of all 8 rays at once (see fronts() in mailbox.h)
        Fronts f;
        fronts(bd, to, from, f);
        for (int d = 0; d < DIR_NB; ++d)
        {
            cur[d]         = ray(to, d) + f.lane[d];
            const Piece pc = f.pc[d];
            front[d] =
              f.sq[d] != SQ_NONE
                  && (SliderOn[pc][is_diagonal(d)]
                      || (f.lane[d] == 0
                          && (type_of(pc) == KING
                              || (type_of(pc) == PAWN && pawn_attacks(color_of(pc), f.sq[d], to)))))
                ? f.sq[d]
                : SQ_NONE;
        }
    }

    for (const i8* t = KnightTo[to].data(); *t >= 0; ++t)
        if (type_of(bd[*t]) == KNIGHT && *t != from)
            knights[nk++] = Square(*t);

    // Squares taken out of 'occupied' so far, besides from and to
    Square used[32];
    int    nused   = 0;
    auto   removed = [&](Square s) {
        if (s == from || s == to)
            return true;
        for (int i = 0; i < nused; ++i)
            if (used[i] == s)
                return true;
        return false;
    };

    // Pinners per colour (Stockfish's st->pinners[]), found only when a
    // candidate attacker is a blocker (rare)
    Square pinners[COLOR_NB][16];
    int    npin[COLOR_NB] = {-1, -1};

    // Whether the piece of colour c on s may not attack: SF removes
    // blockers_for_king(c) from the attackers while pinners(~c) & occupied
    auto pinned = [&](Color c, Square s) {
        if (!is_blocker(c, s))
            return false;
        if (npin[~c] < 0)
            npin[~c] = pinners_of(c, pinners[~c]);
        for (int i = 0; i < npin[~c]; ++i)
            if (!removed(pinners[~c][i]))
                return true;
        return false;
    };

    Color stm = sideToMove;
    int   res = 1;

    while (true)
    {
        stm = ~stm;

        // Locate the least valuable attacker of stm (lowest square on ties)
        PieceType bestPt = NO_PIECE_TYPE;
        Square    bestSq = SQ_NONE;
        int       bestD  = -1;

        auto consider = [&](Square s, int d) {
            const Piece pc = bd[s];
            if (color_of(pc) != stm)
                return;
            const PieceType pt = type_of(pc);
            if (bestPt != NO_PIECE_TYPE && (pt > bestPt || (pt == bestPt && s > bestSq)))
                return;
            if (pinned(stm, s))
                return;
            bestPt = pt, bestSq = s, bestD = d;
        };

        for (int d = 0; d < DIR_NB; ++d)
            if (front[d] != SQ_NONE)
                consider(front[d], d);
        for (int i = 0; i < nk; ++i)
            consider(knights[i], -1 - i);

        // If stm has no more attackers then give up: stm loses
        if (bestPt == NO_PIECE_TYPE)
            break;

        res ^= 1;

        if (bestPt == KING)
        {
            // If we "capture" with the king but the opponent still has attackers,
            // reverse the result.
            for (int d = 0; d < DIR_NB; ++d)
                if (front[d] != SQ_NONE && color_of(bd[front[d]]) != stm)
                    return res ^ 1;
            for (int i = 0; i < nk; ++i)
                if (color_of(bd[knights[i]]) != stm)
                    return res ^ 1;
            return res;
        }

        const int value = bestPt == PAWN   ? PawnValue
                        : bestPt == KNIGHT ? KnightValue
                        : bestPt == BISHOP ? BishopValue
                        : bestPt == ROOK   ? RookValue
                                           : QueenValue;

        if (bestPt == QUEEN)
        {
            swap = QueenValue - swap;
            //  implies that the previous recapture was done by a higher rated piece than a Queen (King is excluded)
            assert(swap >= res);
        }
        else if ((swap = value - swap) < res)
            break;

        // Remove the attacker and add the X-ray attacker behind it
        used[nused++] = bestSq;
        if (bestD >= 0)
            front[bestD] = scan(bestD, cur[bestD] + 1);
        else
            knights[-1 - bestD] = knights[--nk];
    }

    return bool(res);
}
#endif

// Tests whether the position is drawn by 50-move rule
// or by repetition. It does not detect stalemates.
bool Position::is_draw(int ply) const {

    if (st->rule50 > 99 && (!checkers() || MoveList<LEGAL>(*this).size()))
        return true;

    return is_repetition(ply);
}

// Return a draw score if a position repeats once earlier but strictly
// after the root, or repeats twice before or at the root.
bool Position::is_repetition(int ply) const { return st->repetition && st->repetition < ply; }

// Tests whether there has been at least one repetition
// of positions since the last capture or pawn move.
bool Position::has_repeated() const {

    StateInfo* stc = st;
    int        end = std::min(st->rule50, st->pliesFromNull);
    while (end-- >= 4)
    {
        if (stc->repetition)
            return true;

        stc = stc->previous;
    }
    return false;
}


// Tests if the position has a move which draws by repetition.
// This function accurately matches the outcome of is_draw() over all legal moves.
bool Position::upcoming_repetition(int ply) const {

    int end = std::min(st->rule50, st->pliesFromNull);

    if (end < 3)
        return false;

    Key        originalKey = st->key;
    StateInfo* stp         = st->previous;
    Key        other       = originalKey ^ stp->key ^ Zobrist::side;

    for (int i = 3; i <= end; i += 2)
    {
        stp = stp->previous;
        other ^= stp->key ^ stp->previous->key ^ Zobrist::side;
        stp = stp->previous;

        if (other != 0)
            continue;

        Key moveKey = originalKey ^ stp->key;
        if (int j = H1(moveKey); cuckoo[j] == moveKey || (j = H2(moveKey), cuckoo[j] == moveKey))
        {
            Move   move = cuckooMove[j];
            Square s1   = move.from_sq();
            Square s2   = move.to_sq();

            // SF: !((between_bb(s1, s2) ^ s2) & pieces())
            if (path_clear(board.data(), s1, s2))
            {
                if (ply > i)
                    return true;

                // For nodes before or at the root, check that the move is a
                // repetition rather than a move to the current position.
                if (stp->repetition)
                    return true;
            }
        }
    }
    return false;
}


// Flips position with the white and black sides reversed. This
// is only useful for debugging e.g. for finding evaluation symmetry bugs.
std::optional<PositionSetError> Position::flip() {

    string            f, token;
    std::stringstream ss(fen());

    for (Rank r = RANK_8;; --r)  // Piece placement
    {
        std::getline(ss, token, r > RANK_1 ? '/' : ' ');
        f.insert(0, token + (f.empty() ? " " : "/"));

        if (r == RANK_1)
            break;
    }

    ss >> token;                        // Active color
    f += (token == "w" ? "B " : "W ");  // Will be lowercased later

    ss >> token;  // Castling availability
    f += token + " ";

    std::transform(f.begin(), f.end(), f.begin(),
                   [](unsigned char c) { return char(islower(c) ? toupper(c) : tolower(c)); });

    ss >> token;  // En passant square
    f += (token == "-" ? token : token.replace(1, 1, token[1] == '3' ? "6" : "3"));

    std::getline(ss, token);  // Half and full moves
    f += token;

    return set(f, is_chess960(), st);
}


bool Position::material_key_is_ok() const { return compute_material_key() == st->materialKey; }


// Performs some consistency checks for the position object
// and raise an assert if something wrong is detected.
// This is meant to be helpful when debugging.
bool Position::pos_is_ok() const {

    if ((sideToMove != WHITE && sideToMove != BLACK) || count<KING>(WHITE) != 1
        || count<KING>(BLACK) != 1 || piece_on(square<KING>(WHITE)) != W_KING
        || piece_on(square<KING>(BLACK)) != B_KING
        || (ep_square() != SQ_NONE && relative_rank(sideToMove, ep_square()) != RANK_6))
        assert(0 && "pos_is_ok: Default");

    if (attacked_on_board(board, sideToMove, square<KING>(~sideToMove)))
        assert(0 && "pos_is_ok: Kings");

    if (count<PAWN>(WHITE) > 8 || count<PAWN>(BLACK) > 8)
        assert(0 && "pos_is_ok: Pawns");

#ifdef MB_SIMD
    // The SIMD check squares against the scalar test (a fresh table, and the
    // stored one when it is valid)
    {
        u8 cs[SQUARE_NB];
        check_squares_simd(board_vec(board.data()), sideToMove, square<KING>(~sideToMove), cs);
        for (Square s = SQ_A1; s <= SQ_H8; ++s)
            for (PieceType pt = PAWN; pt <= KING; ++pt)
            {
                const bool ref = gives_direct_check_scalar(pt, s);
                if (bool((cs[s] >> pt) & 1) != ref
                    || (st->checkSqValid && bool((st->checkSq[s] >> pt) & 1) != ref))
                    assert(0 && "pos_is_ok: checkSq");
            }
    }
#endif

    for (Square s = SQ_A1; s <= SQ_H8; ++s)
        if (type_of(board[s]) == PAWN && (rank_of(s) == RANK_1 || rank_of(s) == RANK_8))
            assert(0 && "pos_is_ok: Pawns");

    if (ep_square() != SQ_NONE)
    {
        const Square ep  = ep_square();
        const Square cap = ep + pawn_push(~sideToMove);
        if (board[cap] != make_piece(~sideToMove, PAWN))
            assert(0 && "pos_is_ok: En passant square");
        bool anyLegal = false, anyPawn = false;
        for (const i8* t = PawnAttTo[~sideToMove][ep].data(); *t >= 0; ++t)
            if (board[*t] == make_piece(sideToMove, PAWN))
            {
                anyPawn = true;
                PieceArray b = board;  // a copy, with the OFFBOARD sentinel b[64]
                b[cap] = NO_PIECE;
                b[*t]  = NO_PIECE;
                b[ep]  = make_piece(sideToMove, PAWN);
                anyLegal |= !attacked_on_board(b, ~sideToMove, square<KING>(sideToMove));
            }
        if (!anyPawn || !anyLegal)
            assert(0 && "pos_is_ok: En passant square");
    }

    // Piece lists against the board
    int total[COLOR_NB] = {0, 0};
    for (Piece pc : Pieces)
    {
        if (pieceCount[pc] != std::count(board.begin(), board.end(), pc))
            assert(0 && "pos_is_ok: Pieces");
        for (int i = 0; i < pieceCount[pc]; ++i)
            if (board[pieceList[pc][i]] != pc || pieceIndex[pieceList[pc][i]] != i)
                assert(0 && "pos_is_ok: Piece lists");
        total[color_of(pc)] += pieceCount[pc];
    }
    for (Color c : {WHITE, BLACK})
        if (total[c] != pieceCount[make_piece(c, ALL_PIECES)] || total[c] > 16)
            assert(0 && "pos_is_ok: Piece counts");

    for (Color c : {WHITE, BLACK})
        for (CastlingRights cr : {c & KING_SIDE, c & QUEEN_SIDE})
        {
            if (!can_castle(cr))
                continue;

            if (piece_on(castling_rook_square(cr)) != make_piece(c, ROOK)
                || castlingRightsMask[castlingRookSquare[cr]] != cr
                || (castlingRightsMask[square<KING>(c)] & cr) != cr)
                assert(0 && "pos_is_ok: Castling");
        }

    assert(material_key_is_ok() && "pos_is_ok: materialKey");

    // The incrementally updated blockers must equal a full recomputation
    {
        // (with the scalar scan, which also checks the SIMD version)
        // Known checkers must be right (they are lazy after the short do_move)
    if (st->checkersCnt != StateInfo::CheckersUnknown)
    {
        // (with the ray scan, not the attack table: the same set, in any order)
        Square    ref[16];
        const int n   = attackers_of(~sideToMove, square<KING>(sideToMove), ref);
        const int cnt = st->checkersCnt;
        if (std::min(n, 2) != cnt
            || (cnt > 0 && std::find(ref, ref + n, st->checkerSq[0]) == ref + n)
            || (cnt > 1 && (std::find(ref, ref + n, st->checkerSq[1]) == ref + n
                            || st->checkerSq[0] == st->checkerSq[1])))
            assert(0 && "pos_is_ok: Checkers");
    }

    // The attack table and the slots: the stored table when it is valid; and,
    // for one position in four (by key), the lazy computation now, so the
    // incremental path is tested from ancestors 1..MaxAttDepth moves back
    {
        u16 used[COLOR_NB] = {0, 0};
        for (Square sq = SQ_A1; sq <= SQ_H8; ++sq)
        {
            const Piece pc = board[sq];
            if (pc == NO_PIECE)
                continue;
            const Color c   = color_of(pc);
            const u16   bit = u16(1 << slotOf[sq]);
            if (slotOf[sq] >= 16 || (used[c] & bit) || slotPc[c][slotOf[sq]] != pc)
                assert(0 && "pos_is_ok: Slots");
            used[c] |= bit;
        }
        for (Color c : {WHITE, BLACK})
            if (used[c] != slotUsed[c])
                assert(0 && "pos_is_ok: Slots used");
        if ((st->key & 3) == 0)
            (void) attackers_mask(Color((st->key >> 2) & 1), SQ_A1);
        if (st->attValid && st->attOwner == posId)
        {
#ifdef MB_ATT_T
            u64 ref[COLOR_NB][16];
            reference_attacks(ref);
            for (Color c : {WHITE, BLACK})
                if ((st->attValid & (1 << c))
                    && (std::memcmp(ref[c], st->atk[c], sizeof(ref[c])) || st->attAlive[c] != slotUsed[c]))
#else
            u16 ref[COLOR_NB][SQUARE_NB];
            reference_attacks(ref);
            for (Color c : {WHITE, BLACK})
                if ((st->attValid & (1 << c))
                    && (std::memcmp(ref[c], st->att[c], sizeof(ref[c])) || st->attAlive[c] != slotUsed[c]))
#endif
                    assert(0 && "pos_is_ok: Attack table");
        }
    }

    // Only the colours already computed (lazy blockers, see StateInfo)
        Square saved[COLOR_NB][DIR_NB];
        std::memcpy(saved, st->blocker, sizeof(saved));
        for (Color c : {WHITE, BLACK})
            if (st->blockersValid & (1 << c))
            {
                for (int d = 0; d < DIR_NB; ++d)
                    scan_blocker(c, square<KING>(c), d);
                if (std::memcmp(saved[c], st->blocker[c], sizeof(saved[c])))
                    assert(0 && "pos_is_ok: Blockers");
                // the per-square flags against the list
                for (Square sq = SQ_A1; sq <= SQ_H8; ++sq)
                    if (bool((st->blockerAt[sq] >> c) & 1)
                        != (std::find(saved[c], saved[c] + DIR_NB, sq) != saved[c] + DIR_NB))
                        assert(0 && "pos_is_ok: Blocker flags");
            }
    }

    return true;
}

}  // namespace Stockfish

#ifdef MB_ATT_STATS
namespace Stockfish {
AttStats::~AttStats() {
    u64 inc = 0;
    for (u64 d : depth)
        inc += d;
    std::fprintf(stderr, "att: full %llu incremental %llu (", (unsigned long long) full, (unsigned long long) inc);
    for (int i = 1; i <= Position::MaxAttDepth; ++i)
        std::fprintf(stderr, " d%d %llu", i, (unsigned long long) depth[i]);
    std::fprintf(stderr, ") dirty/inc %.2f\n", inc ? double(dirty) / inc : 0.0);
}
}
#endif
