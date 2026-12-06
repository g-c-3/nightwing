// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
#pragma once
// src/tuner/tune.h
//
// Gradient-descent Texel-style tuning loop — the second of this
// module's two ROADMAP.md Phase 5 sub-parts ("Texel/SPSA tuner module
// (self-play data generation + gradient descent)"; the first,
// tuner/selfplay.h, is done — see docs/DECISIONS.md, this file's own
// introducing entry). This is a from-scratch implementation of the
// publicly documented "Texel's Tuning Method"
// (https://www.chessprogramming.org/Texel%27s_Tuning_Method) — no code
// copied from Texel or any other engine/tuner.
//
// SCOPE, AS OF THIS SESSION: `tune()` below still only tunes
// `kMaterialParameters` — only the 5 base material weights (pawn/
// knight/bishop/rook/queen, mg and eg each, 10 scalars total) are
// actually Texel-tuned by calling tune() today. Tier 0 Step 3 (docs/
// DECISIONS.md, this file's own ParameterRef<Weights> entry)
// generalized the enumerable-parameter-list ABSTRACTION itself
// (MaterialParameterRef/kMaterialParameters below) to also cover
// PsqtWeights (kPsqtParameters, further down this file); Tier 0 Step 4
// (docs/DECISIONS.md, this file's own compute_loss() `psqt_weights`
// entry) then wired `eval::PsqtWeights` all the way through
// `compute_loss()`/`eval::evaluate()`'s own nullable-override
// convention — `compute_loss()` below now accepts an OPTIONAL
// `psqt_weights` parameter alongside its required material `weights`,
// forwarding both independently to `evaluate()`. `tune()` itself,
// however, still only enumerates/updates `kMaterialParameters` — it
// does not yet pass a non-null `psqt_weights` through to
// `compute_loss()`, so a real PSQT-tuning run isn't possible by
// calling `tune()` yet, only by calling `compute_loss()` directly at a
// hand-picked PSQT vector (which is exactly what this session's own
// new tests below do, to verify the wiring). Generalizing `tune()`
// itself to actually run a `kPsqtParameters`-driven tuning job is a
// separate, later step — see ROADMAP.md Tier 0's remaining steps.
// Mobility (Tier 0 Step 7, kMobilityParameters below, docs/
// DECISIONS.md), space (Tier 0 Step 8a, kSpaceParameters below),
// threats (Tier 0 Step 8b's first sub-step, kThreatsParameters below),
// king safety (Tier 0 Step 8b's second sub-step, kKingSafetyParameters
// below), and pawn structure (Tier 0 Step 8b's third and final
// sub-step, kPawnsParameters below) have since gained the same
// ParameterRef table treatment PSQT already has, each with a matching
// optional `compute_loss()` parameter, forwarded straight to
// `eval::evaluate()` the same uniform way `psqt_weights` already is —
// but, like PSQT, NONE of the five is yet actually enumerated/updated
// by `tune()` itself, only independently correct and tested ahead of
// that wiring. Every eval term this module can reach now has its own
// ParameterRef table — ROADMAP.md's own Step 8's three sub-steps (8a
// space, 8b threats/king-safety/pawns) are all closed as of this
// session, though "closed" here means "has a table and passes its own
// tests," not "tune() actually consumes it yet" — see docs/DECISIONS.md
// for the full rationale on why material values were this module's
// first covered term, and eval/psqt.h's own MaterialWeights/PsqtWeights
// doc comments for the runtime-mutable-parameter-vector design those
// two terms already have.
//
// Tier 0 Step 5 (docs/DECISIONS.md, this file's own dated entry) added
// TuneConfig::l2_lambda, an optional L2 regularization term (default
// 0.0, so every pre-existing tuning run is unaffected) applied inside
// tune()'s own gradient-descent loop — see that field's own doc comment
// below. Tier 0 Step 6 added compute_psqt_gradient() and tune_psqt(),
// further down this file: an analytic (not finite-difference) gradient
// for PSQT's 768 cells, and a real, callable PSQT-tuning loop built on
// top of it — see both of their own doc comments for why an analytic
// gradient is valid here specifically (PSQT is exactly linear in each
// table cell) and what Step 6's own remaining, non-code items still are.
//
// ALGORITHM: for each of `iterations` steps, computes a NUMERICAL
// (finite-difference) gradient of compute_loss() with respect to every
// NON-ANCHORED parameter in kMaterialParameters (below) — pawn_mg/
// pawn_eg are anchored (kMaterialParameters' own comment has the full
// rationale: fixing the pawn removes a flat, degenerate scaling
// direction the loss surface otherwise has) and are never perturbed or
// updated, staying exactly equal to whatever `initial_weights` passed
// in for the whole run — not an analytic gradient.
// Material's own contribution to evaluate() happens to be exactly
// linear (each weight's analytic partial derivative would just be that
// piece type's board-relative count), which would make an analytic
// gradient easy for THIS term specifically — but this module
// deliberately doesn't special-case that: treating evaluate() as an
// opaque function of its weight vector (probe two nearby points,
// estimate the slope) is what will keep working unchanged once future
// sessions extend MaterialWeights-equivalent coverage to genuinely
// non-linear terms (PSQT interpolation, mobility, king safety, ...),
// where a hand-derived analytic gradient per term would be real,
// term-specific extra work every time. TuneConfig::finite_diff_epsilon
// (below) documents a real numerical subtlety this choice runs into
// given material_value()'s int-valued (round_to_int()-rounded, eval/
// psqt.h) output.
//
// LOSS: the standard Texel's Tuning Method loss — mean squared error
// between sigmoid(white_relative_eval / TuneConfig::sigmoid_scale) and
// each sampled position's actual game result (tuner::SelfPlayPosition::
// result, selfplay.h — White's perspective, matching evaluate()'s own
// White-relative convention with no per-position sign flip needed).
// `sigmoid_scale` (default 400.0, i.e. Texel's conventional K = 1/400)
// is a fixed constant here, not itself fit from the data — CPW's own
// Texel's Tuning Method page describes fitting K as a first, separate
// step before tuning the actual eval parameters; this module starts
// from the same commonly-used fixed value other from-scratch tuning
// write-ups typically start from instead, and fitting K properly is
// left as later refinement, not attempted this session.

#include <cstddef>
#include <cstdint>
#include <array>
#include <utility>
#include <vector>

#include "eval/king_safety.h"
#include "eval/mobility.h"
#include "eval/pawns.h"
#include "eval/piece_bonuses.h"
#include "eval/psqt.h"
#include "eval/space.h"
#include "eval/threats.h"
#include "tuner/selfplay.h"

namespace nightwing::tuner {

/// One entry in an enumerable parameter list — a human-readable name
/// paired with EITHER a plain scalar member-pointer (`member`, for a
/// `double Weights::*` field like MaterialWeights' own 10) OR an
/// indexed array member-pointer (`array_member` + `index`, for a
/// `std::array<double,64> Weights::*` field like PsqtWeights' own 12)
/// — so compute_gradient()/tune() (tune.cpp) can read and perturb every
/// field generically, in a loop, through get()/set() below, regardless
/// of which of the two shapes a given `Weights` type's fields happen to
/// be. Originally just `MaterialParameterRef` (this struct's own prior,
/// material-only version, ROADMAP.md Tier 0 Step 1-and-earlier), now
/// generalized as `ParameterRef<Weights>` — a template rather than a
/// second, PSQT-specific struct — per Tier 0 Step 3 (docs/DECISIONS.md,
/// this entry's own date): kMaterialParameters and kPsqtParameters
/// below are both `std::array<ParameterRef<...>, N>` instantiated over
/// their own `Weights` type, sharing one generic get()/set()
/// implementation and one generic tune()/compute_gradient() consumer
/// (tune.cpp), rather than parallel material-specific and PSQT-specific
/// code paths.
///
/// Precondition: exactly one of `member`/`array_member` is non-null for
/// any given entry — `get()`/`set()` below branch on `array_member`
/// being non-null, so a (never intentionally constructed) entry with
/// BOTH non-null would silently ignore `member` entirely, and an entry
/// with NEITHER set would dereference a null member pointer. Every
/// entry in kMaterialParameters/kPsqtParameters below satisfies this by
/// construction (kMaterialParameters sets only `member`; kPsqtParameters'
/// own generator, further down this file, sets only `array_member`+
/// `index`), so this is a structural invariant of how those two tables
/// are BUILT, not something a caller needs to check per lookup.
///
/// Field order is deliberate: `name`, `member`, `anchored` are first,
/// in that exact order, matching this struct's own pre-generalization
/// shape exactly — kMaterialParameters' existing 3-and-2-positional-
/// argument brace-init entries below (`{"pawn_mg", &..., true}`,
/// `{"knight_mg", &...}`) and existing tests (tests/tune_tests.cpp's
/// own direct `.member`/positional-init usage) both keep compiling
/// completely unchanged this way — the two new fields (`array_member`,
/// `index`) are appended at the end specifically so nothing already
/// relying on this struct's original 3-field positional shape needed
/// to be touched by this generalization.
///
/// `anchored`: if true, tune() (tune.cpp) never estimates a gradient
/// for or updates this field — it stays exactly equal to whatever
/// `initial_weights` passed it, for the entire run. See kMaterialParameters'
/// own comment below for why pawn_mg/pawn_eg specifically are marked
/// this way; kPsqtParameters' own comment below has this session's
/// decision on why no PSQT parameter is anchored (yet).
template <typename Weights>
struct ParameterRef {
    const char* name;
    double Weights::* member = nullptr;
    bool anchored = false;
    std::array<double, 64> Weights::* array_member = nullptr;
    int index = 0;

