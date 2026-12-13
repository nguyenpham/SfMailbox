/*
  SfMailbox test tool (also copied into baseline/src). GPL v3, see Copying.txt.

  'mbdump <depth>' (UCI command, test only): walks every legal move sequence of
  the current position up to <depth> plies and, for every legal move, prints
  the values of the functions whose mailbox versions must equal Stockfish's
  bitboard versions:
    gives_check, see_ge at several thresholds, the direct check test
    (check_squares), the move picker's threatByLesser test, and a hash of
    the sorted NNUE dirty-threat list made by do_move.
  The same file is compiled into the bitboard baseline, so the two outputs can
  be compared with diff (tests/dump_diff.py).
*/

#ifndef MBDUMP_H_INCLUDED
#define MBDUMP_H_INCLUDED

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

#include "movegen.h"
#include "position.h"
#include "uci.h"

namespace Stockfish::MbDump {

// Supplied by Engine::mbdump(): the NNUE accumulator stack as the search uses
// it (push/pop around do_move/undo_move), and the static evaluation.
struct Context {
    virtual Dirties& push()                     = 0;
    virtual void     pop()                      = 0;
    virtual int      eval(const Position& pos) = 0;
    virtual ~Context()                          = default;
};

inline void dump_rec(Position& pos, int depth, std::string& path, std::ostream& os, Context& ctx) {

    const Color us = pos.side_to_move();

    // threat-by-lesser flags as computed by the move picker, per piece type
    auto lesserFlag = [&](PieceType pt, Square s) -> int {
#ifdef SFMAILBOX
        static constexpr u8 LesserLimit[KING + 1] = {0, 0, KNIGHT, KNIGHT, ROOK, QUEEN, 0};
        u8                  lesser[SQUARE_NB];
        pos.lesser_threats(~us, lesser);
        return lesser[s] < LesserLimit[pt];
#else
        Bitboard t[KING + 1];
        t[PAWN]   = 0;
        t[KNIGHT] = t[BISHOP] = pos.attacks_by<PAWN>(~us);
        t[ROOK]  = pos.attacks_by<KNIGHT>(~us) | pos.attacks_by<BISHOP>(~us) | t[KNIGHT];
        t[QUEEN] = pos.attacks_by<ROOK>(~us) | t[ROOK];
        t[KING]  = 0;
        return bool(t[pt] & s);
#endif
    };

    for (const auto& m : MoveList<LEGAL>(pos))
    {
        const PieceType pt = type_of(pos.moved_piece(m));
        os << path << UCIEngine::move(m, pos.is_chess960()) << " gc" << pos.gives_check(m) << " see";
        for (int t : {-500, -300, -100, -75, 0, 1, 50, 100, 200, 300, 600})
            os << pos.see_ge(m, t);
#ifdef SFMAILBOX
        os << " dc" << pos.gives_direct_check(pt, m.to_sq());
#else
        os << " dc" << bool(pos.check_squares(pt) & m.to_sq());
#endif
        os << " lt" << lesserFlag(pt, m.from_sq()) << lesserFlag(pt, m.to_sq());

        StateInfo st;
        Dirties&  d = ctx.push();
        pos.do_move(m, st, pos.gives_check(m), d, nullptr, nullptr);

        std::vector<u32> th;
        for (const auto& x : d.dirtyThreats.list)
            th.push_back(x.raw());
        std::sort(th.begin(), th.end());
        u64 h = th.size();
        for (u32 x : th)
            h = h * 1099511628211ULL ^ x;
        os << " th" << h;
#ifdef SFMAILBOX
        os << " chk" << pos.checkers() << " bl";
        for (Color c : {WHITE, BLACK})
        {
            std::vector<int> b;
            for (int dd = 0; dd < 8; ++dd)
                if (pos.state()->blocker[c][dd] != SQ_NONE)
                    b.push_back(pos.state()->blocker[c][dd]);
            std::sort(b.begin(), b.end());
            for (int x : b)
                os << x << ",";
            os << "/";
        }
#else
        os << " chk" << popcount(pos.checkers()) << " bl";
        for (Color c : {WHITE, BLACK})
        {
            for (Bitboard b = pos.blockers_for_king(c); b;)
                os << int(pop_lsb(b)) << ",";
            os << "/";
        }
#endif
        if (!pos.checkers())
        {
            os << " ev" << ctx.eval(pos);
            // the CAPTURES and QUIETS lists used by the move picker
            for (int k = 0; k < 2; ++k)
            {
                std::vector<u16> mv;
                if (k == 0)
                    for (const auto& x : MoveList<CAPTURES>(pos))
                        mv.push_back(x.raw());
                else
                    for (const auto& x : MoveList<QUIETS>(pos))
                        mv.push_back(x.raw());
                std::sort(mv.begin(), mv.end());
                u64 hh = mv.size();
                for (u16 x : mv)
                {
                    // SEE of every pseudo-legal move, legal or not (the move
                    // picker calls see_ge before the legality test)
                    const Move pm(x);
                    hh = hh * 1099511628211ULL ^ x;
                    for (int t : {-300, -100, -75, 0, 1, 100, 300})
                        hh = hh * 31 + pos.see_ge(pm, t);
                    hh = hh * 31 + pos.legal(pm);
                }
                os << (k ? " q" : " c") << hh;
            }
        }
        os << "\n";

        if (depth > 1)
        {
            std::string sub = path + UCIEngine::move(m, pos.is_chess960()) + " ";
            dump_rec(pos, depth - 1, sub, os, ctx);
        }
        pos.undo_move(m);
        ctx.pop();
    }
}

inline void dump(const std::string& fen, int depth, bool chess960, Context& ctx) {
    StateInfo   st;
    Position    p;
    std::string path;
    p.set(fen, chess960, &st);
    dump_rec(p, depth, path, std::cout, ctx);
    std::cout << "mbdump done" << std::endl;
}

}  // namespace Stockfish::MbDump

#endif
