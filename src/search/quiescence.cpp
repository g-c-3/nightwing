// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
// src/search/quiescence.cpp

#include "search/quiescence.h"

#include <algorithm>
#include <chrono>

#include "board/attacks.h" // rook_attacks()/bishop_attacks() -- gives_check()
#include "board/masks.h" // king_attacks()/knight_attacks()/pawn_attacks()
#include "board/movegen.h"
#include "eval/eval.h"
#include "eval/eval_cache.h"
#include "eval/pawn_tt.h"
#include "eval/psqt.h" // eval::material_value() -- delta pruning's captured-piece value below
#include "search/ordering.h" // mvv_lva_score() -- reused here for a simple capture-only ordering pass
#include "search/search.h" // kMateScore, kDrawScore
#include "search/see.h"

namespace nightwing::search {
namespace {

using board::Color;
using board::Move;
using board::MoveList;
using board::Position;
using board::UndoInfo;

/// Mirrors search.cpp's own kInfinity of the same value -- a private,
/// module-local constant rather than a shared one; see this file's
/// header comment on why quiescence.cpp/see.cpp/ordering.cpp each own
/// their own small, stable constants like this rather than centralizing
/// them (consistent with how e.g. every test file already owns its own
/// tiny init_all() helper in this codebase, rather than a shared test
/// utility for something this small).
constexpr int kInfinity = 1'000'000;

/// Defensive cap on how many plies deep quiescence's own recursion can
/// go beyond where it was entered, regardless of how the position
/// evolves. Captures alone can never need this (they strictly deplete
/// the board's remaining material each ply, so a pure capture sequence
/// is already bounded at roughly 30 plies by the total non-king piece
/// count) -- this exists specifically to bound the "in check -> full
/// evasion search" path (see quiescence()'s header comment), which
/// isn't self-limiting the same way: a contrived repeating-check
/// pattern could otherwise recurse deep before repetition detection
/// (search.cpp's negamax()) ever gets a chance to recognize it --
/// quiescence doesn't itself check for repetition (a deliberate scope
/// choice, see quiescence.h's header comment). 32 plies is comfortably
/// beyond any realistic capture/check-resolution sequence -- this is a
/// rare-pathological-case safety net, not expected to be hit in normal
/// play.
constexpr int kMaxQuiescencePly = 32;

/// Mirrors search.cpp's own kTimeCheckNodeInterval/kTimeCheckNodeMask of
/// the same value and purpose (mid-search time-budget interruption,
/// search.h's SearchLimits) -- a private, module-local constant rather
/// than a shared one, same convention as this file's own kInfinity
/// above.
constexpr std::uint64_t kTimeCheckNodeInterval = 2048;
constexpr std::uint64_t kTimeCheckNodeMask = kTimeCheckNodeInterval - 1;

/// Delta pruning (CPW "Delta Pruning", the candidate loop in
/// quiescence_impl() below) margin: a generous centipawn buffer added
/// on top of a captured piece's raw material value to account for
/// positional factors this simple, material-only estimate can't see
/// (the captured piece's own square/mobility value, discovered attacks,
/// etc.). Comparable in size to search.cpp's own shallow-depth futility
/// margins (100-300cp there) rather than razoring's wider ones (300-
/// 500cp) -- a wrongly-pruned capture here can't be recovered by a
/// later ply the way a slightly-too-aggressive full-search margin
/// sometimes gets papered over by a subsequent iterative-deepening
/// pass, so this leans toward the more conservative end of that range
/// rather than the wider one. Not yet tuned for Nightwing specifically,
/// same caveat as every other margin constant in this codebase.
constexpr int kDeltaMargin = 200;

/// Delta pruning is disabled when this many pieces or fewer (kings
/// included) remain: a capture there can reach an insufficient-material
/// draw that the material-only delta estimate cannot see (see the
/// dead-draw exemption comment in quiescence_impl()). 5 = two kings plus
/// at most three other pieces, the largest set a single capture can turn
/// into K vs K / K+minor vs K / same-colour-bishops.
constexpr int kDeltaPruningMinPieces = 5;

/// Returns true if `pos.side_to_move`'s king is currently attacked.
/// Deliberately duplicated from search.cpp's own private helper of the
/// same behavior (rather than shared) -- small, stable, and this
/// module's only real dependency on it; see this file's header comment.
[[nodiscard]] bool in_check(const Position& pos) noexcept {
    const Color us = pos.side_to_move;
    const board::Square king_sq =
        board::bitscan_forward(pos.pieces(us, board::PieceType::King));
    return board::is_square_attacked(pos, king_sq, board::opposite(us));
}

/// Returns true if the side to move (which must NOT be in check) has a
/// king step onto an empty, unattacked square -- i.e. at least one legal
/// quiet move exists. Used only to prove "not stalemate" cheaply when no
/// capture exists, so the full quiet-move generation can be skipped; a
/// false result proves nothing (other pieces may still have legal moves)
/// and the caller then falls back to full generation. The attack test
/// removes the king from the occupancy so a slider's ray through the
/// king's current square still counts as attacking the square behind it
/// (same technique movegen's own king-move legality check uses).
[[nodiscard]] bool king_has_safe_quiet_step(const Position& pos) noexcept {
    const Color us = pos.side_to_move;
    const board::Square king_sq =
        board::bitscan_forward(pos.pieces(us, board::PieceType::King));
    board::Bitboard occ = pos.occupied();
    board::clear_bit(occ, king_sq);
    board::Bitboard steps = board::king_attacks(king_sq) & ~pos.occupied();
    while (steps != 0) {
        const board::Square to = board::pop_lsb(steps);
        if (!board::is_square_attacked(pos, to, board::opposite(us), occ)) {
            return true;
        }
    }
    return false;
}

/// Returns true if making `move` would leave the opponent (whoever is to
/// move after it) in check. Precondition: `move` is a legal NON-capture,
/// NON-promotion move (the only kind this module ever asks about; the
/// caller admits captures and promotions unconditionally and never
/// reaches this function for them). Computed directly from bitboards
/// rather than by making and unmaking the move (Session 246; this runs
/// once per quiet move at every first-ply quiescence node): the mover's
/// own piece is relocated from `from` to `to` in a copy of the occupancy
/// and of its own piece set, and the enemy king square is then tested
/// for attack by our rooks/queens, bishops/queens, knights and pawns --
/// which covers both direct and discovered checks (a vacated `from`
/// square opens a slider's ray through the new occupancy). A king move
/// can never give check, so the mover being the king needs no special
/// case. Castling is the one quiet move that relocates TWO pieces and
/// is rare, so it keeps the original make/unmake test. Technique: CPW
/// "Checks and Pinned Pieces" / standard direct+discovered check test.
[[nodiscard]] bool gives_check(Position& pos, Move move) noexcept {
    const board::MoveFlag flag = move.flag();
    if (flag == board::MoveFlag::KingCastle || flag == board::MoveFlag::QueenCastle) {
        UndoInfo undo;
        board::make_move(pos, move, undo);
        const bool result = in_check(pos);
        board::unmake_move(pos, move, undo);
        return result;
    }

    const Color us = pos.side_to_move;
    const Color them = board::opposite(us);
    const board::Square from = move.from();
    const board::Square to = move.to();
    const board::Square enemy_king = board::bitscan_forward(pos.pieces(them, board::PieceType::King));
    const board::PieceType moved = board::piece_type_of(pos.piece_at(from));

    const board::Bitboard from_bb = board::square_bb(from);
    const board::Bitboard to_bb = board::square_bb(to);
    const board::Bitboard occ = (pos.occupied() & ~from_bb) | to_bb;

    // Our attackers of each kind, with the moved piece relocated.
    const auto relocated = [&](board::PieceType pt) noexcept {
        board::Bitboard bb = pos.pieces(us, pt);
        if (pt == moved) {
            bb = (bb & ~from_bb) | to_bb;
        }
        return bb;
    };
    const board::Bitboard queens = relocated(board::PieceType::Queen);
    if ((board::rook_attacks(enemy_king, occ) & (relocated(board::PieceType::Rook) | queens)) != 0) {
        return true;
    }
    if ((board::bishop_attacks(enemy_king, occ) & (relocated(board::PieceType::Bishop) | queens)) != 0) {
        return true;
    }
    if ((board::knight_attacks(enemy_king) & relocated(board::PieceType::Knight)) != 0) {
        return true;
    }
    return (board::pawn_attacks(them, enemy_king) & relocated(board::PieceType::Pawn)) != 0;
}

/// Simple capture-only descending-MVV-LVA sort for quiescence's own
/// candidate list -- deliberately not the fuller order_moves() scheme
/// (search/ordering.h): quiescence doesn't thread a TT/KillerTable/
/// HistoryTable through (see this file's header comment on scope), and
/// non-capture check-evasions/checking moves have no meaningful MVV-LVA
/// score anyway (mvv_lva_score() assumes a genuine capture), so they're
/// simply left after every capture, in whatever order movegen produced
/// them, via this being a stable sort.
void order_captures_first(MoveList& moves, const Position& pos) noexcept {
    struct ScoredMove {
        Move move;
        int score;
    };
    const int count = moves.size();
    // Not value-initialised: only [0, count) is read (see order_moves()).
    std::array<ScoredMove, board::kMaxMoves> scored;
    for (int i = 0; i < count; ++i) {
        const Move m = moves[i];
        scored[static_cast<std::size_t>(i)] = {m, m.is_capture() ? mvv_lva_score(pos, m) : -kInfinity};
    }
    // Stable insertion sort (same ordering as std::stable_sort, no
    // temporary-buffer allocation; candidate lists here are short).
    for (int i = 1; i < count; ++i) {
        const ScoredMove key = scored[static_cast<std::size_t>(i)];
        int j = i;
        while (j > 0 && scored[static_cast<std::size_t>(j - 1)].score < key.score) {
            scored[static_cast<std::size_t>(j)] = scored[static_cast<std::size_t>(j - 1)];
            --j;
        }
        scored[static_cast<std::size_t>(j)] = key;
    }
    for (int i = 0; i < count; ++i) {
        moves[i] = scored[static_cast<std::size_t>(i)].move;
    }
}

/// Mirrors search.cpp's own contempt_draw_score() of the same behavior
/// -- a private, module-local duplicate rather than a shared one, same
/// "small, stable, and this module's only real dependency on it"
/// convention as this file's own in_check() above (that function's own
/// comment explains why duplicating a one-line helper like this beats
/// adding a cross-file declaration for it).
[[nodiscard]] constexpr int contempt_draw_score(const Position& pos,
                                                 int contempt_white_pov) noexcept {
    return pos.side_to_move == Color::White ? kDrawScore - contempt_white_pov
                                             : kDrawScore + contempt_white_pov;
}

int quiescence_impl(Position& pos, int alpha, int beta, int ply, std::uint64_t& nodes,
                     bool include_checks, int qs_ply, eval::PawnHashTable* pawn_tt,
                     eval::EvalCache* eval_cache, const eval::MaterialWeights* material_weights,
                     const eval::EvalWeightsOverride* eval_weights, SearchLimits* limits,
                     int contempt_white_pov, const eval::Score* mat_psqt) noexcept {
    // eval::EvalWeightsOverride's own six non-material fields, unpacked
    // once here -- same rationale/pattern as negamax()'s own identical
    // local aliases (search.cpp).
    const eval::PsqtWeights* const ew_psqt = eval_weights ? eval_weights->psqt : nullptr;
    const eval::MobilityWeights* const ew_mobility = eval_weights ? eval_weights->mobility : nullptr;
    const eval::SpaceWeights* const ew_space = eval_weights ? eval_weights->space : nullptr;
    const eval::ThreatsWeights* const ew_threats = eval_weights ? eval_weights->threats : nullptr;
    const eval::KingSafetyWeights* const ew_king_safety =
        eval_weights ? eval_weights->king_safety : nullptr;
    const eval::PawnsWeights* const ew_pawns = eval_weights ? eval_weights->pawns : nullptr;
    const eval::PieceBonusWeights* const ew_piece_bonuses =
        eval_weights ? eval_weights->piece_bonuses : nullptr;

    // Mid-search time-budget interruption (search.h's SearchLimits):
    // fast-path bail if a shallower quiescence/negamax() frame already
    // noticed the deadline has passed, mirroring negamax()'s own
    // top-of-function check (search.cpp) -- see SearchLimits' own doc
    // comment for why this cheap, unwind-one-frame-at-a-time approach
    // is safe even though it isn't a surgically precise interruption.
    if (limits != nullptr && limits->stopped) {
        return 0;
    }

    ++nodes;

    // Periodic deadline/external-stop/node-limit check, same node-count
    // granularity and rationale as negamax()'s own (search.cpp's
    // kTimeCheckNodeInterval comment, and its own comment on the three
    // independent trigger conditions -- a passed `deadline`, Lazy SMP's
    // `external_stop`, or UCI `go nodes`) -- checked after `nodes` is up
    // to date so both negamax()'s and quiescence()'s own counters
    // contribute to the same shared periodicity.
    if (limits != nullptr) {
        // Same cumulative, every-node limit test as negamax() (SearchLimits::nodes_base).
        const bool node_limit_reached =
            limits->has_node_limit && nodes + limits->nodes_base >= limits->max_nodes;
        if ((nodes & kTimeCheckNodeMask) == 0 || node_limit_reached) {
            const bool deadline_passed =
                limits->has_deadline && std::chrono::steady_clock::now() >= limits->deadline;
            const bool externally_stopped =
                limits->external_stop != nullptr &&
                limits->external_stop->load(std::memory_order_relaxed);
            if (deadline_passed || externally_stopped || node_limit_reached) {
                limits->stopped = true;
                return 0;
            }
        }
    }

    // UCI `info seldepth` (search.h's SearchLimits::seldepth doc
    // comment) -- quiescence search routinely reaches well past
    // negamax()'s own nominal horizon, so this is where `seldepth`
    // actually grows in practice, same rationale and mechanism as
    // negamax()'s own identical block (search.cpp).
    if (limits != nullptr && limits->seldepth != nullptr && ply > *limits->seldepth) {
        *limits->seldepth = ply;
    }

    const bool us_in_check = in_check(pos);

    MoveList legal_moves;
    bool quiet_move_exists = false; // legal quiet move proven without generating it
    if (us_in_check || include_checks) {
        // Full generation needed here: in check, EVERY legal move (not
        // just captures) is a candidate evasion below, not only
        // captures/promotions; `include_checks` additionally needs
        // quiets on hand to scan for checking moves in the candidates
        // loop below -- see this function's own header comment on
        // `include_checks`'s scope (only ever true at the very first
        // quiescence ply).
        board::generate_legal_moves(pos, legal_moves, board::GenType::All);
    } else {
        // Lazy generation (ROADMAP.md's "Staged / lazy move generation,"
        // Step 2a): with `us_in_check` and `include_checks` both false,
        // the candidates loop below can only ever admit a capture or a
        // promotion (its other two conditions can't fire), so quiet
        // moves are never actually needed -- UNLESS this position turns
        // out to have no captures/promotions at all, in which case
        // `legal_moves` alone can't distinguish "genuinely terminal
        // (stalemate)" from "merely quiet (legal moves exist, just none
        // of them a capture)," and the two return very different scores
        // just below (a draw score vs. the stand-pat eval) -- so quiets
        // are generated, but ONLY as a fallback for that one case, not
        // on every node the way GenType::All would.
        board::generate_legal_moves(pos, legal_moves, board::GenType::Captures);
        if (legal_moves.empty()) {
            // Session 246: a safe king step already proves a legal move
            // exists (not stalemate), so skip generating every quiet move
            // just to test non-emptiness; fall back to full generation
            // only when the king has no safe step.
            if (king_has_safe_quiet_step(pos)) {
                quiet_move_exists = true;
            } else {
                board::generate_legal_moves(pos, legal_moves, board::GenType::Quiets);
            }
        }
    }

    if (legal_moves.empty() && !quiet_move_exists) {
        // Genuinely terminal (checkmate/stalemate), not just "no noisy
        // moves left" -- matches negamax()'s own terminal handling
        // exactly, including the same ply-adjusted mate score.
        return us_in_check ? -(kMateScore - ply) : contempt_draw_score(pos, contempt_white_pov);
    }

    if (qs_ply >= kMaxQuiescencePly) {
        // Safety net (see kMaxQuiescencePly's comment) -- return a
        // best-effort static evaluation rather than recursing further,
        // even if `us_in_check` (there's no better cheap alternative at
        // this depth, and this branch is not expected to be reached in
        // normal play).
        const int white_relative = eval::evaluate(pos, pawn_tt, eval_cache, material_weights,
                                                    ew_psqt, ew_mobility, ew_space, ew_threats,
                                                    ew_king_safety, ew_pawns, mat_psqt, nullptr, nullptr,
                                                    ew_piece_bonuses);
        return pos.side_to_move == Color::White ? white_relative : -white_relative;
    }

    int best;
    if (!us_in_check) {
        // Stand-pat: "doing nothing further" is always an available
        // option when not in check (CPW "Quiescence Search") -- if the
        // position is already good enough to beat beta with no more
        // moves played, or better than anything found so far, that's a
        // real, legitimate baseline score, not a placeholder.
        //
        // Lazy evaluation (ROADMAP.md's NPS/Raw Speed track, "Lazy
        // evaluation / early-exit on cheap terms" item; eval::evaluate()'s
        // own doc comment on `lazy_alpha_white`/`lazy_beta_white`, eval.h,
        // has the full mechanism) -- this is the single highest-frequency
        // static-eval call site in the whole engine (every non-capture
        // quiescence node reaches it, and quiescence itself is entered on
        // every negamax() leaf), and it already has a genuine alpha/beta
        // window on hand with no extra plumbing needed, unlike a plain
        // "return the static eval" call that has no such window at all.
        // Converted to White's perspective exactly as this function's own
        // eval.h-documented convention requires (mirroring how `best`
        // itself gets un-converted two lines below).
        const int lazy_alpha_white = pos.side_to_move == Color::White ? alpha : -beta;
        const int lazy_beta_white = pos.side_to_move == Color::White ? beta : -alpha;
        const int white_relative =
            eval::evaluate(pos, pawn_tt, eval_cache, material_weights,
                            ew_psqt, ew_mobility, ew_space, ew_threats, ew_king_safety, ew_pawns,
                            mat_psqt, &lazy_alpha_white, &lazy_beta_white, ew_piece_bonuses);
        best = pos.side_to_move == Color::White ? white_relative : -white_relative;
        if (best >= beta) {
            return best;
        }
        if (best > alpha) {
            alpha = best;
        }
    } else {
        // In check: there is no stand-pat option -- silence isn't legal
        // when the king is under attack, so `best` starts pessimistic
        // and can only be established by actually trying an evasion
        // below (every one of `legal_moves` becomes a candidate in that
        // case, not just captures -- see the loop below).
        best = -kInfinity;
    }

    MoveList candidates;
    for (int i = 0; i < legal_moves.size(); ++i) {
        const Move move = legal_moves[i];
        // Captures AND promotions are always candidates, regardless of
        // `include_checks` -- both are forcing, material-changing moves
        // (docs/DECISIONS.md has the full bug account for the promotion
        // half of this condition). Before `move.is_promotion()` was
        // added here, a QUIET (non-capturing) promotion -- a pawn push
        // to the back rank that neither captures nor gives check --
        // matched none of this loop's branches once full-depth search
        // handed off to quiescence, so it was silently never tried:
        // qsearch would stand-pat on the pre-promotion material instead.
        // Capture-promotions were never affected (move.is_capture() is
        // already true for those, independent of this addition).
        // `include_checks` still gates ONLY plain checking quiets below
        // -- that flag exists to bound branching for a genuinely
        // unbounded category (any quiet move that happens to give
        // check), not for promotions, which are already a small, self-
        // limiting set (at most 4 non-capturing promotion moves exist in
        // any position -- one per promotable pawn, times up to... in
        // practice far fewer).
        if (us_in_check || move.is_capture() || move.is_promotion()) {
            candidates.push_back(move);
        } else if (include_checks && gives_check(pos, move)) {
            candidates.push_back(move);
        }
    }

    if (candidates.empty()) {
        // Not in check (see above -- that branch always fills
        // `candidates`), and no captures or, at the first ply, checking
        // moves either: the position is already quiet, so the stand-pat
        // baseline computed above is the final answer.
        return best;
    }

    // Delta pruning (CPW "Delta Pruning") guard: computed once per node,
    // not once per move -- the underlying question, "is alpha already
    // so far into mate-score territory that a centipawn-based margin
    // comparison would be meaningless," doesn't depend on which capture
    // is being considered, only on alpha itself (same reasoning as
    // search.cpp's negamax() own `alpha < kMateThreshold`/`beta <
    // kMateThreshold` guards on its own margin-based pruning). Without
    // this guard, delta pruning's own per-move check below could
    // wrongly skip EVERY capture at a node where alpha is already a
    // large mate score, since no ordinary captured-piece value could
    // ever close that gap -- a correctness bug, not just a missed
    // optimization, since it's checked here rather than folded directly
    // into the per-move condition below specifically to make this
    // safety reasoning visible in one place instead of repeated at
    // every candidate.
    // Dead-draw exemption (Session 238; same family as the "unreliable
    // material-only estimate" caveats CPW's "Delta Pruning" lists for
    // endgames): with at most kDeltaPruningMinPieces total pieces on the
    // board (both kings included), a capture can leave a dead-drawn
    // insufficient-material position (K vs K, K+minor vs K, ...) whose
    // eval::evaluate() value is 0 regardless of how large the material
    // deficit looked a moment earlier. This material-only check cannot see
    // that -- e.g. Kxh8 winning a rook that was the last thing keeping
    // K+R+B vs K alive scored as "-840cp + 500cp + margin < alpha" and the
    // capture was skipped, so razoring and the search above it trusted a
    // lost-looking fortress as a win (the wrong-bishop KBPK search
    // inconsistency, SESSIONS 237). Skipping delta pruning this sparse costs
    // essentially nothing: the node counts involved are tiny.
    const bool delta_pruning_may_apply = !us_in_check && alpha < kMateThreshold &&
                                         board::popcount(pos.occupied()) > kDeltaPruningMinPieces;

    order_captures_first(candidates, pos);

    for (int i = 0; i < candidates.size(); ++i) {
        const Move move = candidates[i];

        // Delta pruning (CPW "Delta Pruning"): skip a capture outright,
        // before even paying for SEE below, when the captured piece's
        // raw value plus a generous safety margin (kDeltaMargin, for
        // positional factors SEE/this material-only estimate can't see)
        // still couldn't plausibly bring the stand-pat baseline (`best`
        // -- see this function's stand-pat comment above) up to alpha.
        // Cheaper than SEE (no swap-algorithm simulation, just one
        // piece's value) and checked first for exactly that reason: a
        // capture delta pruning already rules out never needs SEE run
        // on it at all. Excludes capture-promotions deliberately (same
        // as SEE's own scope note doesn't need to, since SEE naturally
        // accounts for the promoted piece's value mid-sequence, but this
        // simpler check does NOT -- a promotion's value swing is large
        // and would make the plain captured-piece-value estimate
        // unreliable here specifically): `en_passant`'s captured pawn
        // sits one rank behind `move.to()`, not on it (same fact SEE's
        // own implementation already accounts for -- search/see.cpp),
        // so the captured piece's type is read the same way SEE reads
        // it, not assumed from `move.to()` unconditionally.
        if (delta_pruning_may_apply && move.is_capture() && !move.is_promotion()) {
            const board::PieceType captured_type = move.is_en_passant()
                                                        ? board::PieceType::Pawn
                                                        : board::piece_type_of(pos.piece_at(move.to()));
            const int captured_value = eval::material_value(captured_type).mg;
            if (best + captured_value + kDeltaMargin < alpha) {
                continue;
            }
        }

        // SEE pruning (ROADMAP.md: "with SEE pruning"): skip captures
        // that lose material even after all reasonable recaptures --
        // but never when in check (every evasion must be tried
        // regardless of material cost; skipping the only legal escape
        // because it "looks bad" materially would be a correctness bug,
        // not an optimization) and never for a non-capture checking
        // move (SEE only evaluates capture sequences).
        if (!us_in_check && move.is_capture() && static_exchange_evaluation(pos, move) < 0) {
            continue;
        }

        UndoInfo undo;
        // `mover`/`moved_piece_type` are read BEFORE make_move() mutates
        // `pos` -- eval::material_psqt_delta()'s own doc comment
        // (eval/incremental.h) on why it needs the pre-move piece type
        // (still a Pawn for a promotion). Only actually needed when
        // `mat_psqt` is active; computing them unconditionally here is
        // one cheap read either way, not worth branching around.
        const Color mover = pos.side_to_move;
        const board::PieceType moved_piece_type = board::piece_type_of(pos.piece_at(move.from()));
        board::make_move(pos, move, undo);

        eval::Score child_mat_psqt_value{};
        const eval::Score* child_mat_psqt = nullptr;
        if (mat_psqt != nullptr) {
            child_mat_psqt_value =
                *mat_psqt + eval::material_psqt_delta(mover, moved_piece_type, move, undo);
            child_mat_psqt = &child_mat_psqt_value;
        }

        const int score = -quiescence_impl(pos, -beta, -alpha, ply + 1, nodes,
                                            /*include_checks=*/false, qs_ply + 1, pawn_tt,
                                            eval_cache, material_weights, eval_weights, limits,
                                            contempt_white_pov, child_mat_psqt);
        board::unmake_move(pos, move, undo);

        if (limits != nullptr && limits->stopped) {
            // The just-returned score came from a truncated subtree
            // (SearchLimits' own doc comment) -- don't trust it to
            // update `best`/`alpha` even transiently; stop trying
            // further candidates and let this call's own return value
            // propagate the interruption upward instead.
            break;
        }

        if (score > best) {
            best = score;
        }
        if (score > alpha) {
            alpha = score;
        }
        if (alpha >= beta) {
            break;
        }
    }

    return best;
}

} // namespace

int quiescence(Position& pos, int alpha, int beta, int ply, std::uint64_t& nodes,
               bool include_checks, eval::PawnHashTable* pawn_tt, eval::EvalCache* eval_cache,
               const eval::MaterialWeights* material_weights,
               const eval::EvalWeightsOverride* eval_weights, SearchLimits* limits,
               int contempt_white_pov, const eval::Score* mat_psqt) noexcept {
    return quiescence_impl(pos, alpha, beta, ply, nodes, include_checks, /*qs_ply=*/0, pawn_tt,
                            eval_cache, material_weights, eval_weights, limits, contempt_white_pov,
                            mat_psqt);
}

} // namespace nightwing::search