    // GCC -O3 -Warray-bounds false positive, confirmed via direct
    // investigation (docs/DECISIONS.md, this entry's own dated account):
    // when get()/set() are inlined into a caller holding a `Weights`
    // instance smaller than `std::array<double,64>` (e.g. MaterialWeights,
    // 80 bytes, vs. the 512-byte array a `std::array<double,64>
    // Weights::*` indexed access implies), GCC's array-bounds analysis
    // warns about the `array_member`-indexed branch as if it could be
    // taken with that smaller object -- even though `array_member` is
    // PROVABLY nullptr for every ParameterRef<MaterialWeights> entry
    // that exists (kMaterialParameters' own construction, this file,
    // never sets it), so that branch is genuinely unreachable there, not
    // merely believed to be. Confirmed as a pure false positive, not a
    // real bug, three ways: (1) rewriting the ternary below as an
    // explicit if/else -- a common fix for this exact GCC false-positive
    // class -- did NOT silence it, meaning it's tied to the pointer-to-
    // member field itself, not the branch's surface shape; (2) a full
    // Debug/ASan+UBSan build and test run (which this warning does NOT
    // appear in at all -- ASan/UBSan builds use -O0, and this is an
    // -O3-only heuristic) found zero memory-safety issues anywhere in
    // this code; (3) every one of kMaterialParameters'/kPsqtParameters'
    // own entries was hand-verified to set exactly one of
    // `member`/`array_member`, matching this struct's own documented
    // precondition above. Suppressed locally, narrowly (this class's own
    // member functions only, not this file's other code), rather than
    // restructured further or suppressed project-wide, since no
    // restructuring attempted actually resolved it and a narrow,
    // well-justified suppression is preferable to leaving a real build
    // warning unresolved or disabling this diagnostic more broadly than
    // this one confirmed false positive needs.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
#endif

    /// Reads this parameter's current value out of `w` — `w.*array_member
    /// [index]` if this is an indexed-array entry, `w.*member` otherwise.
    [[nodiscard]] double get(const Weights& w) const noexcept {
        return array_member != nullptr ? (w.*array_member)[static_cast<std::size_t>(index)] : w.*member;
    }

