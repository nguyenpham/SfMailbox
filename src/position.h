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

// SfMailbox: the board is a mailbox. Compared with Stockfish 19:
//
//  - byTypeBB[] / byColorBB[] are gone. The board is board[64] (one Piece per
//    square) plus a piece list per piece (pieceList[pc][..], with
//    pieceIndex[sq] giving the slot of the piece on sq), like BSG's
//    ChessBoard pieces[] + pieceList.
//  - Every attack question is answered by walking rays on board[] with the
//    tables of mailbox.h; there are no magic bitboards and no attack bitboards.
//  - The check information that Stockfish keeps as bitboards in StateInfo is
//    kept as squares:
//      checkersBB         -> checkerSq[2] + checkersCnt
//      blockersForKing[c] -> blocker[c][d]: for each of the 8 directions d
//                            from king c, the one piece (of either colour)
//                            that alone stands between the king and an enemy
//                            slider on that line, or SQ_NONE
//      pinners[c]         -> not stored; see_ge() finds the pinners when it
//                            needs them (walking on from the blockers)
//      checkSquares[pt]   -> SIMD mailbox: checkSq[64], one byte of piece-type
//                            bits per square, computed on first use; scalar
//                            mailbox: not stored, gives_direct_check(pt, to)
//                            tests a square with the DirTo table and one ray
//  - The semantics are kept bit-exact (see docs/design.md): with the same move
//    order, SfMailbox searches exactly the same tree as Stockfish 19.

#ifndef POSITION_H_INCLUDED
#define POSITION_H_INCLUDED

#include <array>
#include <cassert>
#include <deque>
#include <iosfwd>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>

#include "mailbox.h"

// Attack table layout (docs/attack-tables.md): by default the transposed form,
// one attack set per piece slot (StateInfo::atk); -DMB_ATT_U16 selects the
// per-square form (StateInfo::att, one 16-bit attacker set per square).
#ifndef MB_ATT_U16
    #define MB_ATT_T
#endif
#include "types.h"

namespace Stockfish {

class TranspositionTable;
struct SharedHistories;

// StateInfo struct stores information needed to restore a Position object to
// its previous state when we retract a move. Whenever a move is made on the
// board (by calling Position::do_move), a StateInfo object must be passed.

struct StateInfo {

    // Copied when making a move
    Key    materialKey;
    Key    pawnKey;
    Key    minorPieceKey;
    Key    nonPawnKey[COLOR_NB];
    Value  nonPawnMaterial[COLOR_NB];
    int    castlingRights;
    int    rule50;
    int    pliesFromNull;
    Square epSquare;

    // Not copied when making a move (will be recomputed anyhow)
    Key        key;
    StateInfo* previous;
    Piece      capturedPiece;
    int        repetition;

    // Check information, as squares (see the comment at the top).
    // checkersCnt == CheckersUnknown: not computed yet (see Position::checkers)
    static constexpr u8 CheckersUnknown = 0xFF;
    u8     checkersCnt;
    Square checkerSq[2];

    // Blockers, computed lazily: only when first asked for (Position::blockers),
    // so the positions whose moves are never generated (perft leaves, most
    // quiescence leaves) never compute them. blockersValid bit c: blocker[c]
    // is set. If not, it is computed from the previous state's blockers and
    // the squares this move changed (changedSq, nChanged), or in full when
    // the previous ones are not known either or king c moved (blockersFull).
    u8     blockersValid;
    u8     blockersFull;
    u8     nChanged;
    Square changedSq[4];
    Square blocker[COLOR_NB][Mailbox::DIR_NB];
    // The same as per-square flags: bit c of blockerAt[s] when s is one of
    // blocker[c][] (valid for the colours in blockersValid), so is_blocker()
    // is one byte load instead of the king square, DirTo and blocker loads
    alignas(64) u8 blockerAt[SQUARE_NB];

    // SIMD mailbox: Stockfish's check squares, computed on first use
    // (Position::gives_direct_check) when checkSqValid is 0: checkSq[s] has bit
    // 1 << pt when a piece of type pt of the side to move placed on s would
    // attack the enemy king. Reset by every do_move / do_null_move.
    u8 checkSqValid;
    u8 checkSq[SQUARE_NB];

