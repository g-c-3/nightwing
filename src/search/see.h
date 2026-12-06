// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
#pragma once
// src/search/see.h
//
// Static Exchange Evaluation (SEE): given a capture, estimates the net
// material result of the full exchange sequence on that square (every
// side recapturing with its least valuable attacker, each side stopping
// only when continuing would lose material) WITHOUT doing a real
// minimax search -- just a fast, material-only simulation. Used by
// quiescence search (search/quiescence.h) to prune captures that lose
// material even after all reasonable recaptures, so qsearch doesn't
// waste time fully searching an obviously-bad trade.
//
// Technique: the classic "SEE swap algorithm" (Chess Programming Wiki,
// "Static Exchange Evaluation" and "SEE - The Swap Algorithm") --
// iteratively find the least valuable attacker of the target square,
// alternating sides, tracking a gain array, then resolve it backward
// with each side choosing to stop capturing if continuing wouldn't
// help. From-scratch implementation of this public, well-documented
// algorithm; no code copied.

#include "board/board.h"
#include "board/move.h"

namespace nightwing::search {

/// Estimates the net material result (in the same centipawn units as
/// eval::material_value(), positive = good for the side making `move`)
/// of the full capture/recapture sequence on `move.to()`, without a
/// real search. `pos` must not have had `move` applied yet.
/// Precondition: `move.is_capture()` -- SEE is only meaningful for
/// captures; calling it on a quiet move is a logic error in the caller,
/// not something this function tries to detect or handle gracefully.
///
/// Promotions are accounted for, assuming promotion to a queen for pawns
/// that recapture onto their last rank: a promoting `move` gains the
/// promoted piece's value minus a pawn's, and the piece the opponent then
/// recaptures is the promoted piece; a pawn recapturing onto its own
/// promotion rank likewise earns (queen - pawn) and leaves a queen on the
/// square (Session 247; previously promotions were ignored and the
/// capturing pawn was always valued as a pawn).
///
/// Deliberately ignores whether intermediate hypothetical recaptures in
/// the simulated sequence would themselves be legal (e.g. a recapture
/// that would expose the recapturing side's own king to check via a
/// pin or a discovered attack elsewhere on the board) -- this is a
/// well-known, universally-accepted simplification of the technique
/// (CPW), not an oversight: checking full legality at every hypothetical
/// step would turn a cheap material estimate into a real search,
/// defeating its purpose as a fast pruning heuristic. One narrow
/// exception IS special-cased (see.cpp): a hypothetical king
/// "recapture" onto a square the opponent still attacks is not merely a
/// bad trade the way every other piece's bad recapture is -- it is not a
/// legal chess move at all, since it would move the king into check.
/// The swap sequence stops rather than simulating that move.
[[nodiscard]] int static_exchange_evaluation(const board::Position& pos, board::Move move) noexcept;

} // namespace nightwing::search