    /// Writes `value` into this parameter's field in `w` — the exact
    /// inverse of get() above, same branch condition.
    void set(Weights& w, double value) const noexcept {
        if (array_member != nullptr) {
            (w.*array_member)[static_cast<std::size_t>(index)] = value;
        } else {
            w.*member = value;
        }
    }

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
};

/// Backward-compatible name for `ParameterRef<eval::MaterialWeights>` —
/// this struct's own pre-generalization name (Tier 0 Step 1-and-earlier),
/// kept as an alias rather than renamed at every existing call site
/// (tune.cpp, tests/tune_tests.cpp) purely to minimize this session's
/// own diff; a future session has no obligation to keep this alias if
/// it ever becomes confusing to have two names for the same type.
using MaterialParameterRef = ParameterRef<eval::MaterialWeights>;

/// `ParameterRef<eval::PsqtWeights>` — the PSQT-side counterpart to
/// MaterialParameterRef above, introduced this session (Tier 0 Step 3)
/// alongside kPsqtParameters below.
using PsqtParameterRef = ParameterRef<eval::PsqtWeights>;

/// Every MaterialWeights field, in declaration order — see
/// MaterialParameterRef's own comment above. pawn_mg/pawn_eg are
/// `anchored = true`: Texel's Tuning Method (this file's own header
/// comment) fits a weight vector against sigmoid(eval / sigmoid_scale)
/// predictions, and since sigmoid_scale is a FIXED constant here, not
/// itself fit from the data, the loss surface has a genuine flat
/// direction along "scale every material weight down/up together" —
/// scaling the whole vector barely changes any prediction as long as
/// sigmoid_scale doesn't move to compensate, so gradient descent can
/// drift the entire vector toward zero (or away from it) without
/// actually improving the fit to real relative piece values. This was
/// observed directly, not just theorized: a 2026-08-31 production run
/// (5000 self-play games, 200 iterations) came back with pawn_mg fallen
/// to ~21% of its starting value while every other piece fell only
/// 10-20%, and the resulting weights scored no better in a 400-game
/// match against the untuned defaults (docs/DECISIONS.md, this entry's
/// own dated decision) — the textbook signature of this exact
/// degeneracy, not a genuine finding about pawns being overvalued.
/// Fixing pawn_mg/pawn_eg removes that flat direction entirely: every
/// other weight is now implicitly expressed AS a multiple of the pawn,
/// which is both the standard convention (piece values are
/// conventionally quoted "in pawns") and, more importantly here, a
/// hard anchor the optimizer can't drift. This is a cheap, standard fix
/// for this well-known issue — the alternative (also fitting
/// sigmoid_scale, CPW's own two-step recipe: fit K first, then the
/// weights) is a reasonable future refinement but a strictly larger
/// change than this session's scope called for.
inline constexpr std::array<MaterialParameterRef, 10> kMaterialParameters = {{
    {"pawn_mg", &eval::MaterialWeights::pawn_mg, /*anchored=*/true},
    {"pawn_eg", &eval::MaterialWeights::pawn_eg, /*anchored=*/true},
    {"knight_mg", &eval::MaterialWeights::knight_mg},
    {"knight_eg", &eval::MaterialWeights::knight_eg},
    {"bishop_mg", &eval::MaterialWeights::bishop_mg},
    {"bishop_eg", &eval::MaterialWeights::bishop_eg},
    {"rook_mg", &eval::MaterialWeights::rook_mg},
    {"rook_eg", &eval::MaterialWeights::rook_eg},
    {"queen_mg", &eval::MaterialWeights::queen_mg},
    {"queen_eg", &eval::MaterialWeights::queen_eg},
}};

namespace detail {

// MSVC-only parsing issue, confirmed via GitHub Actions CI (Windows
// Debug/Release, 2026-09-15, both failing identically): the pointer-
// to-member-array type below (`std::array<double,64> eval::PsqtWeights
// ::*`), when written directly inline as a nested `std::pair<...>`
// template argument the way kPsqtFields originally declared it, fails
// to parse under MSVC's cl.exe -- "error C3083: 'nightwing': the
// symbol to the left of a '::' must be a type", cascading into ~10
// follow-on parse errors on the same declaration -- even though the
// exact same declaration compiled cleanly under GCC 13.3.0 (this
// session's own earlier sandbox verification) and under GCC/Clang on
// the CI's own Linux/macOS runners (all 4 of those jobs passed
// completely, same CI run, docs/SESSIONS.md's own dated entry). This
// is a known class of MSVC limitation: a pointer-to-member type whose
// pointee is itself a template instantiation (`std::array<double,64>`
// here), written inline nested inside ANOTHER template's argument
// list, confuses MSVC's parser into not recognizing the pointee type's
// namespace-qualified owning class (`eval::PsqtWeights`) as a type at
// all. Naming the pointer-to-member type on its OWN line first, as a
// plain type alias, then using that alias (not the inline expression)
// as the nested template argument, is the standard, portable
// workaround -- confirmed fixed against the same MSVC toolchain via a
// follow-up CI run (docs/DECISIONS.md, this entry's own dated
// decision) -- and, independent of the MSVC issue, arguably clearer to
// read regardless.
using PsqtArrayMemberPtr = std::array<double, 64> eval::PsqtWeights::*;

/// One PsqtWeights array field's name paired with its member pointer —
/// the 12 entries kPsqtParameters' own generator (below) expands into
/// 64 indexed ParameterRef entries apiece (12 * 64 = 768 total). Kept
/// as its own small private (detail-namespace) table, separate from
/// kPsqtParameters itself, purely so the 12-vs-768 distinction is
/// visible in the source rather than requiring a reader to count array
/// literal entries.
inline constexpr std::array<std::pair<const char*, PsqtArrayMemberPtr>, 12> kPsqtFields = {{
        {"pawn_mg", &eval::PsqtWeights::pawn_mg},
        {"pawn_eg", &eval::PsqtWeights::pawn_eg},
        {"knight_mg", &eval::PsqtWeights::knight_mg},
        {"knight_eg", &eval::PsqtWeights::knight_eg},
        {"bishop_mg", &eval::PsqtWeights::bishop_mg},
        {"bishop_eg", &eval::PsqtWeights::bishop_eg},
        {"rook_mg", &eval::PsqtWeights::rook_mg},
        {"rook_eg", &eval::PsqtWeights::rook_eg},
        {"queen_mg", &eval::PsqtWeights::queen_mg},
        {"queen_eg", &eval::PsqtWeights::queen_eg},
        {"king_mg", &eval::PsqtWeights::king_mg},
        {"king_eg", &eval::PsqtWeights::king_eg},
    }};

/// Expands kPsqtFields' 12 array-field descriptors into the full
/// 768-entry kPsqtParameters table below (one PsqtParameterRef per
/// piece/phase/square) — a `constexpr` loop rather than 768 hand-typed
/// initializer lines, both because typing 768 lines by hand invites
/// transcription errors this table's own entries have no independent
/// source to cross-check against (unlike psqt.cpp's own table VALUES,
/// which were cross-checked against two published transcriptions -- see
/// psqt.cpp's header comment), and because the whole point of
/// generalizing ParameterRef this session was to make exactly this kind
/// of enumeration mechanical rather than manual.
[[nodiscard]] constexpr std::array<PsqtParameterRef, 768> make_psqt_parameters() noexcept {
    std::array<PsqtParameterRef, 768> result{};
    std::size_t out = 0;
    for (const auto& field : kPsqtFields) {
        for (int sq = 0; sq < 64; ++sq) {
            result[out] = PsqtParameterRef{.name = field.first, .array_member = field.second,
                                            .index = sq};
            ++out;
        }
    }
    return result;
}

} // namespace detail

/// Every PsqtWeights array field, every square, in kPsqtFields' own
/// declaration order (pawn_mg[0..63], pawn_eg[0..63], ..., king_eg
/// [0..63]) — the PSQT-side counterpart to kMaterialParameters above,
/// introduced this session (Tier 0 Step 3, docs/DECISIONS.md, this
/// entry's own date) specifically so a future PSQT-aware tune() call
/// can enumerate every PSQT cell the same uniform, loop-driven way
/// tune()/compute_gradient() (tune.cpp) already enumerate
/// kMaterialParameters' 10 scalars, once Tier 0 Step 4 (wiring
/// PsqtWeights through compute_loss()/eval::evaluate()'s own nullable-
/// override convention, ROADMAP.md) makes a PSQT-aware compute_loss()
/// actually possible to call.
///
/// NOT YET CONSUMED by tune()/compute_loss() below, which as of this
/// session still operate on eval::MaterialWeights specifically, not a
/// `Weights`-templated Weights parameter — this table exists and is
/// independently correct/tested (tests/tune_tests.cpp) ahead of that
/// wiring, not as a half-finished dependency of it. Every PSQT
/// parameter here has `anchored = false` (the field's own default):
/// unlike kMaterialParameters' pawn_mg/pawn_eg, PSQT terms don't share
/// material's specific flat-scaling-direction degeneracy (docs/
/// DECISIONS.md, kMaterialParameters' own comment above) -- ADDING a
/// per-square PSQT bonus doesn't multiplicatively rescale every other
/// term the way MULTIPLYING every material weight together does, so
/// there is no known equivalent degenerate direction here to anchor
/// against yet. A real production PSQT tuning run (once Steps 4-6 land)
/// may surface a different, PSQT-specific degeneracy worth anchoring
/// against -- revisit this decision then, against real data, rather
/// than guessing an anchor now the same way kMaterialParameters' own
/// comment above describes an untested learning_rate=1.0 guess having
/// gone wrong for a different parameter.
inline constexpr std::array<PsqtParameterRef, 768> kPsqtParameters = detail::make_psqt_parameters();

/// `ParameterRef<eval::MobilityWeights>` — the mobility-side counterpart
/// to MaterialParameterRef/PsqtParameterRef above, introduced this
/// session (ROADMAP.md Tier 0's "PSQT and beyond" item, the first
/// "beyond" term) alongside kMobilityParameters below.
using MobilityParameterRef = ParameterRef<eval::MobilityWeights>;

/// Every MobilityWeights field, in declaration order — see
/// MobilityParameterRef's own comment above. All 8 are `anchored =
/// false` (the field's own default), the same call kPsqtParameters made
/// for the identical reason (that struct's own comment above): mobility
/// is an ADDITIVE per-square-attacked bonus, exactly like PSQT's
/// additive per-square bonus, so it doesn't share material's specific
/// MULTIPLICATIVE flat-scaling degeneracy (kMaterialParameters' own
/// comment above has the full account of that degeneracy and why pawn_mg/
/// pawn_eg are anchored against it) — there is no known equivalent
/// degenerate direction here to anchor against yet either, same caveat
/// kPsqtParameters' own comment states: a real production tuning run
/// including this table may surface a different, mobility-specific
/// degeneracy worth anchoring against later, revisited then against
/// real data rather than guessed now.
inline constexpr std::array<MobilityParameterRef, 8> kMobilityParameters = {{
    {"knight_mg", &eval::MobilityWeights::knight_mg},
    {"knight_eg", &eval::MobilityWeights::knight_eg},
    {"bishop_mg", &eval::MobilityWeights::bishop_mg},
    {"bishop_eg", &eval::MobilityWeights::bishop_eg},
    {"rook_mg", &eval::MobilityWeights::rook_mg},
    {"rook_eg", &eval::MobilityWeights::rook_eg},
    {"queen_mg", &eval::MobilityWeights::queen_mg},
    {"queen_eg", &eval::MobilityWeights::queen_eg},
}};

/// `ParameterRef<eval::SpaceWeights>` — the space-side counterpart to
/// MaterialParameterRef/PsqtParameterRef/MobilityParameterRef above,
/// introduced this session (ROADMAP.md Tier 0's "PSQT and beyond" item,
/// Step 8, the second "beyond" term after mobility) alongside
/// kSpaceParameters below.
using SpaceParameterRef = ParameterRef<eval::SpaceWeights>;

/// Every SpaceWeights field, in declaration order — see
/// SpaceParameterRef's own comment above. Only 2 entries (mg/eg of the
/// single kSpaceSquareBonus constant) — the smallest of the four
/// parameter tables so far, since space.h has no per-piece-type or
/// per-square dimension at all, unlike mobility's 4 piece types or
/// PSQT's 64 squares. Both `anchored = false` (the field's own
/// default), the same call kPsqtParameters/kMobilityParameters already
/// made for the identical reason (those tables' own comments above):
/// space is an ADDITIVE per-safe-square bonus, exactly like PSQT's and
/// mobility's own additive per-square bonuses, so it doesn't share
/// material's specific MULTIPLICATIVE flat-scaling degeneracy
/// (kMaterialParameters' own comment above has the full account) —
/// there is no known equivalent degenerate direction here to anchor
/// against yet either, same caveat kPsqtParameters'/
/// kMobilityParameters' own comments state: a real production tuning
/// run including this table may surface a different, space-specific
/// degeneracy worth anchoring against later, revisited then against
/// real data rather than guessed now.
inline constexpr std::array<SpaceParameterRef, 2> kSpaceParameters = {{
    {"square_mg", &eval::SpaceWeights::square_mg},
    {"square_eg", &eval::SpaceWeights::square_eg},
}};

/// `ParameterRef<eval::ThreatsWeights>` — the threats-side counterpart
/// to MaterialParameterRef/PsqtParameterRef/MobilityParameterRef/
/// SpaceParameterRef above, introduced this session (ROADMAP.md Tier
/// 0's "PSQT and beyond" item, Step 8b, the third "beyond" term)
/// alongside kThreatsParameters below.
using ThreatsParameterRef = ParameterRef<eval::ThreatsWeights>;

/// Every ThreatsWeights field, in declaration order — see
/// ThreatsParameterRef's own comment above. 24 entries (12
/// kXxxYyyPenalty constants x mg/eg each) — the same plain-scalar shape
/// kMaterialParameters/kMobilityParameters already have (no per-square
/// or other indexed dimension), just more fields than either, since
/// threats.h has 3 penalty categories x 4 piece types rather than
/// mobility's 1 bonus x 4 piece types or space's single constant. All
/// 24 `anchored = false` (the field's own default), the same call
/// kPsqtParameters/kMobilityParameters/kSpaceParameters already made
/// for the identical reason (those tables' own comments above): every
/// threats penalty is an ADDITIVE per-piece term, exactly like PSQT's/
/// mobility's/space's own additive terms, so it doesn't share
/// material's specific MULTIPLICATIVE flat-scaling degeneracy
/// (kMaterialParameters' own comment above has the full account) —
/// there is no known equivalent degenerate direction here to anchor
/// against yet either, same caveat every sibling table's own comment
/// states: a real production tuning run including this table may
/// surface a different, threats-specific degeneracy worth anchoring
/// against later, revisited then against real data rather than guessed
/// now.
inline constexpr std::array<ThreatsParameterRef, 24> kThreatsParameters = {{
    {"knight_pawn_mg", &eval::ThreatsWeights::knight_pawn_mg},
    {"knight_pawn_eg", &eval::ThreatsWeights::knight_pawn_eg},
    {"bishop_pawn_mg", &eval::ThreatsWeights::bishop_pawn_mg},
    {"bishop_pawn_eg", &eval::ThreatsWeights::bishop_pawn_eg},
    {"rook_pawn_mg", &eval::ThreatsWeights::rook_pawn_mg},
    {"rook_pawn_eg", &eval::ThreatsWeights::rook_pawn_eg},
    {"queen_pawn_mg", &eval::ThreatsWeights::queen_pawn_mg},
    {"queen_pawn_eg", &eval::ThreatsWeights::queen_pawn_eg},

    {"knight_hanging_mg", &eval::ThreatsWeights::knight_hanging_mg},
    {"knight_hanging_eg", &eval::ThreatsWeights::knight_hanging_eg},
    {"bishop_hanging_mg", &eval::ThreatsWeights::bishop_hanging_mg},
    {"bishop_hanging_eg", &eval::ThreatsWeights::bishop_hanging_eg},
    {"rook_hanging_mg", &eval::ThreatsWeights::rook_hanging_mg},
    {"rook_hanging_eg", &eval::ThreatsWeights::rook_hanging_eg},
    {"queen_hanging_mg", &eval::ThreatsWeights::queen_hanging_mg},
    {"queen_hanging_eg", &eval::ThreatsWeights::queen_hanging_eg},

    {"knight_overloaded_mg", &eval::ThreatsWeights::knight_overloaded_mg},
    {"knight_overloaded_eg", &eval::ThreatsWeights::knight_overloaded_eg},
    {"bishop_overloaded_mg", &eval::ThreatsWeights::bishop_overloaded_mg},
    {"bishop_overloaded_eg", &eval::ThreatsWeights::bishop_overloaded_eg},
    {"rook_overloaded_mg", &eval::ThreatsWeights::rook_overloaded_mg},
    {"rook_overloaded_eg", &eval::ThreatsWeights::rook_overloaded_eg},
    {"queen_overloaded_mg", &eval::ThreatsWeights::queen_overloaded_mg},
    {"queen_overloaded_eg", &eval::ThreatsWeights::queen_overloaded_eg},
}};

/// `ParameterRef<eval::KingSafetyWeights>` — the king-safety-side
/// counterpart to MaterialParameterRef/PsqtParameterRef/
/// MobilityParameterRef/SpaceParameterRef/ThreatsParameterRef above,
/// introduced this session (ROADMAP.md Tier 0's "PSQT and beyond" item,
/// Step 8b, the fourth "beyond" term) alongside kKingSafetyParameters
/// below.
using KingSafetyParameterRef = ParameterRef<eval::KingSafetyWeights>;

/// Every KingSafetyWeights field, in declaration order — see
/// KingSafetyParameterRef's own comment above. 22 entries: 5 plain
/// Score constants x mg/eg (10 entries: shield, open_file,
/// semi_open_file, attack_unit, back_rank) plus 6 individually-named
/// pawn-storm rank fields x mg/eg (12 entries: ranks 1 through 6 —
/// KingSafetyWeights' own doc comment, eval/king_safety.h, has the full
/// account of why kPawnStormPenalty's 8-entry array is flattened into 6
/// named scalar fields here rather than represented via this same
/// `ParameterRef::array_member` mechanism kPsqtParameters uses below —
/// in short, `array_member`'s type is hardcoded to
/// `std::array<double, 64>` specifically for PSQT's own 64-square case,
/// and generalizing it just for this one much-smaller 8-entry table
/// wasn't judged worth the risk to PsqtWeights' own already-working
/// wiring). Every entry here sets only `member` — NONE set
/// `array_member` — unlike kPsqtParameters below, which sets only
/// `array_member`+`index`. All 22 `anchored = false` (the field's own
/// default), the same call every sibling table already made for the
/// identical reason (those tables' own comments above): every king-
/// safety term is an ADDITIVE per-condition bonus/penalty, exactly like
/// PSQT's/mobility's/space's/threats' own additive terms, so it doesn't
/// share material's specific MULTIPLICATIVE flat-scaling degeneracy
/// (kMaterialParameters' own comment above has the full account) —
/// there is no known equivalent degenerate direction here to anchor
/// against yet either, same caveat every sibling table's own comment
/// states.
inline constexpr std::array<KingSafetyParameterRef, 22> kKingSafetyParameters = {{
    {"shield_mg", &eval::KingSafetyWeights::shield_mg},
    {"shield_eg", &eval::KingSafetyWeights::shield_eg},

    {"open_file_mg", &eval::KingSafetyWeights::open_file_mg},
    {"open_file_eg", &eval::KingSafetyWeights::open_file_eg},
    {"semi_open_file_mg", &eval::KingSafetyWeights::semi_open_file_mg},
    {"semi_open_file_eg", &eval::KingSafetyWeights::semi_open_file_eg},

    {"attack_unit_mg", &eval::KingSafetyWeights::attack_unit_mg},
    {"attack_unit_eg", &eval::KingSafetyWeights::attack_unit_eg},

    {"pawn_storm_rank1_mg", &eval::KingSafetyWeights::pawn_storm_rank1_mg},
    {"pawn_storm_rank1_eg", &eval::KingSafetyWeights::pawn_storm_rank1_eg},
    {"pawn_storm_rank2_mg", &eval::KingSafetyWeights::pawn_storm_rank2_mg},
    {"pawn_storm_rank2_eg", &eval::KingSafetyWeights::pawn_storm_rank2_eg},
    {"pawn_storm_rank3_mg", &eval::KingSafetyWeights::pawn_storm_rank3_mg},
    {"pawn_storm_rank3_eg", &eval::KingSafetyWeights::pawn_storm_rank3_eg},
    {"pawn_storm_rank4_mg", &eval::KingSafetyWeights::pawn_storm_rank4_mg},
    {"pawn_storm_rank4_eg", &eval::KingSafetyWeights::pawn_storm_rank4_eg},
    {"pawn_storm_rank5_mg", &eval::KingSafetyWeights::pawn_storm_rank5_mg},
    {"pawn_storm_rank5_eg", &eval::KingSafetyWeights::pawn_storm_rank5_eg},
    {"pawn_storm_rank6_mg", &eval::KingSafetyWeights::pawn_storm_rank6_mg},
    {"pawn_storm_rank6_eg", &eval::KingSafetyWeights::pawn_storm_rank6_eg},

    {"back_rank_mg", &eval::KingSafetyWeights::back_rank_mg},
    {"back_rank_eg", &eval::KingSafetyWeights::back_rank_eg},
}};

/// `ParameterRef<eval::PawnsWeights>` — the pawn-structure-side
/// counterpart to MaterialParameterRef/PsqtParameterRef/
/// MobilityParameterRef/SpaceParameterRef/ThreatsParameterRef/
/// KingSafetyParameterRef above, introduced this session (ROADMAP.md
/// Tier 0's "PSQT and beyond" item, Step 8b, the fifth and final
/// "beyond" term) alongside kPawnsParameters below.
using PawnsParameterRef = ParameterRef<eval::PawnsWeights>;

/// Every PawnsWeights field, in declaration order — see
/// PawnsParameterRef's own comment above. 47 entries: 4 plain Score
/// constants x mg/eg (8 entries: isolated, doubled, backward,
/// connected) plus FOUR separate 6-entry (ranks 1-6) flattened
/// relative-rank families x mg/eg (48... actually 4 x 12 = 48, wait: 4
/// families x 6 ranks x 2 (mg/eg) = 48 entries: passed,
/// connected_passed, outside_passed, candidate_passed) plus 1 plain
/// `outside_min_file_gap` scalar (not an mg/eg pair -- a single
/// threshold value) plus 1 plain Score constant x mg/eg (2 entries:
/// island) = 8 + 48 + 1 + 2 = 59 entries... see PawnsWeights' own doc
/// comment (eval/pawns.h) for the full array-flattening rationale
/// (identical to KingSafetyWeights' own kPawnStormPenalty treatment,
/// applied four times over here) and for why outside_min_file_gap is a
/// plain `double` field like every other despite not being a
/// centipawn value. All 59 `anchored = false` (the field's own
/// default), the same call every sibling table already made for the
/// identical reason (those tables' own comments above): every pawn-
/// structure term is an ADDITIVE per-pawn or per-side bonus/penalty,
/// exactly like PSQT's/mobility's/space's/threats'/king safety's own
/// additive terms, so it doesn't share material's specific
/// MULTIPLICATIVE flat-scaling degeneracy (kMaterialParameters' own
/// comment above has the full account) — there is no known equivalent
/// degenerate direction here to anchor against yet either, same caveat
/// every sibling table's own comment states. `outside_min_file_gap`
/// specifically also carries the caveat PawnsWeights' own doc comment
/// states: its true effect on the score is a discrete step function,
/// not a smooth linear one, so a naive numerical-gradient tuning pass
/// may treat it very differently from the other 58 entries here —
/// included in this table for completeness/uniformity regardless, not
/// because its gradient behavior has been separately validated.
inline constexpr std::array<PawnsParameterRef, 59> kPawnsParameters = {{
    {"isolated_mg", &eval::PawnsWeights::isolated_mg},
    {"isolated_eg", &eval::PawnsWeights::isolated_eg},
    {"doubled_mg", &eval::PawnsWeights::doubled_mg},
    {"doubled_eg", &eval::PawnsWeights::doubled_eg},
    {"backward_mg", &eval::PawnsWeights::backward_mg},
    {"backward_eg", &eval::PawnsWeights::backward_eg},
    {"connected_mg", &eval::PawnsWeights::connected_mg},
    {"connected_eg", &eval::PawnsWeights::connected_eg},

    {"passed_rank1_mg", &eval::PawnsWeights::passed_rank1_mg},
    {"passed_rank1_eg", &eval::PawnsWeights::passed_rank1_eg},
    {"passed_rank2_mg", &eval::PawnsWeights::passed_rank2_mg},
    {"passed_rank2_eg", &eval::PawnsWeights::passed_rank2_eg},
    {"passed_rank3_mg", &eval::PawnsWeights::passed_rank3_mg},
    {"passed_rank3_eg", &eval::PawnsWeights::passed_rank3_eg},
    {"passed_rank4_mg", &eval::PawnsWeights::passed_rank4_mg},
    {"passed_rank4_eg", &eval::PawnsWeights::passed_rank4_eg},
    {"passed_rank5_mg", &eval::PawnsWeights::passed_rank5_mg},
    {"passed_rank5_eg", &eval::PawnsWeights::passed_rank5_eg},
    {"passed_rank6_mg", &eval::PawnsWeights::passed_rank6_mg},
    {"passed_rank6_eg", &eval::PawnsWeights::passed_rank6_eg},

    {"connected_passed_rank1_mg", &eval::PawnsWeights::connected_passed_rank1_mg},
    {"connected_passed_rank1_eg", &eval::PawnsWeights::connected_passed_rank1_eg},
    {"connected_passed_rank2_mg", &eval::PawnsWeights::connected_passed_rank2_mg},
    {"connected_passed_rank2_eg", &eval::PawnsWeights::connected_passed_rank2_eg},
    {"connected_passed_rank3_mg", &eval::PawnsWeights::connected_passed_rank3_mg},
    {"connected_passed_rank3_eg", &eval::PawnsWeights::connected_passed_rank3_eg},
    {"connected_passed_rank4_mg", &eval::PawnsWeights::connected_passed_rank4_mg},
    {"connected_passed_rank4_eg", &eval::PawnsWeights::connected_passed_rank4_eg},
    {"connected_passed_rank5_mg", &eval::PawnsWeights::connected_passed_rank5_mg},
    {"connected_passed_rank5_eg", &eval::PawnsWeights::connected_passed_rank5_eg},
    {"connected_passed_rank6_mg", &eval::PawnsWeights::connected_passed_rank6_mg},
    {"connected_passed_rank6_eg", &eval::PawnsWeights::connected_passed_rank6_eg},

    {"outside_min_file_gap", &eval::PawnsWeights::outside_min_file_gap},

    {"outside_passed_rank1_mg", &eval::PawnsWeights::outside_passed_rank1_mg},
    {"outside_passed_rank1_eg", &eval::PawnsWeights::outside_passed_rank1_eg},
    {"outside_passed_rank2_mg", &eval::PawnsWeights::outside_passed_rank2_mg},
    {"outside_passed_rank2_eg", &eval::PawnsWeights::outside_passed_rank2_eg},
    {"outside_passed_rank3_mg", &eval::PawnsWeights::outside_passed_rank3_mg},
    {"outside_passed_rank3_eg", &eval::PawnsWeights::outside_passed_rank3_eg},
    {"outside_passed_rank4_mg", &eval::PawnsWeights::outside_passed_rank4_mg},
    {"outside_passed_rank4_eg", &eval::PawnsWeights::outside_passed_rank4_eg},
    {"outside_passed_rank5_mg", &eval::PawnsWeights::outside_passed_rank5_mg},
    {"outside_passed_rank5_eg", &eval::PawnsWeights::outside_passed_rank5_eg},
    {"outside_passed_rank6_mg", &eval::PawnsWeights::outside_passed_rank6_mg},
    {"outside_passed_rank6_eg", &eval::PawnsWeights::outside_passed_rank6_eg},

    {"candidate_passed_rank1_mg", &eval::PawnsWeights::candidate_passed_rank1_mg},
    {"candidate_passed_rank1_eg", &eval::PawnsWeights::candidate_passed_rank1_eg},
    {"candidate_passed_rank2_mg", &eval::PawnsWeights::candidate_passed_rank2_mg},
    {"candidate_passed_rank2_eg", &eval::PawnsWeights::candidate_passed_rank2_eg},
    {"candidate_passed_rank3_mg", &eval::PawnsWeights::candidate_passed_rank3_mg},
    {"candidate_passed_rank3_eg", &eval::PawnsWeights::candidate_passed_rank3_eg},
    {"candidate_passed_rank4_mg", &eval::PawnsWeights::candidate_passed_rank4_mg},
    {"candidate_passed_rank4_eg", &eval::PawnsWeights::candidate_passed_rank4_eg},
    {"candidate_passed_rank5_mg", &eval::PawnsWeights::candidate_passed_rank5_mg},
    {"candidate_passed_rank5_eg", &eval::PawnsWeights::candidate_passed_rank5_eg},
    {"candidate_passed_rank6_mg", &eval::PawnsWeights::candidate_passed_rank6_mg},
    {"candidate_passed_rank6_eg", &eval::PawnsWeights::candidate_passed_rank6_eg},

    {"island_mg", &eval::PawnsWeights::island_mg},
    {"island_eg", &eval::PawnsWeights::island_eg},
}};

/// `ParameterRef<eval::PieceBonusWeights>` -- the piece-bonus counterpart
/// to the per-term ParameterRef aliases above, introduced with the SPSA
/// piece-bonus leg (DECISIONS.md 2026-11-03 (7)).
using PieceBonusParameterRef = ParameterRef<eval::PieceBonusWeights>;

/// Every PieceBonusWeights field, in declaration order: bishop pair, rook
/// on an open file, rook on a semi-open file, rook on the 7th rank, each
/// as an mg/eg pair (8 entries). All are `anchored = false`: the bonuses
/// are additive features, so they share none of material's multiplicative
/// flat-scaling degeneracy. Not used by the Texel tuner (the Texel route
/// cannot separate these terms from material, DECISIONS.md 2026-11-03
/// (6)); it exists for SPSA with game results as the signal.
inline constexpr std::array<PieceBonusParameterRef, 8> kPieceBonusParameters = {{
    {"bishop_pair_mg", &eval::PieceBonusWeights::bishop_pair_mg},
    {"bishop_pair_eg", &eval::PieceBonusWeights::bishop_pair_eg},
    {"rook_open_file_mg", &eval::PieceBonusWeights::rook_open_file_mg},
    {"rook_open_file_eg", &eval::PieceBonusWeights::rook_open_file_eg},
    {"rook_semi_open_file_mg", &eval::PieceBonusWeights::rook_semi_open_file_mg},
    {"rook_semi_open_file_eg", &eval::PieceBonusWeights::rook_semi_open_file_eg},
    {"rook_on_seventh_mg", &eval::PieceBonusWeights::rook_on_seventh_mg},
    {"rook_on_seventh_eg", &eval::PieceBonusWeights::rook_on_seventh_eg},
}};

/// Tunable knobs for the tuning run itself (distinct from
/// eval::MaterialWeights, the values BEING tuned).
struct TuneConfig {
    /// Number of gradient-descent steps to run. Each step costs
    /// `2 * kMaterialParameters.size() + 1` full passes over the
    /// training set (two for every parameter's finite-difference probe,
    /// plus one to record that step's resulting loss) — see tune.cpp's
    /// own comment at the loop for why full-batch (not
    /// mini-batch/stochastic) gradient descent was judged acceptable at
    /// this parameter count.
    int iterations = 100;