    // Attack table ("who attacks whom", docs/attack-tables.md), computed
    // lazily: on first use (Position::attacks), from the nearest earlier state
    // that has one (at most MaxAttDepth moves back) and the squares the moves
    // in between changed, else in full. att[c][s] bit i: the piece in slot i
    // of colour c (Position::slot_square) attacks s. Valid only when attValid
    // and attOwner is the Position's id (a StateInfo copied from another
    // Position, as a thread's rootState, has another slot numbering).
    // attAlive[c]: the slots of colour c in use when the table was made.
    u8          attValid;      // bit c: the table of colour c is computed (each colour is lazy)
    u8          capturedSlot;  // the slot of capturedPiece (for undo_move)
    u16         attAlive[COLOR_NB];
    u64         attOwner;
#ifdef MB_ATT_T
    // Transposed: atk[c][i] = the squares attacked by the piece in slot i of
    // colour c, as a 64-bit set (bit s = square s); 0 for unused slots
    alignas(64) u64 atk[COLOR_NB][16];
#else
    alignas(64) u16 att[COLOR_NB][SQUARE_NB];
#endif
};


// A list to keep track of the position states along the setup moves (from the
// start position to the position just before the search starts). Needed by
// 'draw by repetition' detection. Use a std::deque because pointers to
// elements are not invalidated upon list resizing.
using StateListPtr = std::unique_ptr<std::deque<StateInfo>>;

// This error should be used whenever a position is suspected to be unsupported
// by the engine. In particular positions that may cause hard errors like segmentation fault.
struct PositionSetError: std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Position class stores information regarding the board representation as
// pieces, side to move, hash keys, castling info, etc. Important methods are
// do_move() and undo_move(), used by the search to update node info when
// traversing the search tree.
class Position {
   public:
    static void init();

    Position()                           = default;
    Position(const Position&)            = delete;
    Position& operator=(const Position&) = delete;

    // FEN string input/output
    std::optional<PositionSetError> set(const std::string& fenStr, bool isChess960, StateInfo* si);
    std::optional<PositionSetError> set(const std::string& code, Color c, StateInfo* si);
    std::string                     fen() const;

    // Position representation
    Piece                               piece_on(Square s) const;
    const PieceArray& piece_array() const;
    const Piece*                        raw_board() const;  // 65 entries, [64] = OFFBOARD
    Square                              ep_square() const;
    bool                                empty(Square s) const;
    template<PieceType Pt>
    int count(Color c) const;
    template<PieceType Pt>
    int count() const;
    int count(Piece pc) const;
    template<PieceType Pt>
    Square square(Color c) const;
    // Piece list of pc: count(pc) squares, in no particular order
    const Square* squares(Piece pc) const;

    // Castling
    bool   can_castle(CastlingRights cr) const;
    bool   castling_impeded(CastlingRights cr) const;
    Square castling_rook_square(CastlingRights cr) const;

    // Checking
    int    checkers() const;  // number of pieces giving check (0, 1 or 2)
    Square checker_sq(int i) const;
    bool   is_blocker(Color c, Square s) const;  // s in Stockfish's blockersForKing[c]
    // blocker[d] for king c: the 8 directions (computed on first use)
    const Square* blockers(Color c) const;
    bool   gives_direct_check(PieceType pt, Square to) const;  // Stockfish's check_squares(pt) & to

    // Attacks to/from a given square
    bool attacked_by(Color c, Square s) const;
    bool attacked_by(Color c, Square s, Square vacated) const;
    int  attackers_of(Color c, Square s, Square* out) const;
    void lesser_threats(Color c, u8* out) const;
    bool has_pawn_push(Color c) const;

    // Attack table (see StateInfo::att). Slots: every piece of colour c has a
    // slot 0..15 that it keeps while it moves (a promoted pawn keeps its
    // slot). Only slotOf[s] (the slot of the piece on s) moves with a piece;
    // the piece in a slot (slotPc) changes only when it is put on the board.
    // The squares of a set of slots and the slots of a piece type are found
    // from these by vector compares when needed (slot_squares, slots), so
    // making a move costs one byte copy more than without the table.
#ifdef MB_ATT_T
    const u64* attack_sets(Color c) const;  // atk[c], computed when needed
    // The slots of colour c whose attack set meets 'sqs' (one bit: the
    // attackers of that square). Two vector tests in the SIMD build.
    static u16 sets_meeting(const u64* a, u64 sqs);
    u16        attackers_mask(Color c, Square s) const { return sets_meeting(attack_sets(c), 1ULL << s); }
    // The same, from a table already made (SEE: only when there is one)
    bool       attack_known(Color c) const { return st->attValid & (1 << c); }
    u16        known_attackers(Color c, Square s) const { return sets_meeting(st->atk[c], 1ULL << s); }
#else
    const u16* attacks(Color c) const;
    u16        attackers_mask(Color c, Square s) const { return attacks(c)[s]; }
    bool       attack_known(Color c) const { return st->attValid & (1 << c); }
    u16        known_attackers(Color c, Square s) const { return st->att[c][s]; }
#endif
    int        slot_of(Square s) const { return slotOf[s]; }
    u16        slots(Color c, PieceType pt) const;
    u16        slider_slots(Color c) const;
    u16        slots(Color c) const { return slotUsed[c]; }
    // The squares of the pieces of colour c in the slots 'sl', in square order
    int        slot_squares(Color c, u16 sl, Square* out) const;
    Square     slot_square_scalar(Color c, int i) const {
        const Piece   pc = Piece(slotPc[c][i]);
        const Square* l  = pieceList[pc];
        for (int k = 0;; ++k)
            if (slotOf[l[k]] == i)
                return l[k];
    }
#ifndef MB_ATT_DEPTH
    #define MB_ATT_DEPTH 4
#endif
    static constexpr int MaxAttDepth = MB_ATT_DEPTH;

