// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
#pragma once
// src/board/bitboard.h
//
// Core bitboard type and primitive operations (set/clear/test bit, popcount,
// bitscan). All operations are implemented via compiler intrinsics, per
// project performance-engineering standards (ARCHITECTURE.md) — no manual
// bit-twiddling loops in the hot path. Square indices are 0..63, little-
// endian rank-file (LERF) mapping: square = rank * 8 + file, a1 = 0, h8 = 63.

#include <bit>
#include <cassert>
#include <cstdint>
#include <string>

namespace nightwing::board {

/// A chess board as a 64-bit set of squares, one bit per square (LERF
/// mapping: bit 0 = a1, bit 7 = h1, bit 56 = a8, bit 63 = h8).
using Bitboard = std::uint64_t;

/// Square index, 0..63 (LERF mapping). Kept as a plain enum-free integer
/// type for now; a strong `Square` enum can be layered on in a later pass
/// once movegen shapes its usage patterns.
using Square = int;

inline constexpr Bitboard kEmptyBitboard = 0ULL;
inline constexpr Bitboard kFullBitboard = ~0ULL;
inline constexpr int kNumSquares = 64;
inline constexpr int kNumFiles = 8;
inline constexpr int kNumRanks = 8;

/// Returns the file (0=a .. 7=h) of `sq`.
[[nodiscard]] constexpr int file_of(Square sq) noexcept {
    assert(sq >= 0 && sq < kNumSquares);
    return sq & 7;
}

/// Returns the rank (0=rank1 .. 7=rank8) of `sq`.
[[nodiscard]] constexpr int rank_of(Square sq) noexcept {
    assert(sq >= 0 && sq < kNumSquares);
    return sq >> 3;
}

/// Returns the square index for a given file (0..7) and rank (0..7).
[[nodiscard]] constexpr Square make_square(int file, int rank) noexcept {
    assert(file >= 0 && file < kNumFiles);
    assert(rank >= 0 && rank < kNumRanks);
    return rank * 8 + file;
}

/// Returns true if (file, rank) is within the board — useful when walking
/// rays outward from a square, since off-board coordinates go negative or
/// exceed 7 well before wrapping in the packed `Square` representation.
[[nodiscard]] constexpr bool on_board(int file, int rank) noexcept {
    return file >= 0 && file < kNumFiles && rank >= 0 && rank < kNumRanks;
}

/// Returns the bitboard with only `sq` set.
[[nodiscard]] constexpr Bitboard square_bb(Square sq) noexcept {
    assert(sq >= 0 && sq < kNumSquares);
    return Bitboard{1} << sq;
}

/// Returns true if `sq` is set in `bb`.
[[nodiscard]] constexpr bool test_bit(Bitboard bb, Square sq) noexcept {
    assert(sq >= 0 && sq < kNumSquares);
    return (bb & square_bb(sq)) != 0;
}

/// Sets `sq` in `bb` (in place).
constexpr void set_bit(Bitboard& bb, Square sq) noexcept {
    assert(sq >= 0 && sq < kNumSquares);
    bb |= square_bb(sq);
}

/// Clears `sq` in `bb` (in place). Safe to call on an already-clear square.
constexpr void clear_bit(Bitboard& bb, Square sq) noexcept {
    assert(sq >= 0 && sq < kNumSquares);
    bb &= ~square_bb(sq);
}

/// Toggles `sq` in `bb` (in place).
constexpr void toggle_bit(Bitboard& bb, Square sq) noexcept {
    assert(sq >= 0 && sq < kNumSquares);
    bb ^= square_bb(sq);
}

/// Software population count (the classic SWAR "parallel bit count", CPW
/// "Population Count"): about a dozen ALU operations, no table and no call.
/// Always correct on every target; popcount() below picks it only where the
/// alternative would be slower (see there).
[[nodiscard]] constexpr int popcount_software(Bitboard bb) noexcept {
    bb = bb - ((bb >> 1) & 0x5555555555555555ULL);
    bb = (bb & 0x3333333333333333ULL) + ((bb >> 2) & 0x3333333333333333ULL);
    bb = (bb + (bb >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return static_cast<int>((bb * 0x0101010101010101ULL) >> 56);
}

/// Returns the number of set bits in `bb`. Backed by the POPCNT instruction
/// where the build enables it (std::popcount lowers to it then). A portable
/// x86 build deliberately does not assume POPCNT (src/CMakeLists.txt), and
/// there GCC/Clang would turn std::popcount into a call to libgcc's
/// `__popcountdi2` (about 21 instructions per call; 11% of all instructions
/// in a callgrind profile of `bench 7`, Session 257), so those builds use the
/// inline popcount_software() instead (about 40% fewer instructions, no
/// call). Other targets (ARM, MSVC, any build with POPCNT) keep
/// std::popcount. The result is identical on every path.
[[nodiscard]] constexpr int popcount(Bitboard bb) noexcept {
#if (defined(__x86_64__) || defined(__i386__)) && !defined(__POPCNT__) && \
    (defined(__GNUC__) || defined(__clang__))
    return popcount_software(bb);
#else
    return std::popcount(bb);
#endif
}

/// Returns the index (0..63) of the least significant set bit of `bb`.
/// Precondition: `bb != 0` (undefined for an empty bitboard — callers must
/// check emptiness first, which they almost always already do as a loop
/// condition; this mirrors the underlying hardware instruction's contract).
[[nodiscard]] constexpr int bitscan_forward(Bitboard bb) noexcept {
    assert(bb != 0 && "bitscan_forward: bitboard must be non-empty");
    return std::countr_zero(bb);
}

/// Returns the index (0..63) of the most significant set bit of `bb`.
/// Precondition: `bb != 0`.
[[nodiscard]] constexpr int bitscan_reverse(Bitboard bb) noexcept {
    assert(bb != 0 && "bitscan_reverse: bitboard must be non-empty");
    return 63 - std::countl_zero(bb);
}

/// Returns the index of the least significant set bit and clears it in
/// `bb` (in place). The standard "pop LSB" idiom used to iterate a
/// bitboard's set squares one at a time without a separate mask variable.
/// Precondition: `bb != 0`.
constexpr int pop_lsb(Bitboard& bb) noexcept {
    assert(bb != 0 && "pop_lsb: bitboard must be non-empty");
    const int sq = bitscan_forward(bb);
    bb &= bb - 1; // clears the least significant set bit
    return sq;
}

/// Returns the Chebyshev (king-move) distance between `a` and `b`: the
/// number of king moves it would take to travel from one square to the
/// other, i.e. max(|file difference|, |rank difference|) — the standard
/// distance metric for this concept (CPW's own "Distance" article:
/// https://www.chessprogramming.org/Distance). Promoted here from a
/// local helper in eval/king_tropism.cpp (2026-08-26 (3)) specifically
/// per that helper's own documented revisit trigger — "promote to
/// board/bitboard.h if a later Phase 6 item needs it more broadly" —
/// now that eval/king_pawn_endgame.cpp (Phase 6's "King+pawn theory"
/// item) is a second, independent caller needing the identical
/// computation (king-vs-promotion-square distance for the rule of the
/// square). king_tropism.cpp's own local copy was removed in the same
/// change that added this one, not left as a parallel duplicate.
[[nodiscard]] constexpr int chebyshev_distance(Square a, Square b) noexcept {
    const int file_diff = file_of(a) - file_of(b);
    const int rank_diff = rank_of(a) - rank_of(b);
    const int abs_file_diff = file_diff < 0 ? -file_diff : file_diff;
    const int abs_rank_diff = rank_diff < 0 ? -rank_diff : rank_diff;
    return abs_file_diff > abs_rank_diff ? abs_file_diff : abs_rank_diff;
}

/// Returns an 8x8 ASCII-art rendering of `bb` (rank 8 at top, per
/// convention), '1' for set squares and '.' for empty ones. Debug/test
/// tool only — not used in the hot path.
[[nodiscard]] std::string to_string(Bitboard bb);

} // namespace nightwing::board