    /// Step size: each parameter moves `-learning_rate * gradient`
    /// every iteration. Empirically chosen (not a priori guessed) against
    /// this exact loss formulation (this file's own header comment): a
    /// sigmoid(eval / sigmoid_scale) squared-error loss produces
    /// inherently SMALL-magnitude gradients with respect to a weight
    /// measured in centipawn-like units — sigmoid's own slope is at
    /// most 0.25, scaled down again by the 1/sigmoid_scale (1/400)
    /// chain-rule factor from evaluate()'s own centipawn scale, so a
    /// one-centipawn change in a weight typically moves the loss by
    /// only on the order of 1e-4 to 1e-3. A learning rate near 1.0 (a
    /// plausible-LOOKING but untested first guess) was tried during this
    /// module's own development and left every material weight
    /// essentially frozen — the accumulated per-iteration step was too
    /// small to ever cross the integer rounding boundary
    /// `finite_diff_epsilon`'s own doc comment describes, so the loss
    /// never visibly changed even though gradient descent was, in a
    /// literal sense, "working." 20000 was chosen after directly
    /// measuring this scenario (a hand-built imbalanced test position,
    /// tests/tune_tests.cpp) at several candidate values: it produces
    /// steady, strictly monotonic loss reduction with no oscillation
    /// even after dozens of iterations, while smaller values (100–5000)
    /// made comparatively little progress in a realistic iteration
    /// budget. Still just a reasonable starting point for THIS small
    /// scale of test/development data, the same caveat as this file's
    /// own note on `iterations` — the actual production tuning pass
    /// (ROADMAP.md's next item) should re-check this against its own,
    /// much larger, real corpus.
    double learning_rate = 20000.0;