    // Properties of moves
    bool  legal(Move m) const;
    bool  pseudo_legal(const Move m) const;
    bool  capture(Move m) const;
    bool  capture_stage(Move m) const;
    bool  gives_check(Move m) const;
    Piece moved_piece(Move m) const;
    Piece captured_piece() const;

    // Doing and undoing moves
    void do_move(Move m, StateInfo& newSt, const TranspositionTable* tt);
    // givesCheck: 1 or 0 (true/false, as in Stockfish), or -1 when not known
    // (SfMailbox: the checkers are then computed on first use)
    void do_move(Move                      m,
                 StateInfo&                newSt,
                 int                       givesCheck,
                 Dirties&                  dirties,
                 const TranspositionTable* tt,
                 const SharedHistories*    worker);
    void undo_move(Move m);
    void do_null_move(StateInfo& newSt);
    void undo_null_move();

    // Static Exchange Evaluation
    bool see_ge(Move m, int threshold = 0) const;

    // Accessing hash keys
    Key key() const;
    Key prefetch_key(Move m) const;
    Key material_key() const;
    Key pawn_key() const;
    Key minor_piece_key() const;
    Key non_pawn_key(Color c) const;

    // Other properties of the position
    Color side_to_move() const;
    int   game_ply() const;
    bool  is_chess960() const;
    bool  is_draw(int ply) const;
    bool  is_repetition(int ply) const;
    bool  upcoming_repetition(int ply) const;
    bool  has_repeated() const;
    int   rule50_count() const;
    Value non_pawn_material(Color c) const;
    Value non_pawn_material() const;
    bool  dtz_is_dtm() const;  // Pawnless && (3-men || 4-men-minors-only)

    // Position consistency check, for debugging
    bool                            pos_is_ok() const;
    bool                            material_key_is_ok() const;
    std::optional<PositionSetError> flip();

    StateInfo* state() const;

    // slot: the slot the piece gets (-1: the lowest free one, for set())
    void put_piece(Piece pc, Square s, DirtyThreats* const dts = nullptr, int slot = -1);
    void remove_piece(Square s, DirtyThreats* const dts = nullptr);
    void swap_piece(Square s, Piece pc, DirtyThreats* const dts = nullptr);

   private:
    // Initialization helpers (used while setting up a position)
    void set_castling_right(Color c, Square rfrom);
    Key  compute_material_key() const;
    void set_state() const;
    void set_check_info() const;
    void update_slider_blockers(Color c) const;
    void scan_blocker(Color c, Square ksq, int d) const;
    void update_blockers_after_move(Color c, const Square* changed, int n) const;
    void compute_blockers(Color c) const;
    void set_blocker_flags(Color c) const;
    int  pinners_of(Color c, Square* out) const;
    void compute_checkers() const;
    void compute_checkers_if_unknown() const;
    void compute_check_squares() const;
    void compute_attacks(Color c) const;
    void attacks_from(const StateInfo* anc, Color c, u16 dirty) const;
#ifdef MB_ATT_T
    void reference_attacks(u64 (*out)[16]) const;
#else
    void reference_attacks(u16 (*out)[SQUARE_NB]) const;
#endif
    bool gives_direct_check_scalar(PieceType pt, Square to) const;
    // Board copies must be whole PieceArrays: the ray walks rely on the
    // OFFBOARD sentinel in entry 64 (a 64-entry copy once made them read past
    // the end of the array, a bug that only showed with LTO)
    bool attacked_on_board(const PieceArray& b, Color c, Square s) const;
    bool slider_hits_on_board(const PieceArray& b, Color c, Square s) const;

