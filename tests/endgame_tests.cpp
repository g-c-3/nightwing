// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
// tests/endgame_tests.cpp
//
// Unit tests for src/eval/endgame.h's classify_endgame() (ROADMAP.md
// Phase 6's first item, "Material-signature classifier"). Positions
// are built directly via Position::place_piece(), matching every
// other eval/*_tests.cpp file's style (see e.g.
// material_imbalance_tests.cpp's own header comment for why). This
// file is the "dedicated endgame test suite" ARCHITECTURE.md's own
// Module Layout/Testing Policy sections already named in advance
// (`tests/endgame_tests.cpp`) — later Phase 6 items (K+P theory, rook
// endgame patterns, KPK/KRK/KBNK exact play, ...) are expected to add
// their own TEST_CASEs here as they land, alongside the classifier
// tests below.

#include <catch2/catch_test_macros.hpp>

#include "board/board.h"
#include "board/fen.h"
#include "eval/endgame.h"
#include "eval/eval.h"

using namespace nightwing::board;
using namespace nightwing::eval;

namespace {

Position empty_position(Color stm = Color::White) {
    Position pos;
    pos.side_to_move = stm;
    pos.castling_rights = 0;
    pos.en_passant_square = kNoEnPassantSquare;
    return pos;
}

} // namespace

TEST_CASE("classify_endgame: the starting position is None -- far too much material for any "
          "recognized bucket",
          "[eval][endgame]") {
    REQUIRE(classify_endgame(start_position()) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: bare king vs. bare king is None -- not a recognized bucket here "
          "(insufficient-material draw detection is a separate, already-existing concern, "
          "ROADMAP.md Phase 6's own draw-detection-refinement item, not this classifier's job)",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: KPK -- a single White pawn, nothing else, is KPK", "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(4, 1), Piece::WhitePawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KPK);
}

TEST_CASE("classify_endgame: KPK -- a single BLACK pawn, nothing else, is also KPK (the bucket "
          "doesn't care which side the lone pawn belongs to)",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(4, 6), Piece::BlackPawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KPK);
}

TEST_CASE("classify_endgame: two pawns (one each side) is None, not KPK -- KPK is specifically "
          "exactly one pawn on the whole board",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(4, 1), Piece::WhitePawn);
    pos.place_piece(make_square(3, 6), Piece::BlackPawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: KRK -- a single rook, no pawns, nothing else, is KRK",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(0, 0), Piece::WhiteRook);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KRK);
}

TEST_CASE("classify_endgame: a rook plus a pawn is None, not KRK -- KRK requires zero pawns",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(0, 0), Piece::WhiteRook);
    pos.place_piece(make_square(4, 1), Piece::WhitePawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: KBNK -- White's bishop AND knight, no pawns, Black bare, is KBNK",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop);
    pos.place_piece(make_square(1, 0), Piece::WhiteKnight);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KBNK);
}

TEST_CASE("classify_endgame: KBNK also recognized with BOTH minors on Black's side instead",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 7), Piece::BlackBishop);
    pos.place_piece(make_square(1, 7), Piece::BlackKnight);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KBNK);
}

TEST_CASE("classify_endgame: a bishop on White's side and a knight on Black's side (split across "
          "sides) is KnightVsBishop, NOT KBNK -- this is the exact case this file's own header "
          "comment on classify_endgame() calls out as needing an explicit same-side check",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop);
    pos.place_piece(make_square(1, 7), Piece::BlackKnight);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KnightVsBishop);
}

TEST_CASE("classify_endgame: KnightVsBishop also recognized with pawns on the board -- unlike "
          "KBNK, this bucket allows any pawn count (endgame.h's own doc comment: the whole point "
          "is weighing the tradeoff BY pawn structure)",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(1, 0), Piece::WhiteKnight);
    pos.place_piece(make_square(2, 7), Piece::BlackBishop);
    pos.place_piece(make_square(0, 1), Piece::WhitePawn);
    pos.place_piece(make_square(0, 6), Piece::BlackPawn);
    pos.place_piece(make_square(3, 1), Piece::WhitePawn);
    pos.place_piece(make_square(3, 6), Piece::BlackPawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KnightVsBishop);
}

TEST_CASE("classify_endgame: OppositeColoredBishops -- one bishop each, on opposite-colored "
          "squares, is recognized",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop); // c1 -- dark square
    pos.place_piece(make_square(2, 7), Piece::BlackBishop); // c8 -- light square
    REQUIRE(classify_endgame(pos) == EndgameSignature::OppositeColoredBishops);
}