    /// Finite-difference perturbation size, in the same centipawn-like
    /// units as a MaterialWeights field. MUST be >= 1.0: material_value()
    /// (eval/psqt.h) rounds every MaterialWeights field to the nearest
    /// int (round_to_int()) before it ever reaches evaluate()'s actual
    /// scoring — a perturbation smaller than 1.0 can round back to the
    /// SAME int on both the +epsilon and -epsilon probe, which would
    /// silently estimate a zero gradient for that parameter even though
    /// its true (unrounded) slope isn't zero. 1.0 (the default) is the
    /// smallest value guaranteed to always cross an integer boundary in
    /// both directions.
    double finite_diff_epsilon = 1.0;

    /// Texel's Tuning Method's "K" constant, expressed as a divisor
    /// (`eval / sigmoid_scale`) rather than a multiplier, so its default
    /// (400.0) reads directly as "400 centipawns" — see this file's own
    /// header comment on why this is a fixed default, not fit from data,
    /// in this first version.
    double sigmoid_scale = 400.0;

    /// L2 regularization strength (ROADMAP.md Tier 0 Step 5): adds
    /// `l2_lambda * sum(param^2)`, over every NON-ANCHORED parameter
    /// currently being tuned, to the objective tune() descends —
    /// discouraging any single parameter from drifting to an extreme
    /// magnitude purely because the (comparatively small, 10-scalar)
    /// training set doesn't constrain it well, a real risk once a tuning
    /// run's parameter count grows toward PSQT's up-to-768 (kPsqtParameters
    /// below) and a fixed corpus has to constrain far more freedom.
    /// Defaults to 0.0 (no regularization at all) — every existing
    /// material-only tuning run/test is unaffected byte-for-byte, since
    /// the penalty and its gradient contribution (tune.cpp) are both
    /// exactly zero whenever this is zero. Anchored parameters (pawn_mg/
    /// pawn_eg) are excluded from the penalty regardless of this value —
    /// tune() never moves them, so penalizing their fixed magnitude
    /// would only distort the reported loss, not the actual descent.
    ///
    /// STABILITY WARNING, confirmed by direct testing (docs/DECISIONS.md,
    /// this comment's own dated entry), not just derived on paper: this
    /// field interacts multiplicatively with `learning_rate` above, NOT
    /// additively — each iteration's own update from the L2 term alone
    /// multiplies a parameter by `(1 - 2 * learning_rate * l2_lambda)`,
    /// so once `2 * learning_rate * l2_lambda >= 1.0`, that multiplier's
    /// own magnitude is >= 1, and every non-anchored parameter diverges
    /// GEOMETRICALLY, iteration over iteration, regardless of how well
    /// (or poorly) the MSE term's own gradient is behaving. Concretely,
    /// at this field's own default `learning_rate` (20000.0), an
    /// `l2_lambda` as small-looking as 0.001 is already 20x past that
    /// threshold — confirmed to blow up material weights from O(100) to
    /// O(10^19) within 5 iterations in direct testing. See
    /// `l2_update_is_stable()` below, which every caller of `tune()`/
    /// `tune_psqt()` supplying a non-default `l2_lambda` should check
    /// before committing to a real run, and which `tune_main.cpp` (the
    /// CLI) does check, printing a warning (not refusing to run — a
    /// caller may have their own reasons, e.g. deliberately probing this
    /// exact boundary) whenever it doesn't hold.
    ///
    /// DOES NOT FIX A SIGN-FLIPPED PARAMETER, only bounds its magnitude
    /// — confirmed by direct measurement (ROADMAP.md "Investigate
    /// regularization / per-term learning rates for the sign-flip
    /// instability," closed this session; full sweep in docs/
    /// DECISIONS.md). A parameter that finite-difference gradient
    /// descent converges to with the "wrong" sign (docs/DECISIONS.md,
    /// 2026-09-22 — a real, if unwelcome, local optimum from
    /// `tune_term()`'s own single-term-isolation design, not noise)
    /// stays that sign at every `l2_lambda` tested up to
    /// `l2_update_is_stable()`'s own ceiling — regularization shrinks
    /// it toward zero, it does not relocate it to a different, correct
    /// optimum. See `kRecommendedTermL2Lambda` below for a concrete,
    /// stable, magnitude-bounding (not sign-correcting) value for the
    /// five tune_mobility()/tune_space()/tune_threats()/
    /// tune_king_safety()/tune_pawns() term modes specifically.
    double l2_lambda = 0.0;