    // Other helpers
    // bv: the current board as a vector (see Mailbox::BoardVec)
    template<bool ComputeRay = true>
    void update_piece_threats(const Mailbox::BoardVec& bv,
                              Piece                    pc,
                              bool                     putPiece,
                              Square                   s,
                              DirtyThreats* const      dts,
                              Square                   rayFrom = SQ_NONE,
                              Square                   rayTo   = SQ_NONE) const;
    template<bool ComputeRay>
    void emit_piece_threats(const Mailbox::BoardVec& bv,
                            Piece                   pc,
                            bool                    putPiece,
                            Square                  s,
                            DirtyThreats* const     dts,
                            const Mailbox::ThreatFronts& fr,
                            Square                  rayFrom,
                            Square              rayTo) const;
    void move_piece(Square from, Square to, DirtyThreats* const dts = nullptr);
    void capture_piece(Square from, Square to, Piece toPc, DirtyThreats* const dts);
    void swap_piece_bv(Square s, Piece pc, DirtyThreats* const dts, const Mailbox::BoardVec& bv, int slot = -1);
    void list_add(Piece pc, Square s, int slot);
    void list_remove(Piece pc, Square s);
    void list_move(Piece pc, Square from, Square to);
    template<bool Do>
    void do_castling(Color               us,
                     Square              from,
                     Square&             to,
                     Square&             rfrom,
                     Square&             rto,
                     DirtyThreats* const dts = nullptr,
                     DirtyPiece* const   dp  = nullptr);
    template<bool AfterMove = false>
    Key adjust_key50(Key k) const;