TEST_CASE("classify_endgame: same-colored bishops (one each) is None, NOT "
          "OppositeColoredBishops -- endgame.h's own doc comment: no drawish tendency, and "
          "nothing in ROADMAP.md Phase 6 calls for handling this case specially",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop); // c1 -- dark square
    pos.place_piece(make_square(5, 7), Piece::BlackBishop); // f8 -- dark square (same color)
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: OppositeColoredBishops still recognized with pawns on the board",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop); // c1 -- dark
    pos.place_piece(make_square(2, 7), Piece::BlackBishop); // c8 -- light
    pos.place_piece(make_square(0, 1), Piece::WhitePawn);
    pos.place_piece(make_square(0, 6), Piece::BlackPawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::OppositeColoredBishops);
}

TEST_CASE("classify_endgame: RookEndgame -- one rook each, plus pawns, is recognized",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(0, 0), Piece::WhiteRook);
    pos.place_piece(make_square(0, 7), Piece::BlackRook);
    pos.place_piece(make_square(3, 1), Piece::WhitePawn);
    pos.place_piece(make_square(3, 6), Piece::BlackPawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::RookEndgame);
}

TEST_CASE("classify_endgame: RookEndgame also recognized with zero pawns", "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(0, 0), Piece::WhiteRook);
    pos.place_piece(make_square(0, 7), Piece::BlackRook);
    REQUIRE(classify_endgame(pos) == EndgameSignature::RookEndgame);
}

TEST_CASE("classify_endgame: two rooks on the same side is None, not RookEndgame -- RookEndgame "
          "requires exactly one rook EACH side",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(0, 0), Piece::WhiteRook);
    pos.place_piece(make_square(7, 0), Piece::WhiteRook);
    pos.place_piece(make_square(0, 7), Piece::BlackRook);
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: KBPK -- White bishop plus one pawn, Black completely bare, is "
          "recognized",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop);
    pos.place_piece(make_square(0, 5), Piece::WhitePawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KBPK);
}

TEST_CASE("classify_endgame: KBPK also recognized on Black's side instead, and with more than "
          "one pawn",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(5, 7), Piece::BlackBishop);
    pos.place_piece(make_square(7, 3), Piece::BlackPawn);
    pos.place_piece(make_square(6, 3), Piece::BlackPawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::KBPK);
}

TEST_CASE("classify_endgame: bishop plus pawn is None, not KBPK, when the DEFENDING side also "
          "has a pawn of its own -- KBPK specifically requires the other side to be completely "
          "bare",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop);
    pos.place_piece(make_square(0, 5), Piece::WhitePawn);
    pos.place_piece(make_square(3, 6), Piece::BlackPawn);
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: bishop plus pawn is None, not KBPK, when the defending side also "
          "has a bishop of its own -- KBPK specifically requires the other side to have zero "
          "bishops too, not just zero pawns",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(2, 0), Piece::WhiteBishop);
    pos.place_piece(make_square(0, 5), Piece::WhitePawn);
    pos.place_piece(make_square(5, 7), Piece::BlackBishop);
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("classify_endgame: a queen anywhere on the board rules out every bucket, even "
          "otherwise-matching material (e.g. a KPK-shaped position plus a queen)",
          "[eval][endgame]") {
    Position pos = empty_position();
    pos.place_piece(make_square(4, 0), Piece::WhiteKing);
    pos.place_piece(make_square(4, 7), Piece::BlackKing);
    pos.place_piece(make_square(4, 1), Piece::WhitePawn);
    pos.place_piece(make_square(3, 0), Piece::WhiteQueen);
    REQUIRE(classify_endgame(pos) == EndgameSignature::None);
}

TEST_CASE("is_zugzwang_prone: true for RookEndgame, false for every other signature including "
          "None -- added Session 68 for ROADMAP.md's Zugzwang-aware search shaping item",
          "[eval][endgame]") {
    REQUIRE(is_zugzwang_prone(EndgameSignature::RookEndgame));
    REQUIRE_FALSE(is_zugzwang_prone(EndgameSignature::None));
    REQUIRE_FALSE(is_zugzwang_prone(EndgameSignature::KPK));
    REQUIRE_FALSE(is_zugzwang_prone(EndgameSignature::KRK));
    REQUIRE_FALSE(is_zugzwang_prone(EndgameSignature::KBNK));
    REQUIRE_FALSE(is_zugzwang_prone(EndgameSignature::KBPK));
    REQUIRE_FALSE(is_zugzwang_prone(EndgameSignature::OppositeColoredBishops));
    REQUIRE_FALSE(is_zugzwang_prone(EndgameSignature::KnightVsBishop));
}