    /// Sign constraint (ROADMAP.md "Restricted nonlinear feature
    /// interactions" prerequisite, Session 209): when true, `tune_term()`
    /// (and so `tune_mobility()`/`tune_space()`/`tune_threats()`/
    /// `tune_king_safety()`/`tune_pawns()`) projects every parameter back
    /// onto the side of zero its STARTING value was on after each
    /// gradient step -- a parameter that starts positive is floored at 0,
    /// one that starts negative is capped at 0, one that starts at
    /// exactly 0 is left unconstrained (no sign to preserve). This is
    /// plain projected gradient descent onto a per-parameter half-line,
    /// not a penalty, so it never distorts the reported loss and never
    /// affects an unconstrained parameter. It exists because the
    /// Session 198/199 interaction candidate's Texel fit returned a
    /// wrong-signed, implausibly large endgame weight and L2 alone
    /// cannot fix a sign (see `l2_lambda` above): the compiled-in
    /// starting constants encode the theoretically expected sign, and
    /// this lets a fit refine the MAGNITUDE only. Defaults to false, so
    /// every existing run/test is unaffected byte-for-byte. NOT consulted
    /// by `tune()` (material) or `tune_psqt()`, which keep their own
    /// documented behavior.
    bool keep_initial_sign = false;
};

/// Returns whether `learning_rate`/`l2_lambda` together keep the L2
/// term's own per-iteration parameter update (`param -= learning_rate *
/// 2 * l2_lambda * param`, i.e. `param *= (1 - 2*learning_rate*
/// l2_lambda)`) from diverging geometrically — see `TuneConfig::
/// l2_lambda`'s own doc comment above for the full derivation and a
/// concrete example of exactly how badly it diverges once this doesn't
/// hold. Always true when `l2_lambda == 0.0` (the multiplier is exactly
/// 1, i.e. no change at all from this term), regardless of
/// `learning_rate`. This checks ONLY the L2 term's own contribution in
/// isolation — it says nothing about whether the MSE term's own
/// (separately-estimated) gradient is well-scaled for a given
/// `learning_rate`, which is a different, longer-standing tuning
/// concern this function doesn't attempt to detect.
[[nodiscard]] constexpr bool l2_update_is_stable(double learning_rate,
                                                   double l2_lambda) noexcept {
    return l2_lambda == 0.0 || (2.0 * learning_rate * l2_lambda) < 1.0;
}

/// A conservative, empirically-checked `l2_lambda` for the five
/// tune_mobility()/tune_space()/tune_threats()/tune_king_safety()/
/// tune_pawns() term modes specifically (ROADMAP.md "Investigate
/// regularization / per-term learning rates for the sign-flip
/// instability", filed Session 122, closed this session) — NOT the
/// default `TuneConfig::l2_lambda` (still 0.0, unchanged, so every
/// pre-existing tune()/tune_psqt()/tune_term() call and test keeps its
/// exact prior behavior), a value a CALLER of one of the five term
/// functions may opt into.
///
/// WHAT THIS DOES AND DOES NOT FIX, confirmed by direct measurement
/// against a real 6015-position self-play corpus (docs/DECISIONS.md,
/// this constant's own dated entry, has the full swept table): the
/// sign flips docs/DECISIONS.md's 2026-09-22 entry found in mobility/
/// space/king-safety's weaker sub-terms are a genuine converged local
/// optimum from tune_term()'s own single-term-isolation design (every
/// OTHER eval term frozen at its current default while this one moves)
/// — NOT a step-size or magnitude artifact. Sweeping `l2_lambda` from
/// 0.0 up to just under the `l2_update_is_stable()` ceiling at this
/// file's own default `learning_rate` (20000.0) shrinks every flipped
/// parameter's magnitude monotonically toward zero (e.g. mobility's
/// own `knight_mg`: -21.1 at l2=0 -> -8.5 at 5e-6 -> -5.4 at 1e-5 ->
/// -3.1 at 2e-5) but never crosses back to the expected sign at any
/// value that stays stable — regularization pulls a spurious optimum
/// TOWARD the starting point, it does not relocate it to a different,
/// correct one. A separate sweep of `learning_rate` alone (2000/5000/
/// 20000, l2=0, fixed iteration count) confirmed the same thing a
/// different way: every rate converges the same sign, just at
/// different speeds (mobility's `bishop_eg`: -5.5 at lr=2000 vs -50.5
/// at lr=20000 after the same 150 iterations — same direction, further
/// along) — so a per-term learning rate is not a fix for the sign flip
/// either, and TuneConfig's shared default (originally flagged as "not
/// independently re-verified for these five terms," docs/DECISIONS.md,
/// 2026-09-21 (3)) is hereby confirmed adequate for all five: nothing
/// about their own gradient scale calls for a term-specific rate the
/// way PSQT's genuinely different (analytic-gradient) algorithm did.
///
/// What THIS value legitimately buys: bounding a term-tuning run's
/// worst-case output magnitude (an extreme, obviously-wrong value like
/// -50.5 is a real risk to a human hand-transcribing "tuned" values
/// into an eval/*.h constant without noticing it's a runaway artifact,
/// not a real signal) without materially changing a well-behaved
/// term's own converged value — `pawns`/king-safety's dominant terms
/// (docs/DECISIONS.md, 2026-09-22) are large-effect and well-
/// represented enough that a lambda this small barely moves them.
/// 1e-5 sits comfortably inside `l2_update_is_stable()`'s own ceiling
/// at learning_rate=20000.0 (1/(2*20000) = 2.5e-5) with real headroom,
/// while still producing the meaningful magnitude reduction measured
/// above — not the largest stable value, deliberately, since staying
/// well clear of a stability boundary that itself depends on
/// `learning_rate` (a caller-suppliable value, not fixed) is safer
/// than hugging it.
///
/// The actual fix for the sign flip itself — co-tuning correlated
/// terms together rather than freezing them, or a sampling change that
/// reduces the spurious correlation tune_term()'s own isolation
/// design creates — is explicitly OUT of this constant's scope and
/// filed as its own, separate, not-yet-scoped ROADMAP item (see
/// ROADMAP.md, filed this session) rather than claimed as solved here.
inline constexpr double kRecommendedTermL2Lambda = 1e-5;

/// One entry in TuneResult::history below — a single iteration's
/// resulting loss, for plotting/logging a tuning run's own convergence
/// (or lack of it) rather than only ever seeing the final number.
struct TuneIteration {
    int iteration; // 0 is the starting point, before any gradient step
    double loss;
};

/// Result of one tune() call.
struct TuneResult {
    /// The tuned weights after every iteration — the actual output a
    /// human (or ROADMAP.md's next item, "Tuned weights committed")
    /// would hand-transcribe back into eval/psqt.h's kPawnValue/.../
    /// kQueenValue constants, rounded via the same round_to_int() a
    /// tuning run's own loss computation already used internally.
    eval::MaterialWeights weights;

    /// history.front().loss (iteration 0, before any gradient step) —
    /// convenience accessor for "did tuning even help," without needing
    /// to separately compute compute_loss() at the original weights.
    /// Includes the L2 penalty (TuneConfig::l2_lambda) whenever that's
    /// non-zero — this is the actual objective tune() descends, not bare
    /// compute_loss() MSE, so a run's own reported progress reflects
    /// what it was really minimizing (they're identical whenever
    /// l2_lambda == 0.0, the default).
    double initial_loss = 0.0;

    /// history.back().loss (the final iteration) — same convenience
    /// reasoning as `initial_loss` above, for "where did it end up."
    double final_loss = 0.0;

