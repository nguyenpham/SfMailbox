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

// bitops.h - generic bit operations on plain integers.
//
// SfMailbox has no bitboards: the board is a mailbox (see mailbox.h and
// position.h). These helpers are NOT about the chess board. They are the
// plain integer tools that the NNUE code needs for its own data, e.g. the
// non-zero masks of the sparse affine layer (nnz_helper.h) and the
// "changed squares" mask that the Finny-table refresh builds by comparing two
// 64-byte piece arrays with SIMD. They came from Stockfish's bitboard.h, with
// every board-specific part removed.

#ifndef BITOPS_H_INCLUDED
#define BITOPS_H_INCLUDED

#include <cassert>
#include <type_traits>

#include "types.h"

#if defined(_MSC_VER)
    #include <intrin.h>
    #include <nmmintrin.h>
#endif

namespace Stockfish {

#ifdef USE_AVX512
// The bytes 0..63, used by NNUE code to turn a 64-bit mask into a list of
// indices with _mm512_maskz_compress_epi8.
// clang-format off
inline const __m512i AllSquares = _mm512_set_epi8(
    63, 62, 61, 60, 59, 58, 57, 56, 55, 54, 53, 52, 51, 50, 49, 48, 47, 46, 45, 44, 43, 42, 41,
    40, 39, 38, 37, 36, 35, 34, 33, 32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18,
    17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
// clang-format on
#endif

template<typename T>
constexpr int constexpr_popcount(T v) {
    static_assert(std::is_integral_v<T>, "constexpr_popcount is undefined for non-integral types");
    int result = 0;
    for (; v; v &= v - 1)
        ++result;
    return result;
}

// Number of set bits of a 64-bit integer
inline int popcount(u64 b) {
#ifdef _MSC_VER
    return int(_mm_popcnt_u64(b));
#else
    return __builtin_popcountll(b);
#endif
}

// Index of the least significant set bit of a non-zero integer
inline int lsb(u64 b) {
    assert(b);
#if defined(__GNUC__)
    return __builtin_ctzll(b);
#elif defined(_MSC_VER)
    unsigned long idx;
    _BitScanForward64(&idx, b);
    return int(idx);
#else
    #error "Compiler not supported."
#endif
}

// Index of the most significant set bit of a non-zero integer
inline int msb(u64 b) {
    assert(b);
#if defined(__GNUC__)
    return 63 ^ __builtin_clzll(b);
#elif defined(_MSC_VER)
    unsigned long idx;
    _BitScanReverse64(&idx, b);
    return int(idx);
#else
    #error "Compiler not supported."
#endif
}

// Returns the index of the least significant set bit and clears it
template<typename T>
inline int pop_lsb(T& b) {
    assert(b);
    const int s = lsb(u64(b));
    b &= b - 1;
    return s;
}

}  // namespace Stockfish

#endif  // #ifndef BITOPS_H_INCLUDED
