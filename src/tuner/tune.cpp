// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
// src/tuner/tune.cpp
//
// See tune.h.

#include "tuner/tune.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

#include "board/fen.h"
#include "eval/eval.h"

namespace nightwing::tuner {

namespace {

/// L2 penalty (ROADMAP.md Tier 0 Step 5): `lambda * sum(param^2)` over
/// every NON-ANCHORED entry in `params`, evaluated against `weights`.
/// Anchored parameters are skipped — see TuneConfig::l2_lambda's own doc
/// comment (tune.h) for why. Short-circuits to exactly 0.0 for
/// lambda == 0.0 without touching `params` at all, so a default
/// (unregularized) run's reported loss is bit-for-bit compute_loss()'s
/// own bare MSE, not merely "a very small number away from it."
template <typename Weights, std::size_t N>
[[nodiscard]] double l2_penalty(const std::array<ParameterRef<Weights>, N>& params,
                                 const Weights& weights, double lambda) noexcept {
    if (lambda == 0.0) {
        return 0.0;
    }
    double sum_squares = 0.0;
    for (const ParameterRef<Weights>& param : params) {
        if (param.anchored) {
            continue;
        }
        const double value = param.get(weights);
        sum_squares += value * value;
    }
    return lambda * sum_squares;
}

/// Projects `value` back onto the same side of zero as `initial`
/// (TuneConfig::keep_initial_sign): a positive `initial` floors the value
/// at 0, a negative `initial` caps it at 0, and an `initial` of exactly 0
/// leaves it unconstrained.
[[nodiscard]] constexpr double clamp_to_initial_sign(double value, double initial) noexcept {
    if (initial > 0.0) {
        return value < 0.0 ? 0.0 : value;
    }
    if (initial < 0.0) {
        return value > 0.0 ? 0.0 : value;
    }
    return value;
}

} // namespace

double sigmoid(double x) noexcept { return 1.0 / (1.0 + std::exp(-x)); }

double compute_loss(const std::vector<SelfPlayPosition>& positions,
                     const eval::MaterialWeights& weights, double sigmoid_scale,
                     const eval::PsqtWeights* psqt_weights,
                     const eval::MobilityWeights* mobility_weights,
                     const eval::SpaceWeights* space_weights,
                     const eval::ThreatsWeights* threats_weights,
                     const eval::KingSafetyWeights* king_safety_weights,
                     const eval::PawnsWeights* pawns_weights) noexcept {
    if (positions.empty()) {
        return 0.0;
    }

    double sum_squared_error = 0.0;
    for (const SelfPlayPosition& position : positions) {
        const board::Position pos = board::parse_fen(position.fen);
        // pawn_tt/eval_cache both nullptr: this is an offline tuning
        // computation, not the search hot path either cache exists to
        // speed up (eval/pawn_tt.h's/eval/eval_cache.h's own header
        // comments), and eval_cache specifically MUST stay uninvolved
        // here regardless -- see evaluate()'s own doc comment on why it
        // never consults eval_cache when a material_weights, psqt_weights,
        // mobility_weights, space_weights, threats_weights,
        // king_safety_weights, OR pawns_weights override is in play.
        const int white_relative =
            eval::evaluate(pos, nullptr, nullptr, &weights, psqt_weights, mobility_weights,
                            space_weights, threats_weights, king_safety_weights, pawns_weights);
        const double predicted = sigmoid(static_cast<double>(white_relative) / sigmoid_scale);
        const double error = predicted - position.result;
        sum_squared_error += error * error;
    }
    return sum_squared_error / static_cast<double>(positions.size());
}

double compute_loss_from_scores(const std::vector<int>& white_relative_scores,
                                   const std::vector<double>& results,
                                   double sigmoid_scale) noexcept {
    if (white_relative_scores.empty() || white_relative_scores.size() != results.size()) {
        return 0.0;
    }
    double sum_squared_error = 0.0;
    for (std::size_t i = 0; i < white_relative_scores.size(); ++i) {
        const double predicted =
            sigmoid(static_cast<double>(white_relative_scores[i]) / sigmoid_scale);
        const double error = predicted - results[i];
        sum_squared_error += error * error;
    }
    return sum_squared_error / static_cast<double>(white_relative_scores.size());
}

SigmoidScaleFit fit_sigmoid_scale(const std::vector<SelfPlayPosition>& positions,
                                   double min_scale, double max_scale,
                                   double relative_tolerance) noexcept {
    SigmoidScaleFit fit;
    if (positions.empty() || !(min_scale > 0.0) || !(max_scale > min_scale)) {
        fit.degenerate = true;
        return fit;
    }

    // One evaluate() per position, at the compiled-in defaults -- the
    // same evaluation compute_loss() performs with every override
    // pointer null, minus the sigmoid, which is all K touches.
    const eval::MaterialWeights material = eval::default_material_weights();
    std::vector<int> scores;
    std::vector<double> results;
    scores.reserve(positions.size());
    results.reserve(positions.size());
    bool any_nonzero = false;
    for (const SelfPlayPosition& position : positions) {
        const board::Position pos = board::parse_fen(position.fen);
        const int white_relative = eval::evaluate(pos, nullptr, nullptr, &material);
        any_nonzero = any_nonzero || (white_relative != 0);
        scores.push_back(white_relative);
        results.push_back(position.result);
    }

    fit.loss_at_default_scale = compute_loss_from_scores(scores, results, 400.0);
    if (!any_nonzero) {
        // Loss is identical for every K: nothing to fit.
        fit.degenerate = true;
        fit.loss = fit.loss_at_default_scale;
        return fit;
    }

    auto loss_at_log = [&](double log_k) {
        ++fit.evaluations;
        return compute_loss_from_scores(scores, results, std::exp(log_k));
    };

    // Coarse log-spaced grid to bracket the minimum.
    constexpr int kGridPoints = 41;
    const double log_min = std::log(min_scale);
    const double log_max = std::log(max_scale);
    const double step = (log_max - log_min) / static_cast<double>(kGridPoints - 1);
    int best_index = 0;
    double best_loss = loss_at_log(log_min);
    for (int i = 1; i < kGridPoints; ++i) {
        const double loss = loss_at_log(log_min + step * i);
        if (loss < best_loss) {
            best_loss = loss;
            best_index = i;
        }
    }
    fit.hit_bound = (best_index == 0 || best_index == kGridPoints - 1);

    // Golden-section refinement inside the bracket around the best cell.
    double lo = log_min + step * std::max(best_index - 1, 0);
    double hi = log_min + step * std::min(best_index + 1, kGridPoints - 1);
    constexpr double kInvPhi = 0.6180339887498949;
    double x1 = hi - kInvPhi * (hi - lo);
    double x2 = lo + kInvPhi * (hi - lo);
    double f1 = loss_at_log(x1);
    double f2 = loss_at_log(x2);
    // Width in log space equals the relative width in K to first order.
    while ((hi - lo) > relative_tolerance) {
        if (f1 < f2) {
            hi = x2;
            x2 = x1;
            f2 = f1;
            x1 = hi - kInvPhi * (hi - lo);
            f1 = loss_at_log(x1);
        } else {
            lo = x1;
            x1 = x2;
            f1 = f2;
            x2 = lo + kInvPhi * (hi - lo);
            f2 = loss_at_log(x2);
        }
    }

    fit.sigmoid_scale = std::exp(0.5 * (lo + hi));
    fit.loss = compute_loss_from_scores(scores, results, fit.sigmoid_scale);
    return fit;
}

TuneResult tune(const std::vector<SelfPlayPosition>& positions,
                 const eval::MaterialWeights& initial_weights, const TuneConfig& config) {
    TuneResult result;
    result.weights = initial_weights;
    result.initial_loss = compute_loss(positions, result.weights, config.sigmoid_scale) +
                           l2_penalty(kMaterialParameters, result.weights, config.l2_lambda);
    result.history.push_back(TuneIteration{0, result.initial_loss});

    std::array<double, kMaterialParameters.size()> gradient{};

    for (int iteration = 1; iteration <= config.iterations; ++iteration) {
        // Full-batch numerical gradient: every parameter's finite-
        // difference probe evaluates compute_loss() over the WHOLE
        // training set, not a random mini-batch -- acceptable at this
        // module's current scale (10 parameters, a self-play-sized
        // training set -- tuner/selfplay.h's own defaults produce a
        // modest number of games) where each iteration's
        // `2 * kMaterialParameters.size() + 1` compute_loss() calls stay
        // cheap; a future session covering many more eval terms with a
        // much larger corpus might need to revisit this for runtime,
        // but that's not a concern this module's first, material-only
        // version needs to solve yet.
        for (std::size_t i = 0; i < kMaterialParameters.size(); ++i) {
            // Anchored parameters (kMaterialParameters' own comment: pawn_mg/
            // pawn_eg, to remove the loss surface's flat scale-degeneracy
            // direction) never move, so there's no point spending two
            // compute_loss() passes estimating a gradient for one — leave
            // it at exactly 0.0 and skip straight to the next parameter.
            if (kMaterialParameters[i].anchored) {
                gradient[i] = 0.0;
                continue;
            }

            const MaterialParameterRef& param = kMaterialParameters[i];
            const double original = param.get(result.weights);

            param.set(result.weights, original + config.finite_diff_epsilon);
            const double loss_plus = compute_loss(positions, result.weights, config.sigmoid_scale);

            param.set(result.weights, original - config.finite_diff_epsilon);
            const double loss_minus =
                compute_loss(positions, result.weights, config.sigmoid_scale);

            param.set(result.weights, original); // restore before moving to the next parameter
            gradient[i] = (loss_plus - loss_minus) / (2.0 * config.finite_diff_epsilon);

            // ROADMAP.md Tier 0 Step 5: the L2 penalty's own gradient
            // (d/dw[lambda*w^2] = 2*lambda*w) is added ANALYTICALLY here
            // rather than folded into the finite-difference probe above —
            // it's already known in closed form, exactly, so there's no
            // reason to spend two more compute_loss() calls (or add any
            // extra finite-difference noise) discovering a slope this
            // simple. Exactly 0.0 whenever config.l2_lambda is 0.0 (the
            // default), leaving this identical to the pre-Step-5 gradient.
            gradient[i] += 2.0 * config.l2_lambda * original;
        }

        // Apply every parameter's step simultaneously (true gradient
        // descent), only after every parameter's own gradient has been
        // estimated against the SAME starting weights -- updating a
        // parameter in place before the next parameter's own finite-
        // difference probe would make each probe see a partially-
        // updated weight vector instead of a consistent one, closer to
        // coordinate descent than the gradient descent this module (and
        // ROADMAP.md's own wording) means to implement.
        for (std::size_t i = 0; i < kMaterialParameters.size(); ++i) {
            // gradient[i] is already exactly 0.0 for an anchored parameter
            // (the loop above), so this would be a no-op anyway -- skipped
            // explicitly rather than relying on that, so an anchored
            // field's value is provably never touched by this function at
            // all, not just arithmetically unchanged by it.
            if (kMaterialParameters[i].anchored) {
                continue;
            }
            const MaterialParameterRef& param = kMaterialParameters[i];
            param.set(result.weights, param.get(result.weights) - config.learning_rate * gradient[i]);
        }

        const double loss_after_step =
            compute_loss(positions, result.weights, config.sigmoid_scale) +
            l2_penalty(kMaterialParameters, result.weights, config.l2_lambda);
        result.history.push_back(TuneIteration{iteration, loss_after_step});
    }

    result.final_loss = result.history.back().loss;
    return result;
}

namespace {

/// Every PsqtWeights field paired with its own analytic-gradient
/// accumulator field, both `std::array<double, 64>*` — lets
/// compute_psqt_gradient() below apply "add this position's
/// contribution" / "divide by N" as one small loop over 12 (field,
/// gradient-field) pairs instead of 12 hand-repeated statements each.
struct PsqtFieldPair {
    detail::PsqtArrayMemberPtr field;
};

// Declaration order matches eval/psqt.cpp's own switch (Pawn, Knight,
// Bishop, Rook, Queen, King), mg immediately followed by eg for each --
// purely a readability convention, not load-bearing (each entry is
// looked up by piece type below, never by position in this array).
inline constexpr std::array<PsqtFieldPair, 12> kPsqtFieldPairs = {{
    {&eval::PsqtWeights::pawn_mg},   {&eval::PsqtWeights::pawn_eg},
    {&eval::PsqtWeights::knight_mg}, {&eval::PsqtWeights::knight_eg},
    {&eval::PsqtWeights::bishop_mg}, {&eval::PsqtWeights::bishop_eg},
    {&eval::PsqtWeights::rook_mg},   {&eval::PsqtWeights::rook_eg},
    {&eval::PsqtWeights::queen_mg},  {&eval::PsqtWeights::queen_eg},
    {&eval::PsqtWeights::king_mg},   {&eval::PsqtWeights::king_eg},
}};

/// This piece type's (mg field, eg field) pair in a PsqtWeights —
/// mirrors eval/psqt.cpp's own psqt_value() switch exactly (same field
/// per piece type), factored out here so compute_psqt_gradient() below
/// has one switch, not one per position. Returns {nullptr, nullptr} for
/// PieceType::None (never actually reached — callers already skip
/// Piece::None board squares before calling this).
///
/// Return type is `detail::PsqtArrayMemberPtr` (tune.h), not the
/// pointer-to-member-array type written out inline here a second time —
/// confirmed via GitHub Actions CI (Windows Debug/Release, run
/// 94909780687) that writing it out inline, nested directly inside this
/// std::pair<...>, hits the exact same MSVC parser limitation
/// kPsqtFields' own introducing entry (docs/DECISIONS.md, 2026-09-15
/// (4)) already found and fixed the same way, in a different file. Two
/// independent occurrences of the identical MSVC failure mode, in two
/// different declarations, is why this fix reuses that file's own
/// existing named alias here rather than introducing a second, separate
/// one purely local to this file — one alias, defined once, is less
/// surface for a THIRD occurrence to slip past unnoticed.
[[nodiscard]] std::pair<detail::PsqtArrayMemberPtr, detail::PsqtArrayMemberPtr>
psqt_field_pair(board::PieceType type) noexcept {
    switch (type) {
        case board::PieceType::Pawn:
            return {&eval::PsqtWeights::pawn_mg, &eval::PsqtWeights::pawn_eg};
        case board::PieceType::Knight:
            return {&eval::PsqtWeights::knight_mg, &eval::PsqtWeights::knight_eg};
        case board::PieceType::Bishop:
            return {&eval::PsqtWeights::bishop_mg, &eval::PsqtWeights::bishop_eg};
        case board::PieceType::Rook:
            return {&eval::PsqtWeights::rook_mg, &eval::PsqtWeights::rook_eg};
        case board::PieceType::Queen:
            return {&eval::PsqtWeights::queen_mg, &eval::PsqtWeights::queen_eg};
        case board::PieceType::King:
            return {&eval::PsqtWeights::king_mg, &eval::PsqtWeights::king_eg};
        case board::PieceType::None:
        default:
            return {nullptr, nullptr};
    }
}

} // namespace

eval::PsqtWeights compute_psqt_gradient(const std::vector<SelfPlayPosition>& positions,
                                         const eval::MaterialWeights& material_weights,
                                         const eval::PsqtWeights& psqt_weights,
                                         double sigmoid_scale) noexcept {
    eval::PsqtWeights gradient{}; // every std::array<double, 64> value-initialized to 0.0
    if (positions.empty()) {
        return gradient;
    }

    for (const SelfPlayPosition& position : positions) {
        const board::Position pos = board::parse_fen(position.fen);
        const int white_relative =
            eval::evaluate(pos, nullptr, nullptr, &material_weights, &psqt_weights);
        const double predicted = sigmoid(static_cast<double>(white_relative) / sigmoid_scale);
        const double error = predicted - position.result;
        // d(this position's squared error)/d(white_relative): MSE's own
        // outer derivative (2*error) times sigmoid's derivative
        // (predicted*(1-predicted)) times the 1/sigmoid_scale chain-rule
        // factor evaluate()'s centipawn-to-sigmoid-argument scaling
        // introduces -- the same quantity a finite-difference probe of
        // compute_loss() would approximate numerically, in closed form.
        const double outer = 2.0 * error * predicted * (1.0 - predicted) / sigmoid_scale;

        const int phase = eval::compute_phase(pos);
        const double mg_weight = static_cast<double>(phase) / eval::kMaxPhase;
        const double eg_weight = static_cast<double>(eval::kMaxPhase - phase) / eval::kMaxPhase;

        for (board::Square sq = 0; sq < board::kNumSquares; ++sq) {
            const board::Piece piece = pos.piece_at(sq);
            if (piece == board::Piece::None) {
                continue;
            }
            const board::PieceType type = board::piece_type_of(piece);
            const board::Color color = board::color_of(piece);

            // sign: this piece's own contribution to evaluate()'s White-
            // relative score is ADDED for White, SUBTRACTED for Black
            // (eval.cpp's material_value()+psqt_value() loop) -- mirrored
            // here exactly, since that sign is exactly what flows through
            // to d(white_relative)/d(cell) too.
            const double sign = (color == board::Color::White) ? 1.0 : -1.0;

            // idx: the exact PsqtWeights cell psqt_value() itself would
            // have read for this piece/square -- mirror_vertical() (sq
            // ^ 56) for Black on every color-distinct piece type, `sq`
            // directly for Knight/Queen (no color distinction -- see
            // eval/psqt.cpp's own header comment) or for White.
            const bool color_distinct =
                type != board::PieceType::Knight && type != board::PieceType::Queen;
            const auto idx = static_cast<std::size_t>(
                (color == board::Color::White || !color_distinct) ? sq : (sq ^ 56));

            const auto [mg_field, eg_field] = psqt_field_pair(type);
            if (mg_field == nullptr) {
                continue; // defensive only -- Piece::None already skipped above
            }
            (gradient.*mg_field)[idx] += outer * sign * mg_weight;
            (gradient.*eg_field)[idx] += outer * sign * eg_weight;
        }
    }

    const double n = static_cast<double>(positions.size());
    for (const PsqtFieldPair& pair : kPsqtFieldPairs) {
        for (double& value : gradient.*pair.field) {
            value /= n;
        }
    }
    return gradient;
}

PsqtTuneResult tune_psqt(const std::vector<SelfPlayPosition>& positions,
                          const eval::MaterialWeights& material_weights,
                          const eval::PsqtWeights& initial_psqt_weights, const TuneConfig& config) {
    PsqtTuneResult result;
    result.weights = initial_psqt_weights;
    result.initial_loss =
        compute_loss(positions, material_weights, config.sigmoid_scale, &result.weights) +
        l2_penalty(kPsqtParameters, result.weights, config.l2_lambda);
    result.history.push_back(TuneIteration{0, result.initial_loss});

    for (int iteration = 1; iteration <= config.iterations; ++iteration) {
        eval::PsqtWeights gradient =
            compute_psqt_gradient(positions, material_weights, result.weights, config.sigmoid_scale);

        // Step 5's L2 term applies here exactly as it does in tune():
        // added analytically (2*lambda*value), on top of the analytic
        // MSE gradient compute_psqt_gradient() already computed above --
        // no finite differences anywhere in this function at all.
        if (config.l2_lambda != 0.0) {
            for (const PsqtParameterRef& param : kPsqtParameters) {
                // kPsqtParameters has no anchored entries (its own doc
                // comment, tune.h) -- every cell gets the penalty term.
                const double value = param.get(result.weights);
                param.set(gradient, param.get(gradient) + 2.0 * config.l2_lambda * value);
            }
        }

        for (const PsqtParameterRef& param : kPsqtParameters) {
            param.set(result.weights,
                      param.get(result.weights) - config.learning_rate * param.get(gradient));
        }

        const double loss_after_step =
            compute_loss(positions, material_weights, config.sigmoid_scale, &result.weights) +
            l2_penalty(kPsqtParameters, result.weights, config.l2_lambda);
        result.history.push_back(TuneIteration{iteration, loss_after_step});
    }

    result.final_loss = result.history.back().loss;
    return result;
}

namespace {

// One tiny overload per "beyond PSQT" Weights type, each forwarding to
// compute_loss()'s own correctly-named optional slot — lets tune_term()
// below call `compute_loss_for(positions, material_weights,
// sigmoid_scale, result.weights)` generically, via ordinary overload
// resolution on `w`'s static type, instead of tune_term() itself
// needing to know which of compute_loss()'s six trailing pointer
// parameters corresponds to any given `Weights` template argument.
double compute_loss_for(const std::vector<SelfPlayPosition>& positions,
                         const eval::MaterialWeights& material_weights, double sigmoid_scale,
                         const eval::MobilityWeights& w) noexcept {
    return compute_loss(positions, material_weights, sigmoid_scale, /*psqt_weights=*/nullptr, &w);
}

double compute_loss_for(const std::vector<SelfPlayPosition>& positions,
                         const eval::MaterialWeights& material_weights, double sigmoid_scale,
                         const eval::SpaceWeights& w) noexcept {
    return compute_loss(positions, material_weights, sigmoid_scale, /*psqt_weights=*/nullptr,
                         /*mobility_weights=*/nullptr, &w);
}

double compute_loss_for(const std::vector<SelfPlayPosition>& positions,
                         const eval::MaterialWeights& material_weights, double sigmoid_scale,
                         const eval::ThreatsWeights& w) noexcept {
    return compute_loss(positions, material_weights, sigmoid_scale, /*psqt_weights=*/nullptr,
                         /*mobility_weights=*/nullptr, /*space_weights=*/nullptr, &w);
}

double compute_loss_for(const std::vector<SelfPlayPosition>& positions,
                         const eval::MaterialWeights& material_weights, double sigmoid_scale,
                         const eval::KingSafetyWeights& w) noexcept {
    return compute_loss(positions, material_weights, sigmoid_scale, /*psqt_weights=*/nullptr,
                         /*mobility_weights=*/nullptr, /*space_weights=*/nullptr,
                         /*threats_weights=*/nullptr, &w);
}

double compute_loss_for(const std::vector<SelfPlayPosition>& positions,
                         const eval::MaterialWeights& material_weights, double sigmoid_scale,
                         const eval::PawnsWeights& w) noexcept {
    return compute_loss(positions, material_weights, sigmoid_scale, /*psqt_weights=*/nullptr,
                         /*mobility_weights=*/nullptr, /*space_weights=*/nullptr,
                         /*threats_weights=*/nullptr, /*king_safety_weights=*/nullptr, &w);
}

// Shared implementation behind tune_mobility()/tune_space()/
// tune_threats()/tune_king_safety()/tune_pawns() (tune.h) — the exact
// same finite-difference gradient-descent shape tune()'s own
// kMaterialParameters loop above uses (full-batch numerical gradient,
// simultaneous parameter update, TuneConfig::l2_lambda's analytic
// gradient contribution added the same way), generalized over `Weights`
// via `params` and `compute_loss_for()`'s overload set above instead of
// being hand-copied once per term. See tune.h's own "Generalize tune()"
// section header comment for why no `anchored` field is special-cased
// here, unlike tune()'s own loop.
template <typename Weights, std::size_t N>
TermTuneResult<Weights> tune_term(const std::vector<SelfPlayPosition>& positions,
                                   const eval::MaterialWeights& material_weights,
                                   const std::array<ParameterRef<Weights>, N>& params,
                                   const Weights& initial_weights, const TuneConfig& config) {
    TermTuneResult<Weights> result;
    result.weights = initial_weights;
    result.initial_loss =
        compute_loss_for(positions, material_weights, config.sigmoid_scale, result.weights) +
        l2_penalty(params, result.weights, config.l2_lambda);
    result.history.push_back(TuneIteration{0, result.initial_loss});

    std::array<double, N> gradient{};

    for (int iteration = 1; iteration <= config.iterations; ++iteration) {
        for (std::size_t i = 0; i < N; ++i) {
            const ParameterRef<Weights>& param = params[i];
            const double original = param.get(result.weights);

            param.set(result.weights, original + config.finite_diff_epsilon);
            const double loss_plus =
                compute_loss_for(positions, material_weights, config.sigmoid_scale, result.weights);

            param.set(result.weights, original - config.finite_diff_epsilon);
            const double loss_minus =
                compute_loss_for(positions, material_weights, config.sigmoid_scale, result.weights);

            param.set(result.weights, original); // restore before the next parameter's probe
            gradient[i] = (loss_plus - loss_minus) / (2.0 * config.finite_diff_epsilon);
            gradient[i] += 2.0 * config.l2_lambda * original;
        }

        for (std::size_t i = 0; i < N; ++i) {
            const ParameterRef<Weights>& param = params[i];
            double updated = param.get(result.weights) - config.learning_rate * gradient[i];
            if (config.keep_initial_sign) {
                updated = clamp_to_initial_sign(updated, param.get(initial_weights));
            }
            param.set(result.weights, updated);
        }

        const double loss_after_step =
            compute_loss_for(positions, material_weights, config.sigmoid_scale, result.weights) +
            l2_penalty(params, result.weights, config.l2_lambda);
        result.history.push_back(TuneIteration{iteration, loss_after_step});
    }

    result.final_loss = result.history.back().loss;
    return result;
}

} // namespace

TermTuneResult<eval::MobilityWeights>
tune_mobility(const std::vector<SelfPlayPosition>& positions,
              const eval::MaterialWeights& material_weights,
              const eval::MobilityWeights& initial_weights, const TuneConfig& config) {
    return tune_term(positions, material_weights, kMobilityParameters, initial_weights, config);
}

TermTuneResult<eval::SpaceWeights> tune_space(const std::vector<SelfPlayPosition>& positions,
                                               const eval::MaterialWeights& material_weights,
                                               const eval::SpaceWeights& initial_weights,
                                               const TuneConfig& config) {
    return tune_term(positions, material_weights, kSpaceParameters, initial_weights, config);
}

TermTuneResult<eval::ThreatsWeights>
tune_threats(const std::vector<SelfPlayPosition>& positions,
             const eval::MaterialWeights& material_weights,
             const eval::ThreatsWeights& initial_weights, const TuneConfig& config) {
    return tune_term(positions, material_weights, kThreatsParameters, initial_weights, config);
}

TermTuneResult<eval::KingSafetyWeights>
tune_king_safety(const std::vector<SelfPlayPosition>& positions,
                  const eval::MaterialWeights& material_weights,
                  const eval::KingSafetyWeights& initial_weights, const TuneConfig& config) {
    return tune_term(positions, material_weights, kKingSafetyParameters, initial_weights, config);
}

TermTuneResult<eval::PawnsWeights> tune_pawns(const std::vector<SelfPlayPosition>& positions,
                                               const eval::MaterialWeights& material_weights,
                                               const eval::PawnsWeights& initial_weights,
                                               const TuneConfig& config) {
    return tune_term(positions, material_weights, kPawnsParameters, initial_weights, config);
}

std::vector<SelfPlayPosition> stratify_by_phase(const std::vector<SelfPlayPosition>& positions,
                                                std::uint64_t seed) {
    std::vector<std::vector<std::size_t>> buckets(kPhaseBucketCount);
    for (std::size_t i = 0; i < positions.size(); ++i) {
        try {
            const board::Position pos = board::parse_fen(positions[i].fen);
            buckets[static_cast<std::size_t>(
                        phase_bucket(eval::compute_phase(pos), eval::kMaxPhase))]
                .push_back(i);
        } catch (...) {
            // Unparseable FEN: skip, same as an unusable corpus line.
        }
    }
    std::size_t per_bucket = buckets[0].size();
    for (const auto& b : buckets) {
        per_bucket = std::min(per_bucket, b.size());
    }
    std::mt19937_64 rng(seed);
    std::vector<SelfPlayPosition> out;
    out.reserve(per_bucket * kPhaseBucketCount);
    for (auto& b : buckets) {
        std::shuffle(b.begin(), b.end(), rng);
        for (std::size_t k = 0; k < per_bucket; ++k) {
            out.push_back(positions[b[k]]);
        }
    }
    return out;
}

} // namespace nightwing::tuner