    /// One entry per iteration, 0 (the starting point) through
    /// `TuneConfig::iterations` inclusive — `iterations + 1` entries
    /// total.
    std::vector<TuneIteration> history;
};

/// The logistic function `1 / (1 + e^-x)`, mapping any real `x` to
/// (0, 1) — used to convert a centipawn-scale evaluate() score into a
/// predicted win probability for compute_loss() below. A small enough
/// building block to test directly (tests/tune_tests.cpp) rather than
/// only indirectly through compute_loss()'s own behavior.
[[nodiscard]] double sigmoid(double x) noexcept;

/// Texel's Tuning Method loss (this file's own header comment) for
/// `weights` against every position in `positions` — the mean, over
/// every position, of the squared difference between
/// sigmoid(evaluate(position, weights) / sigmoid_scale) and that
/// position's own labeled result. Returns 0.0 for an empty
/// `positions` (rather than dividing by zero) — an edge case a caller
/// (tune(), below, or a test) might reasonably hit with a tiny or
/// empty training set; 0.0 ("no error observed because nothing was
/// checked") is a more sensible sentinel here than NaN.
///
/// `psqt_weights`, if non-null, is forwarded to eval::evaluate() the
/// same way `weights` (material) already is — the PSQT-side
/// counterpart introduced this session (Tier 0 Step 4, docs/
/// DECISIONS.md, this parameter's own dated entry) specifically so a
/// call site can compute this loss at a candidate PSQT vector, holding
/// material at `weights`, without needing a second copy of this
/// function. Defaults to nullptr (compiled-in PSQT constants) — every
/// existing caller (tune() below, tests/tune_tests.cpp) is unaffected.
/// NOTE: tune() itself (below) does NOT yet pass a non-null
/// `psqt_weights` through to this parameter — it still only tunes
/// `kMaterialParameters` — see tune()'s own doc comment and ROADMAP.md
/// Tier 0's remaining steps for why that generalization is deliberately
/// a separate, later step from this one.
///
/// Precondition: same as eval::evaluate()'s own — init_masks()/
/// `mobility_weights` -- the mobility-term counterpart to `psqt_weights`
/// above, forwarded to eval::evaluate() the exact same way (see that
/// parameter's own doc comment, eval.h) -- lets a future mobility-aware
/// tuning run compute the loss at a candidate mobility weight vector.
/// Defaults to nullptr (compiled-in mobility constants), independent of
/// `psqt_weights` -- either, both, or neither may be non-null.
///
/// `space_weights` -- the space-term counterpart to `mobility_weights`
/// above (ROADMAP.md Tier 0 Step 8, the second "beyond" term),
/// forwarded to eval::evaluate() the exact same way (see that
/// parameter's own doc comment, eval.h) -- lets a future space-aware
/// tuning run compute the loss at a candidate space weight vector.
/// Defaults to nullptr (the compiled-in kSpaceSquareBonus constant),
/// independent of `psqt_weights`/`mobility_weights` -- any subset of
/// the three may be non-null.
///
/// `threats_weights` -- the threats-term counterpart to
/// `space_weights` above (ROADMAP.md Tier 0 Step 8b, the third
/// "beyond" term), forwarded to eval::evaluate() the exact same way
/// (see that parameter's own doc comment, eval.h) -- lets a future
/// threats-aware tuning run compute the loss at a candidate threats
/// weight vector. Defaults to nullptr (the compiled-in 12
/// kXxxYyyPenalty constants), independent of `psqt_weights`/
/// `mobility_weights`/`space_weights` -- any subset of the four may be
/// non-null.
///
/// `king_safety_weights` -- the king-safety-term counterpart to
/// `threats_weights` above (ROADMAP.md Tier 0 Step 8b, the fourth
/// "beyond" term), forwarded to eval::evaluate() the exact same way
/// (see that parameter's own doc comment, eval.h) -- lets a future
/// king-safety-aware tuning run compute the loss at a candidate king-
/// safety weight vector. Defaults to nullptr (the compiled-in king-
/// safety constants), independent of `psqt_weights`/
/// `mobility_weights`/`space_weights`/`threats_weights` -- any subset
/// of the five may be non-null.
///
/// `pawns_weights` -- the pawn-structure-term counterpart to
/// `king_safety_weights` above (ROADMAP.md Tier 0 Step 8b, the fifth
/// and final "beyond" term), forwarded to eval::evaluate() the exact
/// same way (see that parameter's own doc comment, eval.h) -- lets a
/// future pawn-structure-aware tuning run compute the loss at a
/// candidate pawn-structure weight vector. Defaults to nullptr (the
/// compiled-in pawn-structure constants), independent of
/// `psqt_weights`/`mobility_weights`/`space_weights`/`threats_weights`/
/// `king_safety_weights` -- any subset of the six may be non-null.
///
/// Precondition: board::init_masks() AND board::
/// init_magic_bitboards() have been called (this function parses each
/// position's FEN and evaluates it, both of which are transitively
/// movegen-adjacent — board::parse_fen() itself has no such
/// precondition, but eval::evaluate() does).
[[nodiscard]] double compute_loss(const std::vector<SelfPlayPosition>& positions,
                                   const eval::MaterialWeights& weights, double sigmoid_scale,
                                   const eval::PsqtWeights* psqt_weights = nullptr,
                                   const eval::MobilityWeights* mobility_weights = nullptr,
                                   const eval::SpaceWeights* space_weights = nullptr,
                                   const eval::ThreatsWeights* threats_weights = nullptr,
                                   const eval::KingSafetyWeights* king_safety_weights = nullptr,
                                   const eval::PawnsWeights* pawns_weights = nullptr) noexcept;

/// The Texel loss (the same mean squared error compute_loss() above
/// computes) evaluated from PRECOMPUTED white-relative scores instead
/// of from positions: `white_relative_scores[i]` is
/// eval::evaluate()'s own result for position i, `results[i]` its
/// labeled result. Exists so fit_sigmoid_scale() below can probe many
/// candidate `sigmoid_scale` values without re-evaluating every
/// position for each one (evaluate() dominates compute_loss()'s cost,
/// and it does not depend on `sigmoid_scale` at all). Returns 0.0 when
/// the inputs are empty or their sizes differ (a defensive sentinel,
/// matching compute_loss()'s own empty-input convention).
[[nodiscard]] double compute_loss_from_scores(const std::vector<int>& white_relative_scores,
                                               const std::vector<double>& results,
                                               double sigmoid_scale) noexcept;

/// Outcome of fit_sigmoid_scale() below.
struct SigmoidScaleFit {
    /// The fitted K (centipawns per logistic unit) — the value of
    /// `sigmoid_scale` minimizing the Texel loss at the engine's
    /// compiled-in default weights over the supplied corpus. Equals
    /// 400.0 (TuneConfig's own default) when no fit was possible (see
    /// `degenerate`).
    double sigmoid_scale = 400.0;

    /// Texel loss at the fitted `sigmoid_scale`.
    double loss = 0.0;

    /// Texel loss at the fixed 400.0 that every tuning run used
    /// before K-fitting existed — kept alongside `loss` so a caller
    /// can see how much the fixed value was costing on this corpus.
    double loss_at_default_scale = 0.0;

    /// Number of loss evaluations the search performed (each one
    /// O(positions), no re-evaluation — see compute_loss_from_scores()).
    int evaluations = 0;

    /// True when the fitted value landed within one search-grid step of
    /// `min_scale`/`max_scale` — the true optimum may lie outside the
    /// searched range (or the corpus carries almost no signal), so
    /// callers should treat the result with suspicion and warn.
    bool hit_bound = false;