TEST_CASE("is_insufficient_material_position / evaluate(): dead-drawn material scores 0, never a "
          "won minor-piece ending -- added Session 237 (wrong-bishop KBPK fix)",
          "[eval][endgame][insufficient]") {
    // Bare kings, king + one bishop, king + one knight: all dead draws.
    Position kbk = empty_position();
    kbk.place_piece(make_square(4, 0), Piece::WhiteKing);
    kbk.place_piece(make_square(4, 7), Piece::BlackKing);
    kbk.place_piece(make_square(2, 0), Piece::WhiteBishop);
    REQUIRE(is_insufficient_material_position(kbk));
    REQUIRE(evaluate(kbk) == 0);

    Position knk = empty_position(Color::Black);
    knk.place_piece(make_square(4, 0), Piece::WhiteKing);
    knk.place_piece(make_square(4, 7), Piece::BlackKing);
    knk.place_piece(make_square(1, 7), Piece::BlackKnight);
    REQUIRE(is_insufficient_material_position(knk));
    REQUIRE(evaluate(knk) == 0);

    Position kk = empty_position();
    kk.place_piece(make_square(4, 0), Piece::WhiteKing);
    kk.place_piece(make_square(4, 7), Piece::BlackKing);
    REQUIRE(is_insufficient_material_position(kk));
    REQUIRE(evaluate(kk) == 0);

    // Same-coloured bishops (c1 and f8 are both dark): dead draw.
    Position same = empty_position();
    same.place_piece(make_square(4, 0), Piece::WhiteKing);
    same.place_piece(make_square(4, 7), Piece::BlackKing);
    same.place_piece(make_square(2, 0), Piece::WhiteBishop);
    same.place_piece(make_square(5, 7), Piece::BlackBishop);
    REQUIRE(is_insufficient_material_position(same));
    REQUIRE(evaluate(same) == 0);

    // Not dead: opposite-coloured bishops (c1 dark, c8 light), any pawn,
    // two knights, bishop + knight.
    Position opp = same;
    opp.remove_piece(make_square(5, 7));
    opp.place_piece(make_square(2, 7), Piece::BlackBishop);
    REQUIRE_FALSE(is_insufficient_material_position(opp));

    Position pawn = kbk;
    pawn.place_piece(make_square(0, 1), Piece::WhitePawn);
    REQUIRE_FALSE(is_insufficient_material_position(pawn));

    Position nn = empty_position();
    nn.place_piece(make_square(4, 0), Piece::WhiteKing);
    nn.place_piece(make_square(4, 7), Piece::BlackKing);
    nn.place_piece(make_square(1, 0), Piece::WhiteKnight);
    nn.place_piece(make_square(6, 0), Piece::WhiteKnight);
    REQUIRE_FALSE(is_insufficient_material_position(nn));

    Position bn = kbk;
    bn.place_piece(make_square(1, 0), Piece::WhiteKnight);
    REQUIRE_FALSE(is_insufficient_material_position(bn));
}

TEST_CASE("is_lone_minor_side / evaluate(): a side with a single minor and no pawns is never scored "
          "as clearly winning (Session 238)",
          "[eval][endgame][lone-minor]") {
    // White: K + Bf1 (lone minor). Black: K + pawn d2. The bishop merely wins the pawn into
    // a dead draw, so the raw "bishop out-counts pawn" score must be scaled towards zero.
    Position pos = parse_fen("4k3/8/8/8/8/8/3p4/4KB2 w - - 0 1");
    REQUIRE(is_lone_minor_side(pos, Color::White));
    REQUIRE_FALSE(is_lone_minor_side(pos, Color::Black));
    REQUIRE(evaluate(pos) < 100);

    // Two minors, a rook, or any pawn disqualifies the side.
    REQUIRE_FALSE(is_lone_minor_side(parse_fen("4k3/8/8/8/8/8/8/2B1KB2 w - - 0 1"), Color::White));
    REQUIRE_FALSE(is_lone_minor_side(parse_fen("4k3/8/8/8/8/8/P7/4KB2 w - - 0 1"), Color::White));
    REQUIRE_FALSE(is_lone_minor_side(parse_fen("4k3/8/8/8/8/8/8/R3KB2 w - - 0 1"), Color::White));
}

TEST_CASE("classify_endgame: more than two knights/bishops/rooks/queens is always None, two still "
          "classify -- the Session 259 early-out changes nothing",
          "[eval][endgame][earlyout]") {
    // Two pieces in total: still recognized.
    CHECK(classify_endgame(parse_fen("4k3/pp3ppp/8/8/8/8/PP3PPP/R3K2r w - - 0 1")) ==
          EndgameSignature::RookEndgame);
    CHECK(classify_endgame(parse_fen("4k3/pp3ppp/8/8/8/8/PP3PPP/4KB1n w - - 0 1")) ==
          EndgameSignature::KnightVsBishop);
    // The same positions with one more minor/major piece: three pieces, None.
    CHECK(classify_endgame(parse_fen("4k3/pp3ppp/8/8/8/8/PP3PPP/RN2K2r w - - 0 1")) ==
          EndgameSignature::None);
    CHECK(classify_endgame(parse_fen("3rk3/pp3ppp/8/8/8/8/PP3PPP/R3K2r w - - 0 1")) ==
          EndgameSignature::None);
    CHECK(classify_endgame(parse_fen("4k3/pp3ppp/8/8/8/8/PP3PPP/3QKB1n w - - 0 1")) ==
          EndgameSignature::None);
}