    // Data members
    PieceArray                   board;  // board[64] = OFFBOARD, the ray sentinel
    Square                       pieceList[PIECE_NB][16];
    u8                           pieceIndex[SQUARE_NB];
    int                          pieceCount[PIECE_NB];
    // Attack-table slots (see attacks())
    alignas(64) u8               slotOf[SQUARE_NB];  // stale on empty squares
    alignas(16) u8               slotPc[COLOR_NB][16];  // the piece in each used slot
    u16                          slotUsed[COLOR_NB];
    u64                          posId;  // new for every set(): owner of the attack tables
    int                          castlingRightsMask[SQUARE_NB];
    Square                       castlingRookSquare[CASTLING_RIGHT_NB];
    Square                       castlingPath[CASTLING_RIGHT_NB][8];
    u8                           castlingPathLen[CASTLING_RIGHT_NB];
    StateInfo*                   st;
    int                          gamePly;
    Color                        sideToMove;
    bool                         chess960;
    Dirties                      scratchDirties;
};

std::ostream& operator<<(std::ostream& os, const Position& pos);

#ifdef MB_ATT_STATS
struct AttStats {
    u64 full = 0, dirty = 0, depth[Position::MaxAttDepth + 1] = {};
    ~AttStats();
};
extern AttStats attStats;
#endif

inline Color Position::side_to_move() const { return sideToMove; }

inline Piece Position::piece_on(Square s) const {
    assert(is_ok(s));
    return board[s];
}

inline const PieceArray& Position::piece_array() const { return board; }

inline const Piece* Position::raw_board() const { return board.data(); }

inline bool Position::empty(Square s) const { return piece_on(s) == NO_PIECE; }

inline Piece Position::moved_piece(Move m) const { return piece_on(m.from_sq()); }

template<PieceType Pt>
inline int Position::count(Color c) const {
    return pieceCount[make_piece(c, Pt)];
}

template<PieceType Pt>
inline int Position::count() const {
    return count<Pt>(WHITE) + count<Pt>(BLACK);
}

inline int Position::count(Piece pc) const { return pieceCount[pc]; }

inline const Square* Position::squares(Piece pc) const { return pieceList[pc]; }

template<PieceType Pt>
inline Square Position::square(Color c) const {
    assert(count<Pt>(c) == 1);
    return pieceList[make_piece(c, Pt)][0];
}

inline Square Position::ep_square() const { return st->epSquare; }

inline bool Position::can_castle(CastlingRights cr) const { return st->castlingRights & cr; }

inline bool Position::castling_impeded(CastlingRights cr) const {
    assert(cr == WHITE_OO || cr == WHITE_OOO || cr == BLACK_OO || cr == BLACK_OOO);
    for (int i = 0; i < castlingPathLen[cr]; ++i)
        if (board[castlingPath[cr][i]] != NO_PIECE)
            return true;
    return false;
}

inline Square Position::castling_rook_square(CastlingRights cr) const {
    assert(cr == WHITE_OO || cr == WHITE_OOO || cr == BLACK_OO || cr == BLACK_OOO);
    return castlingRookSquare[cr];
}

// The checkers are computed in do_move() when the caller says whether the move
// gives check (the search does); the short do_move() (perft, tools) leaves
// them unknown and they are computed here on first use, so a perft leaf never
// computes gives_check() or its checkers.
inline void Position::compute_checkers_if_unknown() const {
    if (st->checkersCnt == StateInfo::CheckersUnknown)
        compute_checkers();
}

inline int Position::checkers() const {
    compute_checkers_if_unknown();
    return st->checkersCnt;
}

inline Square Position::checker_sq(int i) const {
    compute_checkers_if_unknown();
    assert(i < st->checkersCnt);
    return st->checkerSq[i];
}

// Whether s holds the single piece standing between king c and an enemy slider
// (Stockfish: blockers_for_king(c) & s)
inline const Square* Position::blockers(Color c) const {
    if (!(st->blockersValid & (1 << c)))
        compute_blockers(c);
    return st->blocker[c];
}

inline bool Position::is_blocker(Color c, Square s) const {
    if (!(st->blockersValid & (1 << c)))
        compute_blockers(c);
    return (st->blockerAt[s] >> c) & 1;
}

inline Key Position::key() const { return adjust_key50(st->key); }

template<bool AfterMove>
inline Key Position::adjust_key50(Key k) const {
    return st->rule50 < 14 - AfterMove ? k : k ^ make_key((st->rule50 - (14 - AfterMove)) / 8);
}

inline Key Position::pawn_key() const { return st->pawnKey; }

inline Key Position::material_key() const { return st->materialKey; }

inline Key Position::minor_piece_key() const { return st->minorPieceKey; }

inline Key Position::non_pawn_key(Color c) const { return st->nonPawnKey[c]; }

inline Value Position::non_pawn_material(Color c) const { return st->nonPawnMaterial[c]; }

inline Value Position::non_pawn_material() const {
    return non_pawn_material(WHITE) + non_pawn_material(BLACK);
}

inline int Position::game_ply() const { return gamePly; }

inline int Position::rule50_count() const { return st->rule50; }

inline bool Position::is_chess960() const { return chess960; }

inline bool Position::dtz_is_dtm() const {
    return !count<PAWN>()
        && (count<ALL_PIECES>() == 3
            || (count<ALL_PIECES>() == 4 && !count<QUEEN>() && !count<ROOK>()));
}

inline bool Position::capture(Move m) const {
    assert(m.is_ok());
    const MoveType mt = m.type_of();
    if (mt == NORMAL || mt == PROMOTION)
        return !empty(m.to_sq());
    return mt == EN_PASSANT;
}

// Returns true if a move is generated from the capture stage, having also
// queen promotions covered, i.e. consistency with the capture stage move
// generation is needed to avoid the generation of duplicate moves.
inline bool Position::capture_stage(Move m) const {
    assert(m.is_ok());
    const MoveType mt = m.type_of();
    if (mt == NORMAL)
        return !empty(m.to_sq());
    if (mt == PROMOTION)
        return !empty(m.to_sq()) || m.promotion_type() == QUEEN;
    return mt == EN_PASSANT;
}

inline Piece Position::captured_piece() const { return st->capturedPiece; }

// Piece list maintenance. pieceIndex[s] is the slot of the piece on s in its list.
// The attack-table slots are kept here too (slotOf, slotPc, slotUsed).
inline void Position::list_add(Piece pc, Square s, int slot) {
    const Color c = color_of(pc);
    if (slot < 0)
        slot = __builtin_ctz(~unsigned(slotUsed[c]));
    assert(slot < 16 && !(slotUsed[c] & (1 << slot)));
    pieceIndex[s]                     = u8(pieceCount[pc]);
    pieceList[pc][pieceCount[pc]++]   = s;
    pieceCount[make_piece(c, ALL_PIECES)]++;
    slotOf[s]       = u8(slot);
    slotPc[c][slot] = u8(pc);
    slotUsed[c] |= u16(1 << slot);
}

inline void Position::list_remove(Piece pc, Square s) {
    const Color c                = color_of(pc);
    Square last                  = pieceList[pc][--pieceCount[pc]];
    pieceIndex[last]             = pieceIndex[s];
    pieceList[pc][pieceIndex[s]] = last;
    pieceCount[make_piece(c, ALL_PIECES)]--;
    slotUsed[c] &= ~u16(1 << slotOf[s]);
}

inline void Position::list_move(Piece pc, Square from, Square to) {
    pieceIndex[to]                = pieceIndex[from];
    pieceList[pc][pieceIndex[to]] = to;
    slotOf[to]                    = slotOf[from];
}

inline u16 Position::slots(Color c, PieceType pt) const {
#ifdef MB_SIMD
    return u16(_mm_cmpeq_epi8_mask(_mm_load_si128((const __m128i*) slotPc[c]),
                                   _mm_set1_epi8(char(make_piece(c, pt)))))
         & slotUsed[c];
#else
    u16 m = 0;
    for (int i = 0; i < 16; ++i)
        m |= u16(slotPc[c][i] == make_piece(c, pt)) << i;
    return m & slotUsed[c];
#endif
}

// Bishops, rooks and queens (piece types 3, 4, 5)
inline u16 Position::slider_slots(Color c) const {
#ifdef MB_SIMD
    const __m128i t = _mm_and_si128(_mm_load_si128((const __m128i*) slotPc[c]), _mm_set1_epi8(7));
    return u16(_mm_cmpgt_epi8_mask(t, _mm_set1_epi8(2)) & _mm_cmplt_epi8_mask(t, _mm_set1_epi8(6)))
         & slotUsed[c];
#else
    u16 m = 0;
    for (int i = 0; i < 16; ++i)
        m |= u16(unsigned((slotPc[c][i] & 7) - BISHOP) <= unsigned(QUEEN - BISHOP)) << i;
    return m & slotUsed[c];
#endif
}

#ifdef MB_ATT_T
inline const u64* Position::attack_sets(Color c) const {
    if (!(st->attValid & (1 << c)))
        compute_attacks(c);
    return st->atk[c];
}

inline u16 Position::sets_meeting(const u64* a, u64 sqs) {
#ifdef MB_SIMD
    const __m512i b = _mm512_set1_epi64((long long) sqs);
    return u16(_mm512_test_epi64_mask(_mm512_load_si512(a), b)
               | unsigned(_mm512_test_epi64_mask(_mm512_load_si512(a + 8), b)) << 8);
#else
    u16 m = 0;
    for (int i = 0; i < 16; ++i)
        m |= u16((a[i] & sqs) != 0) << i;
    return m;
#endif
}
#else
inline const u16* Position::attacks(Color c) const {
    if (!(st->attValid & (1 << c)))
        compute_attacks(c);
    return st->att[c];
}
#endif

inline void Position::put_piece(Piece pc, Square s, DirtyThreats* const dts, int slot) {
    board[s] = pc;
    list_add(pc, s, slot);

    if (dts)
        update_piece_threats(Mailbox::board_vec(board.data()), pc, true, s, dts);
}

inline void Position::remove_piece(Square s, DirtyThreats* const dts) {
    Piece pc = board[s];

    if (dts)
        update_piece_threats(Mailbox::board_vec(board.data()), pc, false, s, dts);

    board[s] = NO_PIECE;
    list_remove(pc, s);
}

inline void Position::move_piece(Square from, Square to, DirtyThreats* const dts) {
    Piece pc = board[from];

    if (!dts)
    {
        board[from] = NO_PIECE;
        board[to]   = pc;
        list_move(pc, from, to);
        return;
    }

    // The board vector is loaded once and changed in the register
    Mailbox::BoardVec bv = Mailbox::board_vec(board.data());
    update_piece_threats(bv, pc, false, from, dts, from, to);

    board[from] = NO_PIECE;
    board[to]   = pc;
    list_move(pc, from, to);

    bv = Mailbox::board_vec_set(Mailbox::board_vec_set(bv, from, NO_PIECE), to, pc);
    update_piece_threats(bv, pc, true, to, dts, from, to);
}

inline void Position::do_move(Move m, StateInfo& newSt, const TranspositionTable* tt = nullptr) {
    new (&scratchDirties.dirtyThreats) DirtyThreats;
    new (&scratchDirties.dirtyPawnPairs) DirtyPawnPairs;
    // givesCheck -1: checkers left unknown, computed on first use (see checkers())
    do_move(m, newSt, -1, scratchDirties, tt, nullptr);
}

inline StateInfo* Position::state() const { return st; }

}  // namespace Stockfish

#endif  // #ifndef POSITION_H_INCLUDED