    /// True when the corpus was empty or every position scored exactly
    /// 0 at default weights: the loss is then flat in K and there is
    /// nothing to fit, so `sigmoid_scale` is left at 400.0.
    bool degenerate = false;
};

/// Texel's Tuning Method, step one (Chess Programming Wiki, "Texel's
/// Tuning Method"): fits the sigmoid scale K from the data BEFORE any
/// weight is tuned, instead of trusting a fixed constant. Every
/// position is evaluated ONCE at the compiled-in default weights (all
/// material/PSQT/term overrides null), then the loss is minimized over
/// `sigmoid_scale` in [`min_scale`, `max_scale`]: a coarse log-spaced
/// grid scan brackets the minimum (robust to any non-unimodality in the
/// loss curve), then golden-section search on log(K) refines it to
/// `relative_tolerance`. Filed Session 148 (docs/DECISIONS.md,
/// 2026-09-27 (5)): the fixed 400 was found miscalibrated ~3-5x on real
/// self-play corpora, which biased every isolated term-tuning run.
///
/// Note for callers: the gradient's scale moves roughly as 1/K, so a
/// `TuneConfig::learning_rate` calibrated at K=400 should be scaled by
/// roughly fitted_K/400 when the fitted K is used (nightwing_tune does
/// this automatically when the learning rate was not given explicitly).
///
/// Precondition: same as compute_loss()'s own.
[[nodiscard]] SigmoidScaleFit fit_sigmoid_scale(const std::vector<SelfPlayPosition>& positions,
                                                 double min_scale = 50.0,
                                                 double max_scale = 10000.0,
                                                 double relative_tolerance = 1e-4) noexcept;

/// Runs `config.iterations` steps of finite-difference gradient descent
/// (this file's own header comment for the full algorithm) starting
/// from `initial_weights` (defaults to eval::default_material_weights()
/// — the engine's current compiled-in values, the natural starting
/// point for a real tuning run) against `positions`, and returns the
/// result.
///
/// Precondition: same as compute_loss()'s own.
[[nodiscard]] TuneResult tune(const std::vector<SelfPlayPosition>& positions,
                               const eval::MaterialWeights& initial_weights =
                                   eval::default_material_weights(),
                               const TuneConfig& config = {});

/// ROADMAP.md Tier 0 Step 6 — analytic (not finite-difference) gradient
/// of compute_loss()'s bare MSE term with respect to every one of
/// PsqtWeights' 768 cells, computed in a SINGLE board-scan pass per
/// position rather than kPsqtParameters.size() (768) finite-difference
/// probe PAIRS (1536 compute_loss() calls) the way tune()'s own
/// kMaterialParameters loop still does for material. This shortcut is
/// only valid because PSQT's contribution to evaluate() is exactly
/// linear in each table cell (Tier 0's own design doc, docs/DECISIONS.md
/// 2026-09-08 (2)): a given cell `psqt_weights.<field>[sq]` affects a
/// position's white-relative eval by exactly ±(that position's own
/// mg/eg taper weight) if, and only if, a piece of the matching type
/// currently occupies the matching square (mirrored for the color-
/// distinct piece types the same way psqt_value() itself mirrors — see
/// eval/psqt.cpp's header comment) — so one pass over the 64 squares
/// already tells you every cell's exact local slope, instead of needing
/// to perturb each of the 768 cells separately and re-run compute_loss()
/// to discover it.
///
/// Chain rule: d(loss_i)/d(cell) = 2*(predicted_i - result_i) *
/// predicted_i*(1 - predicted_i) / sigmoid_scale * d(white_relative_i)/
/// d(cell), averaged over every position — the same sigmoid-MSE
/// derivative compute_loss()'s own finite-difference gradient
/// approximates numerically, computed here in closed form instead.
/// psqt_value()'s round_to_int() step (eval/psqt.h) is treated as the
/// identity for this purpose — correct everywhere except a measure-zero
/// set of exact half-integer boundaries, the same approximation a
/// finite-difference probe with a too-small epsilon would risk getting
/// wrong in the other direction (tune.h's own finite_diff_epsilon doc
/// comment has the equivalent note for MaterialWeights).
///
/// `material_weights`/`psqt_weights` are both forwarded to evaluate()
/// exactly the way compute_loss() itself forwards them — this computes
/// the gradient AT the point those two vectors currently describe, not
/// at the compiled-in defaults. Returns an all-zero PsqtWeights (every
/// field's `std::array<double, 64>` value-initialized to 0.0) for an
/// empty `positions`, matching compute_loss()'s own 0.0-for-empty
/// convention.
///
/// Precondition: same as compute_loss()'s own.
[[nodiscard]] eval::PsqtWeights
compute_psqt_gradient(const std::vector<SelfPlayPosition>& positions,
                       const eval::MaterialWeights& material_weights,
                       const eval::PsqtWeights& psqt_weights, double sigmoid_scale) noexcept;

/// PSQT-side counterpart to TuneResult — same shape, `weights` typed as
/// eval::PsqtWeights instead of eval::MaterialWeights.
struct PsqtTuneResult {
    eval::PsqtWeights weights;
    double initial_loss = 0.0;
    double final_loss = 0.0;
    std::vector<TuneIteration> history;
};

/// ROADMAP.md Tier 0 Step 6's other half: a real, callable PSQT tuning
/// loop, mirroring tune()'s own gradient-descent shape (TuneConfig::
/// iterations steps of `weights -= learning_rate * gradient`) but
/// sourcing its gradient from compute_psqt_gradient() above instead of a
/// per-parameter finite-difference loop — the material weights are held
/// fixed at `material_weights` for the whole run (only the PSQT vector
/// moves), the same "tune one term, hold the others at their current
/// value" convention Tier 0's own design doc calls for. No parameter is
/// anchored here (kPsqtParameters' own doc comment, tune.h, has this
/// session's reasoning for why PSQT has no known equivalent to
/// material's flat-scaling degeneracy yet), so unlike tune() every one
/// of the 768 cells moves every iteration. TuneConfig::l2_lambda applies
/// here exactly as it does in tune() — L2's own analytic gradient
/// (2*lambda*value) is added directly to compute_psqt_gradient()'s
/// output, and the reported loss (`history`/`initial_loss`/
/// `final_loss`) includes the same lambda*sum(value^2) penalty term.
///
/// NOT wired into `tune()`/`TuneConfig` itself, and not yet run against
/// a real production corpus — ROADMAP.md Tier 0 Step 6's own remaining,
/// deliberately-not-code items (a materially larger self-play corpus,
/// and a real nightwing_sprt-gated match before any tuned PSQT values
/// are hand-transcribed into psqt.cpp) are still outstanding; this
/// function makes that eventual run POSSIBLE to call, not something
/// this session claims to have already produced trustworthy tuned
/// values from.
///
/// Precondition: same as compute_loss()'s own.
[[nodiscard]] PsqtTuneResult tune_psqt(const std::vector<SelfPlayPosition>& positions,
                                        const eval::MaterialWeights& material_weights,
                                        const eval::PsqtWeights& initial_psqt_weights =
                                            eval::default_psqt_weights(),
                                        const TuneConfig& config = {});

// ---------------------------------------------------------------------
// ROADMAP.md "Generalize tune() to the 5 remaining 'beyond PSQT'
// tables (mobility/space/threats/king-safety/pawns)" — corrects the
// prior "materially larger self-play corpus" framing (docs/DECISIONS.md,
// 2026-09-21 (2)): compute_loss() above already accepts all 5 of these
// as optional overrides (each wired in independently across Tier 0
// Steps 7/8a/8b), but nothing before this section ever walked their
// own kMobilityParameters/kSpaceParameters/kThreatsParameters/
// kKingSafetyParameters/kPawnsParameters tables to actually tune them.
//
// DESIGN CHOICE (left explicitly open by 2026-09-21 (2)'s own
// "Alternatives considered" — settled here): a family of five named
// entry points (tune_mobility()/tune_space()/tune_threats()/
// tune_king_safety()/tune_pawns()), mirroring tune_psqt()'s own
// existing "one named function per term" precedent, rather than a
// single runtime-selectable `tune<Weights>()`. All five are thin
// wrappers around one shared template helper (tune_term(), tune.cpp's
// own anonymous namespace) that runs finite-difference gradient
// descent generically over any `ParameterRef<Weights>` table — the
// same `2N+1`-compute_loss()-calls-per-iteration algorithm tune()'s
// own kMaterialParameters loop already uses, generalized rather than
// reimplemented five times. Unlike PSQT (Tier 0 Step 6's tune_psqt()),
// none of these five terms is anywhere near PSQT's 768-parameter scale
// (the largest, pawns, has 59 entries) — see docs/DECISIONS.md,
// 2026-09-21 (2), for the full rationale on why finite-difference (not
// a second analytic-gradient effort) is the right approach here, not
// just a placeholder until something better is built.
//
// Every one of the five tables (kMobilityParameters/kSpaceParameters/
// kThreatsParameters/kKingSafetyParameters/kPawnsParameters, tune.h
// above) has `anchored = false` on every entry today (each table's own
// doc comment already says so — none of these five terms shares
// material's specific multiplicative flat-scaling degeneracy that
// kMaterialParameters' own pawn_mg/pawn_eg anchoring exists to fix).
// tune_term() below does NOT special-case an `anchored` field at all,
// unlike tune()'s own kMaterialParameters loop — adding untested,
// never-exercised anchoring logic for a case that doesn't currently
// occur would be speculative code, not a real requirement; a future
// table that DOES need an anchored entry would need this revisited,
// flagged here rather than silently assumed away.
// ---------------------------------------------------------------------

/// Result of one tune_mobility()/tune_space()/tune_threats()/
/// tune_king_safety()/tune_pawns() call — same shape as TuneResult/
/// PsqtTuneResult above, templated over `Weights` so one struct serves
/// all five terms instead of five copy-pasted ones.
template <typename Weights>
struct TermTuneResult {
    Weights weights;
    double initial_loss = 0.0;
    double final_loss = 0.0;
    std::vector<TuneIteration> history;
};

/// Finite-difference-tunes `initial_weights` (MobilityWeights, this
/// term's own struct — eval/mobility.h) against `positions`, holding
/// `material_weights` fixed for the whole run — same "tune one term,
/// hold the others at their current value" convention tune_psqt()
/// already established for PSQT. Internally: tune.cpp's own generic
/// tune_term() helper, instantiated over kMobilityParameters.
///
/// Precondition: same as compute_loss()'s own.
[[nodiscard]] TermTuneResult<eval::MobilityWeights>
tune_mobility(const std::vector<SelfPlayPosition>& positions,
              const eval::MaterialWeights& material_weights,
              const eval::MobilityWeights& initial_weights = eval::default_mobility_weights(),
              const TuneConfig& config = {});

/// The space-term counterpart to tune_mobility() above — see that
/// function's own doc comment for the full convention. Internally:
/// tune_term() instantiated over kSpaceParameters.
[[nodiscard]] TermTuneResult<eval::SpaceWeights>
tune_space(const std::vector<SelfPlayPosition>& positions,
           const eval::MaterialWeights& material_weights,
           const eval::SpaceWeights& initial_weights = eval::default_space_weights(),
           const TuneConfig& config = {});

/// The threats-term counterpart to tune_mobility() above — see that
/// function's own doc comment for the full convention. Internally:
/// tune_term() instantiated over kThreatsParameters.
[[nodiscard]] TermTuneResult<eval::ThreatsWeights>
tune_threats(const std::vector<SelfPlayPosition>& positions,
             const eval::MaterialWeights& material_weights,
             const eval::ThreatsWeights& initial_weights = eval::default_threats_weights(),
             const TuneConfig& config = {});

/// The king-safety-term counterpart to tune_mobility() above — see
/// that function's own doc comment for the full convention.
/// Internally: tune_term() instantiated over kKingSafetyParameters.
[[nodiscard]] TermTuneResult<eval::KingSafetyWeights>
tune_king_safety(const std::vector<SelfPlayPosition>& positions,
                  const eval::MaterialWeights& material_weights,
                  const eval::KingSafetyWeights& initial_weights =
                      eval::default_king_safety_weights(),
                  const TuneConfig& config = {});

/// The pawn-structure-term counterpart to tune_mobility() above — see
/// that function's own doc comment for the full convention.
/// Internally: tune_term() instantiated over kPawnsParameters.
[[nodiscard]] TermTuneResult<eval::PawnsWeights>
tune_pawns(const std::vector<SelfPlayPosition>& positions,
           const eval::MaterialWeights& material_weights,
           const eval::PawnsWeights& initial_weights = eval::default_pawns_weights(),
           const TuneConfig& config = {});

/// Game-phase buckets used by stratify_by_phase() (Session 207; ROADMAP.md,
/// "EG-term identifiability/instability", Findings 7-9). A position's phase
/// is eval::compute_phase() in [0, kMaxPhase]: bucket 0 = endgame
/// (phase <= kMaxPhase/3), bucket 1 = middlegame (<= 2*kMaxPhase/3),
/// bucket 2 = opening-like (above that).
inline constexpr int kPhaseBucketCount = 3;

/// Returns which of the kPhaseBucketCount phase buckets `phase` falls in.
[[nodiscard]] constexpr int phase_bucket(int phase, int max_phase) noexcept {
    if (phase * 3 <= max_phase) {
        return 0;
    }
    if (phase * 3 <= max_phase * 2) {
        return 1;
    }
    return 2;
}

/// Returns a phase-balanced subsample of `positions`: every phase bucket
/// (see phase_bucket()) contributes exactly the same number of positions,
/// namely the size of the SMALLEST non-empty-or-empty bucket (an empty
/// bucket therefore yields an empty result -- no padding or duplication).
/// Positions within each bucket are chosen by a deterministic shuffle
/// seeded with `seed` (std::mt19937_64), and the output order is bucket 0,
/// then 1, then 2, each in shuffled order. Rationale: a term's fitted
/// endgame value was measured to depend on the corpus's phase MIX, not just
/// on noise (ROADMAP.md Finding 7); a balanced mix removes that variable.
/// Positions whose FEN fails to parse are skipped.
///
/// Precondition: board::init_masks()/init_magic_bitboards()/
/// init_zobrist_keys() have run (parse_fen() and compute_phase() need them).
[[nodiscard]] std::vector<SelfPlayPosition>
stratify_by_phase(const std::vector<SelfPlayPosition>& positions, std::uint64_t seed);

} // namespace nightwing::tuner
