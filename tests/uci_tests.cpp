// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
// tests/uci_tests.cpp
//
// Unit tests for src/uci/uci.h — Phase 2's basic UCI loop. Drives
// uci::run() with std::istringstream/std::ostringstream instead of real
// stdin/stdout (see uci.h's header comment on why run() takes streams
// explicitly), so these are ordinary, fast, deterministic unit tests —
// no actual process I/O involved.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <new>
#include <regex>
#include <stdexcept>
#include <sstream>
#include <string>
#include <vector>

#include "bench_positions.h"
#include "board/attacks.h"
#include "board/board.h"
#include "board/fen.h"
#include "board/masks.h"
#include "board/movegen.h"
#include "board/zobrist.h"
#include "book/book.h"
#include "search/search.h"
#include "uci/alloc_fallback.h"
#include "uci/uci.h"

using namespace nightwing::board;

namespace {
/// Every Catch2 TEST_CASE below runs as its own separate process
/// invocation (catch_discover_tests registers each one as an individual
/// CTest test), so magic-bitboard/attack tables aren't shared across
/// cases — each case must initialize them itself. Matches
/// perft_tests.cpp / search_tests.cpp's convention exactly.
void init_all() {
    init_masks();
    init_magic_bitboards();
    init_zobrist_keys();
}

/// Runs `commands` EXACTLY as given (one UCI command per element) through
/// uci::run() and returns everything written to `out` as a single string.
/// A `quit` is processed as a real `quit`, which stops a search still in
/// flight (external review batch 1 (d), 2026-10-18).
std::string run_uci_raw(const std::vector<std::string>& commands) {
    std::ostringstream in_builder;
    for (const std::string& cmd : commands) {
        in_builder << cmd << '\n';
    }
    std::istringstream in(in_builder.str());
    std::ostringstream out;
    nightwing::uci::run(in, out);
    return out.str();
}

/// Like run_uci_raw(), but a TRAILING `quit` is dropped, so the script ends
/// by end of input instead. Nearly every test here uses a final `quit` only
/// as a terminator and expects the `go` before it to run to completion and
/// print its `info`/`bestmove` lines; since an explicit `quit` now stops a
/// search at once while end of input still lets it finish, the terminator
/// is dropped to keep those tests deterministic. A `quit` anywhere but last
/// is kept, and the tests of `quit` itself use run_uci_raw().
std::string run_uci(std::vector<std::string> commands) {
    if (!commands.empty() && commands.back() == "quit") {
        commands.pop_back();
    }
    return run_uci_raw(commands);
}

/// Returns true if `haystack` contains `needle` as a substring.
bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

/// Returns how many non-overlapping times `needle` appears in
/// `haystack` -- used by the MultiPV tests below to confirm the right
/// NUMBER of "multipv N" tokens appear (once per line per depth), not
/// just that at least one does.
[[nodiscard]] std::size_t count_occurrences(const std::string& haystack, const std::string& needle) {
    std::size_t count = 0;
    std::size_t idx = 0;
    while ((idx = haystack.find(needle, idx)) != std::string::npos) {
        ++count;
        idx += needle.size();
    }
    return count;
}
} // namespace

TEST_CASE("uci: 'uci' command responds with id and uciok", "[uci]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "id name Nightwing"));
    REQUIRE(contains(out, "id author"));
    REQUIRE(contains(out, "uciok"));
}

TEST_CASE("uci: 'id name' carries an X.Y.Z version and 'id author' names the author",
          "[uci][version]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(std::regex_search(out, std::regex("id name Nightwing [0-9]+\\.[0-9]+\\.[0-9]+\n")));
    REQUIRE(contains(out, "id author Gokul Chandar\n"));
}

TEST_CASE("uci: 'isready' responds with readyok", "[uci]") {
    init_all();
    const std::string out = run_uci({"isready", "quit"});
    REQUIRE(contains(out, "readyok"));
}

TEST_CASE("uci: 'quit' stops the loop -- later commands are never processed", "[uci]") {
    init_all();
    const std::string out = run_uci({"quit", "isready"});
    REQUIRE_FALSE(contains(out, "readyok"));
}

TEST_CASE("uci: bare 'go' from the default (start) position returns a legal bestmove", "[uci]") {
    init_all();
    // A bare `go` (no depth, no usable time control) now runs genuinely
    // unbounded until an async `stop` arrives (ROADMAP.md Priority
    // Fixes, 2026-09-22, item 1 -- compute_search_budget()'s own final
    // `else` branch, src/uci/uci.cpp), same as `go infinite` already
    // does and same as `go ponder` already did before this item -- so,
    // like every other test in this file that exercises an unbounded
    // search, an explicit `stop` is required before `quit` for a
    // `bestmove` to appear at all (finish_go()'s own doc comment,
    // src/uci/uci.cpp, covers why `quit` alone deliberately does NOT
    // wait for a genuinely unbounded search the way it does for a
    // bounded one).
    const std::string out = run_uci({"go", "stop", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'position startpos' + 'go depth 1' returns a legal bestmove", "[uci]") {
    init_all();
    const std::string out = run_uci({"position startpos", "go depth 1", "quit"});

    // Extract the token after "bestmove " and confirm it's one of the
    // starting position's actual legal moves.
    const std::size_t pos_idx = out.find("bestmove ");
    REQUIRE(pos_idx != std::string::npos);
    const std::string move_str = out.substr(pos_idx + 9, 4);

    Position start = start_position();
    MoveList legal;
    generate_legal_moves(start, legal);
    bool found = false;
    for (int i = 0; i < legal.size(); ++i) {
        if (legal[i].to_uci().substr(0, 4) == move_str) {
            found = true;
            break;
        }
    }
    REQUIRE(found);
}

TEST_CASE("uci: 'position startpos moves ...' applies the moves before searching", "[uci]") {
    init_all();
    const std::string out =
        run_uci({"position startpos moves e2e4 e7e5", "go depth 1", "quit"});

    Position pos = start_position();
    MoveList legal;
    generate_legal_moves(pos, legal);
    for (int i = 0; i < legal.size(); ++i) {
        if (legal[i].to_uci() == "e2e4") {
            UndoInfo undo;
            make_move(pos, legal[i], undo);
            break;
        }
    }
    generate_legal_moves(pos, legal);
    for (int i = 0; i < legal.size(); ++i) {
        if (legal[i].to_uci() == "e7e5") {
            UndoInfo undo;
            make_move(pos, legal[i], undo);
            break;
        }
    }
    // pos is now the position after 1. e4 e5 -- confirm the engine's
    // bestmove is legal *there*, not from the starting position (which
    // would be a sign "moves" wasn't applied).
    generate_legal_moves(pos, legal);

    const std::size_t pos_idx = out.find("bestmove ");
    REQUIRE(pos_idx != std::string::npos);
    const std::string move_str = out.substr(pos_idx + 9, 4);
    bool found = false;
    for (int i = 0; i < legal.size(); ++i) {
        if (legal[i].to_uci().substr(0, 4) == move_str) {
            found = true;
            break;
        }
    }
    REQUIRE(found);
}

TEST_CASE("uci: 'position fen ...' for an already-checkmated position returns bestmove 0000", "[uci]") {
    init_all();
    const std::string out = run_uci(
        {"position fen rnb1kbnr/pppp1ppp/8/4p3/6Pq/5P2/PPPPP2P/RNBQKBNR w KQkq - 1 3",
         "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'go depth' emits an 'info depth' line, with score/nodes/pv fields, before "
          "'bestmove'",
          "[uci]") {
    init_all();
    // "startpos moves g1h3" rather than bare "startpos": src/book/
    // book.h's opening book (ROADMAP.md's optional "small curated
    // opening book" item) answers a bare startpos "go" immediately from
    // book, with no "info depth" line at all -- this test is about
    // verifying a real search's own info-line formatting, not about
    // book behavior, so it deliberately starts one ply outside the book
    // (g1h3/Nh3 isn't the first move of any curated line -- confirmed
    // via tests/book_tests.cpp's own identical out-of-book example).
    const std::string out = run_uci({"position startpos moves g1h3", "go depth 2", "quit"});

    const std::size_t info_idx = out.find("info depth");
    REQUIRE(info_idx != std::string::npos);
    REQUIRE(contains(out, " score "));
    REQUIRE(contains(out, " nodes "));
    REQUIRE(contains(out, " pv "));

    // Every 'info' line is expected to appear before 'bestmove' -- a
    // GUI/tournament manager wants live progress DURING the search
    // (this session's whole point, per docs/ROADMAP.md's Priority
    // Fixes section), not something interleaved arbitrarily after the
    // final result.
    const std::size_t bestmove_idx = out.find("bestmove ");
    REQUIRE(bestmove_idx != std::string::npos);
    REQUIRE(info_idx < bestmove_idx);
}

TEST_CASE("uci: 'go depth N' for N >= 2 emits one 'info depth' line per completed iteration, in "
          "increasing depth order",
          "[uci]") {
    init_all();
    // "startpos moves g1h3", not bare "startpos" -- see the depth-2
    // info-line test just above for why (src/book/book.h's opening
    // book would otherwise answer immediately with no info lines at
    // all for a bare startpos "go").
    const std::string out = run_uci({"position startpos moves g1h3", "go depth 3", "quit"});

    // Depths 1, 2, and 3 should each produce their own "info depth <d>"
    // line: search_iterative_deepening()'s IterationCallback (search/
    // search.h) fires once per genuinely completed iteration, and depth
    // 3 here is small enough that a bare "go depth 3" (no time budget)
    // is never expected to hit mid-search interruption and skip one.
    REQUIRE(contains(out, "info depth 1 "));
    REQUIRE(contains(out, "info depth 2 "));
    REQUIRE(contains(out, "info depth 3 "));

    const std::size_t idx1 = out.find("info depth 1 ");
    const std::size_t idx2 = out.find("info depth 2 ");
    const std::size_t idx3 = out.find("info depth 3 ");
    REQUIRE(idx1 < idx2);
    REQUIRE(idx2 < idx3);
}

TEST_CASE("uci: an already-checkmated position's 'go' emits no 'info depth' line, only "
          "bestmove 0000",
          "[uci]") {
    init_all();
    // Same FEN as the already-checkmated test just above -- reusing it
    // here keeps this test's own setup trivially verifiable against
    // that existing, already-checked one. A terminal position's
    // search_iterative_deepening() call returns immediately after its
    // mandatory depth-1 call finds no legal moves at all (search.h's
    // own doc comment), without ever invoking IterationCallback --
    // there is nothing meaningful to report, per IterationCallback's
    // own doc comment (search.h) -- so no "info depth" line should
    // appear at all, only the final "bestmove 0000".
    const std::string out = run_uci(
        {"position fen rnb1kbnr/pppp1ppp/8/4p3/6Pq/5P2/PPPPP2P/RNBQKBNR w KQkq - 1 3",
         "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove 0000"));
    REQUIRE_FALSE(contains(out, "info depth"));
}

TEST_CASE("uci: 'go depth' emits an 'info' line reporting 'score mate' for a forced mate-in-1 "
          "position, not 'score cp'",
          "[uci]") {
    init_all();
    // A textbook back-rank mate-in-1: 1.Qb8#. Deep enough (depth 3) that
    // the mate is found well within the search, exercising emit_info()'s
    // mate-score branch (uci.cpp) rather than its plain centipawn one.
    const std::string out =
        run_uci({"position fen 6k1/5ppp/8/8/8/8/8/1Q4K1 w - - 0 1", "go depth 3", "quit"});
    REQUIRE(contains(out, "score mate 1"));
    REQUIRE_FALSE(contains(out, "score cp"));
}

TEST_CASE("uci: 'go movetime' returns promptly with a legal bestmove", "[uci]") {
    init_all();
    const std::string out = run_uci({"position startpos", "go movetime 50", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'go wtime/btime' returns a legal bestmove", "[uci]") {
    init_all();
    const std::string out =
        run_uci({"position startpos", "go wtime 5000 btime 5000 winc 0 binc 0", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

// --- Time management: `movestogo` parsing (ROADMAP.md Phase 8, "Time
// management"; allocate_time_ms()'s own doc comment, src/uci/uci.cpp,
// has the full allocation-strategy rationale -- the actual
// best-move-stability-based early-stop MECHANISM itself is unit-tested
// directly, with real timing assertions, in
// tests/search_tests.cpp's own "[time_management]"-tagged tests, since
// that's a search-level concern this file can't observe through the
// UCI text protocol alone -- no `info ... time ...` field is emitted.
// This file's own tests are limited to confirming `movestogo` parses
// safely and doesn't break anything at the protocol layer.) ---

TEST_CASE("uci: 'go wtime/btime/movestogo' returns a legal bestmove", "[uci][time_management]") {
    init_all();
    const std::string out = run_uci(
        {"position startpos moves g1h3", "go wtime 5000 btime 5000 winc 0 binc 0 movestogo 30",
          "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: a malformed 'movestogo' (0, negative, non-integer) is ignored rather than "
          "crashing or hanging -- falls back to the same fixed heuristic as no 'movestogo' at "
          "all (allocate_time_ms()'s own doc comment)",
          "[uci][time_management]") {
    init_all();
    const std::string out_zero = run_uci(
        {"position startpos moves g1h3", "go wtime 3000 btime 3000 winc 0 binc 0 movestogo 0",
          "quit"});
    const std::string out_negative = run_uci(
        {"position startpos moves g1h3", "go wtime 3000 btime 3000 winc 0 binc 0 movestogo -5",
          "quit"});
    const std::string out_non_integer = run_uci(
        {"position startpos moves g1h3",
          "go wtime 3000 btime 3000 winc 0 binc 0 movestogo notanumber", "quit"});
    REQUIRE(contains(out_zero, "bestmove "));
    REQUIRE_FALSE(contains(out_zero, "bestmove 0000"));
    REQUIRE(contains(out_negative, "bestmove "));
    REQUIRE_FALSE(contains(out_negative, "bestmove 0000"));
    REQUIRE(contains(out_non_integer, "bestmove "));
    REQUIRE_FALSE(contains(out_non_integer, "bestmove 0000"));
}

TEST_CASE("uci: a malformed FEN is ignored, leaving the position at its prior value", "[uci]") {
    init_all();
    const std::string out =
        run_uci({"position fen not a real fen at all", "go depth 1", "quit"});
    // Malformed FEN is silently ignored, so the position stays at
    // run()'s initial default (the start position) -- bestmove should
    // still be a legal start-position move, not a crash or garbage output.
    const std::size_t pos_idx = out.find("bestmove ");
    REQUIRE(pos_idx != std::string::npos);
    const std::string move_str = out.substr(pos_idx + 9, 4);

    Position start = start_position();
    MoveList legal;
    generate_legal_moves(start, legal);
    bool found = false;
    for (int i = 0; i < legal.size(); ++i) {
        if (legal[i].to_uci().substr(0, 4) == move_str) {
            found = true;
            break;
        }
    }
    REQUIRE(found);
}

TEST_CASE("uci: unrecognized commands are silently ignored, not fatal", "[uci]") {
    init_all();
    const std::string out =
        run_uci({"thisisnotarealcommand", "setoption name Hash value 16", "isready", "quit"});
    REQUIRE(contains(out, "readyok"));
}

TEST_CASE("uci: 'ucinewgame' resets to the starting position", "[uci]") {
    init_all();
    const std::string out = run_uci(
        {"position startpos moves e2e4", "ucinewgame", "go depth 1", "quit"});
    const std::size_t pos_idx = out.find("bestmove ");
    REQUIRE(pos_idx != std::string::npos);
    const std::string move_str = out.substr(pos_idx + 9, 4);

    Position start = start_position();
    MoveList legal;
    generate_legal_moves(start, legal);
    bool found = false;
    for (int i = 0; i < legal.size(); ++i) {
        if (legal[i].to_uci().substr(0, 4) == move_str) {
            found = true;
            break;
        }
    }
    REQUIRE(found);
}

TEST_CASE("uci: a full self-play-style exchange (uci/isready/position/go, twice) works end to end", "[uci]") {
    init_all();
    // Each "go depth 1" is followed by an explicit "stop" before the
    // next "position" -- required now that `go` runs asynchronously
    // (ROADMAP.md Priority Fixes, 2026-09-22, item 1): `position`/
    // `ucinewgame` arriving while a `go` is still in flight and was
    // never `stop`ped is out-of-protocol and abandons that search
    // outright, discarding its `bestmove` (abandon_go()'s own doc
    // comment, src/uci/uci.cpp) -- exactly mirroring the identical,
    // pre-existing "always `stop` before a new `position` while
    // pondering" contract this same test would already have to follow
    // for `go ponder`. A real, compliant GUI always sends `stop` here
    // too; this test now does the same.
    const std::string out = run_uci({
        "uci",
        "isready",
        "ucinewgame",
        "position startpos",
        "go depth 1",
        "stop",
        "position startpos moves e2e4",
        "go depth 1",
        "stop",
        "quit",
    });
    REQUIRE(contains(out, "uciok"));
    REQUIRE(contains(out, "readyok"));
    // Two "go depth 1" calls should produce two "bestmove " lines.
    std::size_t count = 0;
    std::size_t idx = 0;
    while ((idx = out.find("bestmove ", idx)) != std::string::npos) {
        ++count;
        idx += 9;
    }
    REQUIRE(count == 2);
}

TEST_CASE("uci: with the opening book initialized (matching src/main.cpp's own real startup "
          "sequence), a bare 'position startpos' + 'go' answers immediately from book -- exact "
          "bestmove, no 'info depth' line at all",
          "[uci][book]") {
    init_all();
    nightwing::book::init_book();
    const std::string out = run_uci({"position startpos", "go depth 5", "quit"});

    // src/book/book.h's own tests/book_tests.cpp already confirms the
    // start position's book move is deterministically "e2e4" (the Ruy
    // Lopez line, listed first in book.cpp's curated_lines(), via
    // init_book()'s first-line-wins tie-break) -- this test's job is
    // specifically confirming uci.cpp's own handle_go() actually wires
    // that module in correctly end to end, not re-deriving which move
    // it is.
    REQUIRE(contains(out, "bestmove e2e4"));
    REQUIRE_FALSE(contains(out, "info depth"));
}
TEST_CASE("uci: 'uci' response advertises the Threads spin option with its documented bounds",
          "[uci][threads]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "option name Threads type spin default 1 min 1 max 1024"));
}

TEST_CASE("uci: 'setoption name Threads value N' followed by 'go' still returns a legal bestmove "
          "(num_threads actually reaches search_iterative_deepening without breaking anything)",
          "[uci][threads][smp]") {
    init_all();
    const std::string out =
        run_uci({"setoption name Threads value 4", "position startpos", "go depth 4", "quit"});
    const std::size_t pos_idx = out.find("bestmove ");
    REQUIRE(pos_idx != std::string::npos);
    const std::string move_str = out.substr(pos_idx + 9, 4);

    Position start = start_position();
    MoveList legal;
    generate_legal_moves(start, legal);
    bool found = false;
    for (int i = 0; i < legal.size(); ++i) {
        if (legal[i].to_uci().substr(0, 4) == move_str) {
            found = true;
            break;
        }
    }
    REQUIRE(found);
}

TEST_CASE("uci: 'setoption name Threads value 1' (the default) behaves exactly like never "
          "setting it at all -- both return a legal bestmove for the same position/depth",
          "[uci][threads]") {
    init_all();
    const std::string out_explicit =
        run_uci({"setoption name Threads value 1", "position startpos", "go depth 3", "quit"});
    const std::string out_default = run_uci({"position startpos", "go depth 3", "quit"});

    const std::size_t idx_explicit = out_explicit.find("bestmove ");
    const std::size_t idx_default = out_default.find("bestmove ");
    REQUIRE(idx_explicit != std::string::npos);
    REQUIRE(idx_default != std::string::npos);
    // Single-threaded search is fully deterministic (no Lazy SMP helper
    // threads racing on the TT) -- the same position/depth must produce
    // the exact same bestmove either way.
    REQUIRE(out_explicit.substr(idx_explicit, 13) == out_default.substr(idx_default, 13));
}

TEST_CASE("uci: an out-of-range 'setoption name Threads value ...' is clamped, not rejected -- "
          "'go' still returns a legal bestmove rather than crashing or hanging",
          "[uci][threads]") {
    init_all();
    // 0 is below kMinThreads (1); 999999999 is far above kMaxThreads
    // (1024) -- handle_setoption() clamps both rather than ignoring the
    // whole command, so neither should leave num_threads at some
    // stale/uninitialized value or cause search_iterative_deepening()
    // to try spawning an absurd thread count.
    const std::string out_low =
        run_uci({"setoption name Threads value 0", "position startpos", "go depth 3", "quit"});
    const std::string out_high = run_uci(
        {"setoption name Threads value 999999999", "position startpos", "go depth 3", "quit"});
    REQUIRE(contains(out_low, "bestmove "));
    REQUIRE_FALSE(contains(out_low, "bestmove 0000"));
    REQUIRE(contains(out_high, "bestmove "));
    REQUIRE_FALSE(contains(out_high, "bestmove 0000"));
}

TEST_CASE("uci: a malformed 'setoption' (missing value, non-integer value, unknown option name) "
          "is ignored -- a subsequent 'go' still works normally",
          "[uci][threads]") {
    init_all();
    const std::string out = run_uci({
        "setoption name Threads",                    // missing "value ..." entirely
        "setoption name Threads value notanumber",    // non-integer value
        "setoption name SomeOtherOption value 4",     // unrecognized option name
        "position startpos",
        "go depth 2",
        "quit",
    });
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'Threads' set via 'setoption' persists across 'ucinewgame' (an option, not game "
          "state)",
          "[uci][threads]") {
    init_all();
    // If ucinewgame incorrectly reset Threads back to 1, this would
    // still pass (1 is a valid thread count too) -- so this test's real
    // job is just confirming ucinewgame doesn't reject/crash on a
    // still-set Threads option, and that go afterward keeps working;
    // full internal-state confirmation that the value specifically
    // survives isn't independently observable via the UCI protocol
    // itself (no option-query command exists), matching this file's
    // Threads-clamping test above.
    const std::string out = run_uci(
        {"setoption name Threads value 3", "ucinewgame", "position startpos", "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

// --- Hash / Move Overhead (ROADMAP.md Phase 8, "Full UCI option set") ---
// Same test shapes as the Threads block above, applied to the two new
// options -- see src/uci/uci.cpp's kMinHashMB/kMaxHashMB and
// kMinMoveOverheadMs/kMaxMoveOverheadMs doc comments for the bounds
// rationale being checked here.

TEST_CASE("uci: 'uci' response advertises the Hash and Move Overhead spin options with their "
          "documented bounds",
          "[uci][hash][overhead]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "option name Hash type spin default 16 min 1 max 2048"));
    REQUIRE(contains(out, "option name Move Overhead type spin default 0 min 0 max 5000"));
}

TEST_CASE("uci: 'setoption name Hash value N' followed by 'go' still returns a legal bestmove "
          "(hash_size_mb actually reaches search_iterative_deepening without breaking anything)",
          "[uci][hash]") {
    init_all();
    const std::string out =
        run_uci({"setoption name Hash value 4", "position startpos", "go depth 4", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: an out-of-range 'setoption name Hash value ...' is clamped, not rejected -- 'go' "
          "still returns a legal bestmove rather than crashing or hanging",
          "[uci][hash]") {
    init_all();
    // 0 is below kMinHashMB (1); 99999999 is far above kMaxHashMB
    // (2048, i.e. 2 GiB as of the CI-driven fix in docs/DECISIONS.md,
    // 2026-09-05 -- originally 65536/64 GiB) -- handle_setoption()
    // clamps both rather than ignoring the
    // whole command or attempting an absurd allocation.
    const std::string out_low =
        run_uci({"setoption name Hash value 0", "position startpos", "go depth 3", "quit"});
    const std::string out_high =
        run_uci({"setoption name Hash value 99999999", "position startpos", "go depth 2", "quit"});
    REQUIRE(contains(out_low, "bestmove "));
    REQUIRE_FALSE(contains(out_low, "bestmove 0000"));
    REQUIRE(contains(out_high, "bestmove "));
    REQUIRE_FALSE(contains(out_high, "bestmove 0000"));
}

TEST_CASE("uci: 'setoption name Move Overhead value N' followed by a real 'go movetime' still "
          "returns a legal bestmove -- the overhead is actually subtracted from the search's time "
          "budget, not silently dropped",
          "[uci][overhead]") {
    init_all();
    // With a 500ms movetime and a 400ms overhead, the search should be
    // budgeted only ~100ms -- not independently timed here (this file's
    // existing 'go movetime'/'go wtime' tests don't assert timing either,
    // since real wall-clock assertions are inherently a little flaky),
    // but this at least confirms the option is accepted, reaches the
    // search path, and a legal move still comes back rather than a
    // crash/hang from an over-aggressive (near-zero) effective budget.
    const std::string out = run_uci({"setoption name Move Overhead value 400", "position startpos",
                                      "go movetime 500", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: an out-of-range 'setoption name Move Overhead value ...' is clamped, not "
          "rejected -- 'go' still returns a legal bestmove",
          "[uci][overhead]") {
    init_all();
    // -50 is below kMinMoveOverheadMs (0); 999999 is far above
    // kMaxMoveOverheadMs (5000).
    const std::string out_low = run_uci({"setoption name Move Overhead value -50",
                                          "position startpos", "go depth 3", "quit"});
    const std::string out_high = run_uci({"setoption name Move Overhead value 999999",
                                           "position startpos", "go movetime 200", "quit"});
    REQUIRE(contains(out_low, "bestmove "));
    REQUIRE_FALSE(contains(out_low, "bestmove 0000"));
    REQUIRE(contains(out_high, "bestmove "));
    REQUIRE_FALSE(contains(out_high, "bestmove 0000"));
}

TEST_CASE("uci: a malformed 'setoption' for Hash/Move Overhead (missing value, non-integer "
          "value) is ignored -- a subsequent 'go' still works normally",
          "[uci][hash][overhead]") {
    init_all();
    const std::string out = run_uci({
        "setoption name Hash",                       // missing "value ..." entirely
        "setoption name Hash value notanumber",       // non-integer value
        "setoption name Move Overhead value notanumber", // non-integer value
        "position startpos",
        "go depth 2",
        "quit",
    });
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'Hash' and 'Move Overhead' set via 'setoption' persist across 'ucinewgame' (an "
          "option, not game state)",
          "[uci][hash][overhead]") {
    init_all();
    const std::string out =
        run_uci({"setoption name Hash value 8", "setoption name Move Overhead value 50",
                  "ucinewgame", "position startpos", "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

// --- MultiPV (ROADMAP.md Phase 8, "Full UCI option set" -- the last
// sub-item, completing this bullet) ---

TEST_CASE("uci: 'uci' response advertises the MultiPV spin option with its documented bounds",
          "[uci][multipv]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "option name MultiPV type spin default 1 min 1 max 256"));
}

TEST_CASE("uci: every 'info' line always includes a 'multipv' token, even at the default MultiPV "
          "of 1 -- matches the convention several established engines already follow",
          "[uci][multipv]") {
    init_all();
    // "moves g1h3" (not bare "position startpos"): sidesteps the
    // opening book (src/book/book.h) exactly like this file's other
    // pre-existing search-content tests already do (e.g. this file's
    // own "'position startpos moves ...' applies the moves before
    // searching" test above) -- a bare "position startpos" would
    // silently answer from book once ANY earlier test in the same
    // process has called book::init_book() (this file's own dedicated
    // book test does exactly that), skipping search--and therefore
    // "info"/"multipv" output--entirely. Confirmed directly: this
    // exact test (and two siblings below) failed only when run as part
    // of the FULL suite, never in isolation, before this fix.
    const std::string out = run_uci({"position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out, "info depth 1 seldepth 1 multipv 1 score "));
    REQUIRE(contains(out, "info depth 2 seldepth "));
    REQUIRE(contains(out, "multipv 1 score "));
}

TEST_CASE("uci: 'setoption name MultiPV value N' followed by 'go' emits N distinct 'multipv' "
          "lines per depth, ranked 1..N, and 'bestmove' still names exactly one legal move",
          "[uci][multipv]") {
    init_all();
    // "moves g1h3": see the previous test's own comment on why bare
    // "position startpos" isn't safe to use here.
    const std::string out = run_uci(
        {"setoption name MultiPV value 3", "position startpos moves g1h3", "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
    // Every completed depth (1, 2, 3) should report exactly 3 multipv
    // lines: "multipv 1", "multipv 2", "multipv 3" once each per depth.
    REQUIRE(count_occurrences(out, "multipv 1") == 3);
    REQUIRE(count_occurrences(out, "multipv 2") == 3);
    REQUIRE(count_occurrences(out, "multipv 3") == 3);
    REQUIRE(count_occurrences(out, "multipv 4") == 0);
}

TEST_CASE("uci: MultiPV 'info' lines report a genuine, nonzero 'time'/'nps' -- filed and fixed "
          "2026-09-24, \"search_iterative_deepening_multipv() never set elapsed_ms on any line's "
          "own SearchResult\" (docs/DECISIONS.md, 2026-09-26 (5))",
          "[uci][multipv][info]") {
    init_all();
    // `go movetime 100`, not a fixed depth -- same hardware-speed
    // independence rationale as this file's own single-line `nps` test
    // above, which flaked on real CI for the identical reason before
    // being fixed the same way.
    const std::string out = run_uci({"setoption name MultiPV value 2",
                                      "position startpos moves g1h3", "go movetime 100", "quit"});
    REQUIRE(contains(out, "multipv 1"));
    REQUIRE(contains(out, "multipv 2"));
    // Before this fix, every MultiPV line's own `elapsed_ms` stayed at
    // its default-constructed 0 forever -- `nps` never appearing at
    // all, no matter how long the search ran overall. `nps` appearing
    // ANYWHERE in a 100ms-movetime run's output is enough to confirm
    // the fix: SOME later depth necessarily accumulates enough
    // cumulative elapsed time to clear the `elapsed_ms > 0` bar
    // (emit_info()'s own doc comment) before the movetime deadline is
    // reached, even though an early, still-sub-millisecond depth can
    // legitimately show `time 0`/no `nps` too, same as the single-line
    // path's own documented behavior -- this test isn't asserting every
    // line clears that bar, only that the fix makes it POSSIBLE for any
    // MultiPV line to.
    REQUIRE(contains(out, "nps "));
}

TEST_CASE("uci: an out-of-range 'setoption name MultiPV value ...' is clamped, not rejected -- "
          "'go' still returns a legal bestmove",
          "[uci][multipv]") {
    init_all();
    // "moves g1h3": see the "every 'info' line..." test's own comment
    // above on why bare "position startpos" isn't safe here -- this
    // exact test was one of the two that actually failed (real,
    // reproduced full-suite failure, not hypothetical) before this fix.
    // 0 is below kMinMultiPV (1); 99999 is far above kMaxMultiPV (256).
    const std::string out_low = run_uci(
        {"setoption name MultiPV value 0", "position startpos moves g1h3", "go depth 2", "quit"});
    const std::string out_high = run_uci({"setoption name MultiPV value 99999",
                                           "position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out_low, "bestmove "));
    REQUIRE_FALSE(contains(out_low, "bestmove 0000"));
    REQUIRE(contains(out_high, "bestmove "));
    REQUIRE_FALSE(contains(out_high, "bestmove 0000"));
    // This position still has on the order of 20 legal moves; a request
    // of 99999 is capped at the actual legal move count -- confirm at
    // least SOME multipv lines beyond 1 came back, without hardcoding
    // the exact count (search_iterative_deepening()'s own capping logic
    // already has dedicated unit-level coverage in
    // tests/search_tests.cpp).
    REQUIRE(contains(out_high, "multipv 2"));
}

TEST_CASE("uci: a malformed 'setoption' for MultiPV (missing value, non-integer value) is "
          "ignored -- a subsequent 'go' still works normally",
          "[uci][multipv]") {
    init_all();
    const std::string out = run_uci({
        "setoption name MultiPV",                 // missing "value ..." entirely
        "setoption name MultiPV value notanumber", // non-integer value
        "position startpos",
        "go depth 2",
        "quit",
    });
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'MultiPV' set via 'setoption' persists across 'ucinewgame' (an option, not game "
          "state)",
          "[uci][multipv]") {
    init_all();
    // "moves g1h3" (after ucinewgame, not before -- ucinewgame resets
    // the position, so the moves have to come after it here): see the
    // "every 'info' line..." test's own comment above on why bare
    // "position startpos" isn't safe -- this exact test was the other
    // of the two that actually failed (real, reproduced full-suite
    // failure) before this fix.
    const std::string out = run_uci({"setoption name MultiPV value 2", "ucinewgame",
                                      "position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE(contains(out, "multipv 2"));
}

TEST_CASE("uci: 'MultiPV' > 1 during pondering doesn't crash or hang -- pondering's own search "
          "call deliberately ignores MultiPV (this file's own header comment / run()'s own "
          "MultiPV state-variable comment), but setting it beforehand must still behave safely",
          "[uci][multipv]") {
    init_all();
    const std::string out =
        run_uci({"setoption name MultiPV value 4", "position startpos",
                  "go ponder wtime 5000 btime 5000 winc 0 binc 0", "stop", "quit"});
    // Pondering suppresses 'bestmove' unless a real ponderhit converts
    // it (this file's existing pondering tests already cover that
    // distinction in depth) -- this test's only job is confirming
    // MultiPV > 1 doesn't crash/hang the ponder path, so a clean 'quit'
    // completing at all (run_uci() returning) is itself the assertion;
    // REQUIRE(true) makes that explicit rather than leaving the test
    // body looking accidentally empty.
    REQUIRE(true);
    (void)out;
}

// --- Skill Level (ROADMAP.md Phase 8, "Skill level / strength
// limiting (optional, for practice/handicap play)" -- src/search/
// skill.h has the full design) ---

TEST_CASE("uci: 'uci' response advertises the Skill Level spin option with its documented bounds",
          "[uci][skill]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "option name Skill Level type spin default 20 min 0 max 20"));
}

TEST_CASE("uci: explicitly setting 'Skill Level' to its own default (20) behaves EXACTLY like "
          "never touching the option at all -- identical bestmove, same fixed depth, same "
          "position",
          "[uci][skill]") {
    init_all();
    // "moves g1h3": sidesteps the opening book, same rationale as the
    // MultiPV tests above (this file's own comment on that block's
    // first test). Depth 4, single-threaded, no time budget at all
    // (bare "go depth") -- search::search_iterative_deepening() is
    // fully deterministic under those conditions, so an identical
    // bestmove between the two runs is a genuine confirmation that
    // "Skill Level 20" draws nothing from skill_rng and changes nothing
    // about which move gets chosen (search::pick_skill_move()'s own
    // doc comment, search/skill.h) -- not just a plausible-looking
    // coincidence.
    const std::string out_default =
        run_uci({"position startpos moves g1h3", "go depth 4", "quit"});
    const std::string out_explicit_20 =
        run_uci({"setoption name Skill Level value 20", "position startpos moves g1h3",
                  "go depth 4", "quit"});

    const std::string bestmove_prefix = "bestmove ";
    const std::size_t default_pos = out_default.rfind(bestmove_prefix);
    const std::size_t explicit_pos = out_explicit_20.rfind(bestmove_prefix);
    REQUIRE(default_pos != std::string::npos);
    REQUIRE(explicit_pos != std::string::npos);
    REQUIRE(out_default.substr(default_pos) == out_explicit_20.substr(explicit_pos));
}

TEST_CASE("uci: a limited 'Skill Level' still returns a legal, non-null bestmove, and the "
          "engine's own 'info' lines still report genuine multi-line analysis even though the "
          "'MultiPV' option itself was never touched",
          "[uci][skill]") {
    init_all();
    // "moves g1h3": same book-avoidance rationale as above. Skill Level
    // 0 (the weakest setting) with 'MultiPV' left at its own default
    // (1): search::skill_search_multipv() (search/skill.h) should still
    // silently request several internal lines, so the SAME "info depth
    // ... multipv N ..." reporting the MultiPV tests above already
    // confirm should appear here too, purely as a side effect of skill
    // limiting being active -- this is the exact, deliberately-chosen
    // "info lines stay genuine, only bestmove is ever affected" design
    // (src/search/skill.h's own header comment; this file's own
    // handle_go() doc comment).
    const std::string out = run_uci(
        {"setoption name Skill Level value 0", "position startpos moves g1h3", "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
    REQUIRE(contains(out, "multipv 2")); // kSkillSearchMultiPv (8) >> the untouched MultiPV of 1.
}

TEST_CASE("uci: an out-of-range 'setoption name Skill Level value ...' is clamped, not "
          "rejected -- 'go' still returns a legal bestmove",
          "[uci][skill]") {
    init_all();
    // -5 is below kMinSkillLevel (0); 999 is far above kMaxSkillLevel (20).
    const std::string out_low = run_uci(
        {"setoption name Skill Level value -5", "position startpos moves g1h3", "go depth 2", "quit"});
    const std::string out_high = run_uci(
        {"setoption name Skill Level value 999", "position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out_low, "bestmove "));
    REQUIRE_FALSE(contains(out_low, "bestmove 0000"));
    REQUIRE(contains(out_high, "bestmove "));
    REQUIRE_FALSE(contains(out_high, "bestmove 0000"));
}

TEST_CASE("uci: a malformed 'setoption' for Skill Level (missing value, non-integer value) is "
          "ignored -- a subsequent 'go' still works normally",
          "[uci][skill]") {
    init_all();
    const std::string out = run_uci({
        "setoption name Skill Level",                 // missing "value ..." entirely
        "setoption name Skill Level value notanumber", // non-integer value
        "position startpos",
        "go depth 2",
        "quit",
    });
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'Skill Level' set via 'setoption' persists across 'ucinewgame' (an option, not "
          "game state)",
          "[uci][skill]") {
    init_all();
    const std::string out = run_uci({"setoption name Skill Level value 5", "ucinewgame",
                                      "position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: an opening-book hit is answered from book regardless of 'Skill Level' -- a book "
          "move has no MultiPV alternatives for skill limiting to weigh in the first place "
          "(handle_go()'s own doc comment)",
          "[uci][skill][book]") {
    init_all();
    nightwing::book::init_book();
    const std::string out = run_uci(
        {"setoption name Skill Level value 0", "position startpos", "go depth 5", "quit"});
    REQUIRE(contains(out, "bestmove e2e4")); // Same deterministic book move as this file's own
                                              // dedicated (non-skill) book test above.
    REQUIRE_FALSE(contains(out, "info depth"));
}

// --- Contempt (ROADMAP.md Phase 8, "Contempt / draw score adjustment
// (optional)" -- src/search/search.h's own search_iterative_deepening()
// doc comment on `contempt_cp` has the full design) ---

TEST_CASE("uci: 'uci' response advertises the Contempt spin option with its documented bounds",
          "[uci][contempt]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "option name Contempt type spin default 0 min -100 max 100"));
}

TEST_CASE("uci: explicitly setting 'Contempt' to its own default (0) behaves EXACTLY like never "
          "touching the option at all -- identical bestmove and score, same fixed depth, same "
          "position",
          "[uci][contempt]") {
    init_all();
    const std::string out_default =
        run_uci({"position startpos moves g1h3", "go depth 4", "quit"});
    const std::string out_explicit_zero =
        run_uci({"setoption name Contempt value 0", "position startpos moves g1h3", "go depth 4",
                  "quit"});

    const std::string bestmove_prefix = "bestmove ";
    const std::size_t default_pos = out_default.rfind(bestmove_prefix);
    const std::size_t explicit_pos = out_explicit_zero.rfind(bestmove_prefix);
    REQUIRE(default_pos != std::string::npos);
    REQUIRE(explicit_pos != std::string::npos);
    REQUIRE(out_default.substr(default_pos) == out_explicit_zero.substr(explicit_pos));
}

TEST_CASE("uci: a nonzero 'Contempt' still returns a legal, non-null bestmove", "[uci][contempt]") {
    init_all();
    const std::string out_positive = run_uci(
        {"setoption name Contempt value 50", "position startpos moves g1h3", "go depth 3", "quit"});
    const std::string out_negative = run_uci(
        {"setoption name Contempt value -50", "position startpos moves g1h3", "go depth 3", "quit"});
    REQUIRE(contains(out_positive, "bestmove "));
    REQUIRE_FALSE(contains(out_positive, "bestmove 0000"));
    REQUIRE(contains(out_negative, "bestmove "));
    REQUIRE_FALSE(contains(out_negative, "bestmove 0000"));
}

TEST_CASE("uci: an out-of-range 'setoption name Contempt value ...' is clamped, not rejected -- "
          "'go' still returns a legal bestmove",
          "[uci][contempt]") {
    init_all();
    // -500 is below kMinContemptCp (-100); 500 is above kMaxContemptCp (100).
    const std::string out_low = run_uci(
        {"setoption name Contempt value -500", "position startpos moves g1h3", "go depth 2", "quit"});
    const std::string out_high = run_uci(
        {"setoption name Contempt value 500", "position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out_low, "bestmove "));
    REQUIRE_FALSE(contains(out_low, "bestmove 0000"));
    REQUIRE(contains(out_high, "bestmove "));
    REQUIRE_FALSE(contains(out_high, "bestmove 0000"));
}

TEST_CASE("uci: a malformed 'setoption' for Contempt (missing value, non-integer value) is "
          "ignored -- a subsequent 'go' still works normally",
          "[uci][contempt]") {
    init_all();
    const std::string out = run_uci({
        "setoption name Contempt",                 // missing "value ..." entirely
        "setoption name Contempt value notanumber", // non-integer value
        "position startpos",
        "go depth 2",
        "quit",
    });
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'Contempt' set via 'setoption' persists across 'ucinewgame' (an option, not "
          "game state)",
          "[uci][contempt]") {
    init_all();
    const std::string out = run_uci({"setoption name Contempt value 30", "ucinewgame",
                                      "position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

// --- Ponder option advertisement (ROADMAP.md Phase 8, "Pondering —
// protocol side"; pondering ITSELF has been fully implemented and
// tested since Session 75/76 -- tests/pondering_tests.cpp -- this is
// only the option advertisement/acceptance) ---

TEST_CASE("uci: 'uci' response advertises the Ponder check option, default true", "[uci][ponder]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "option name Ponder type check default true"));
}

TEST_CASE("uci: 'setoption name Ponder value false/true' is accepted without error and doesn't "
          "disable actual pondering support -- 'go ponder' still works exactly as before "
          "regardless of this option's value (this option deliberately has no behavioral "
          "effect -- handle_setoption()'s own doc comment)",
          "[uci][ponder]") {
    init_all();
    // "value false" first: if this incorrectly disabled pondering
    // internally, the subsequent 'go ponder'/'ponderhit' below would
    // either hang (never producing a 'bestmove') or behave like an
    // ordinary synchronous 'go' -- neither is being asserted directly
    // here since tests/pondering_tests.cpp already covers the full
    // ponder/ponderhit timing contract in depth; this test's own job is
    // just confirming the setoption call itself, and a subsequent
    // ordinary go, both still work normally either way.
    const std::string out_after_false =
        run_uci({"setoption name Ponder value false", "position startpos moves g1h3", "go depth 2",
                  "quit"});
    const std::string out_after_true =
        run_uci({"setoption name Ponder value true", "position startpos moves g1h3", "go depth 2",
                  "quit"});
    REQUIRE(contains(out_after_false, "bestmove "));
    REQUIRE_FALSE(contains(out_after_false, "bestmove 0000"));
    REQUIRE(contains(out_after_true, "bestmove "));
    REQUIRE_FALSE(contains(out_after_true, "bestmove 0000"));
}

TEST_CASE("uci: an ordinary 'go' with a real PV emits a 'ponder' move alongside 'bestmove' "
          "(ROADMAP.md Priority Fixes, 2026-09-22, item 3 -- finding 4)",
          "[uci][ponder]") {
    init_all();
    // "moves g1h3": the same non-bare-startpos convention this file's
    // MultiPV tests above already use, and depth 4 (rather than a
    // shallower depth) to comfortably give the reconstructed PV
    // (SearchResult::pv, search.h) at least 2 entries in the ordinary
    // (non-skill-limited, multi_pv==1) case this test exercises.
    const std::string out =
        run_uci({"position startpos moves g1h3", "go depth 4", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
    REQUIRE(contains(out, " ponder "));
}

TEST_CASE("uci: a 'ponderhit'-converted search also emits a 'ponder' move alongside its own "
          "'bestmove' -- the second of the two 'bestmove' call sites ponder_move_for() (uci.cpp) "
          "feeds",
          "[uci][ponder][pondering]") {
    init_all();
    // Same wtime/btime=1000 -> 50ms watchdog-delay convention as
    // pondering_tests.cpp's own "'go ponder' followed by 'ponderhit' "
    // ... test -- see that test's own comment for why run_uci()
    // returning at all already guarantees the watchdog fired and
    // 'bestmove' was printed before this assertion runs.
    const std::string out = run_uci({"position startpos moves g1h3",
                                      "go ponder wtime 1000 btime 1000 winc 0 binc 0", "ponderhit",
                                      "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
    REQUIRE(contains(out, " ponder "));
}

TEST_CASE("uci: 'go' at a position one move from checkmate never emits a 'ponder' token -- "
          "ponder_move_for() (uci.cpp) returns a null move (fewer than 2 PV entries) rather than "
          "'ponder 0000'",
          "[uci][ponder]") {
    init_all();
    // Fool's mate setup: after 1.f3 e5 2.g4, Black has Qh4# available --
    // the PV's own best_move (Qh4#) ends the game, so there is no
    // reply to ponder on at all.
    const std::string out =
        run_uci({"position startpos moves f2f3 e7e5 g2g4", "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, " ponder "));
}

// --- `bench` command (ROADMAP.md Phase 8, "`bench` command") ---
// The actual CLI-argument path (`./nightwing bench`, src/main.cpp) is
// its own separate translation unit (a distinct `main()`) and isn't
// reachable through this file's own uci::run()-based test harness --
// it was verified directly, manually, by running the compiled binary
// in this development sandbox (real output, not hypothetical: matched
// this file's own [bench]-tagged test's total exactly). These tests
// cover the OTHER entry point instead: `bench` typed as an ordinary
// UCI command at the interactive prompt, which uci::run() dispatches to
// the exact same uci::run_bench() the CLI path calls -- so this is
// genuine, not partial, coverage of the shared implementation both
// paths actually run.

TEST_CASE("uci: 'bench' command prints per-position lines and a final 'Nodes searched' summary "
          "line",
          "[uci][bench]") {
    init_all();
    const std::string out = run_uci({"bench 6", "quit"});
    REQUIRE(contains(out, "startpos: depth 6 nodes "));
    REQUIRE(contains(out, "kiwipete: depth 6 nodes "));
    REQUIRE(contains(out, "quiet_middlegame: depth 6 nodes "));
    REQUIRE(contains(out, "endgame_mate_in_3: depth 6 nodes "));
    REQUIRE(contains(out, "Total time (ms) : "));
    REQUIRE(contains(out, "Nodes searched  : "));
    REQUIRE(contains(out, "Nodes/second    : "));
}

TEST_CASE("uci: 'bench' command's reported total node count matches an independent computation "
          "over the same shared position set (src/bench_positions.h) -- not a hardcoded, "
          "potentially-stale expected value",
          "[uci][bench]") {
    init_all();
    const std::string out = run_uci({"bench 6", "quit"});

    // Independently reproduce what run_bench() itself should have
    // computed, using the SAME shared header both consume
    // (src/bench_positions.h) -- if a future session changes
    // kBenchDepth/kBenchPositions, this test's own expectation moves
    // with it automatically rather than needing a hand-updated magic
    // number.
    std::uint64_t expected_total = 0;
    for (const auto& bench_pos : nightwing::bench::kBenchPositions) {
        nightwing::board::Position pos = nightwing::board::parse_fen(bench_pos.fen);
        const nightwing::search::SearchResult result =
            nightwing::search::search_fixed_depth(pos, nightwing::bench::kBenchDepth);
        expected_total += result.nodes;
    }

    REQUIRE(contains(out, "Nodes searched  : " + std::to_string(expected_total)));
}

TEST_CASE("uci: 'bench <depth>' searches every shared position to that depth and its total "
          "matches an independent computation at the same depth",
          "[uci][bench]") {
    init_all();
    const std::string out = run_uci({"bench 2", "quit"});
    REQUIRE(contains(out, "startpos: depth 2 nodes "));
    REQUIRE(contains(out, "kiwipete: depth 2 nodes "));
    REQUIRE_FALSE(contains(out, "depth 6 nodes "));

    std::uint64_t expected_total = 0;
    for (const auto& bench_pos : nightwing::bench::kBenchPositions) {
        nightwing::board::Position pos = nightwing::board::parse_fen(bench_pos.fen);
        expected_total += nightwing::search::search_fixed_depth(pos, 2).nodes;
    }
    REQUIRE(contains(out, "Nodes searched  : " + std::to_string(expected_total)));
}

TEST_CASE("uci: 'bench' followed by an ordinary 'go' still works normally -- bench doesn't leave "
          "the engine in a bad state",
          "[uci][bench]") {
    init_all();
    const std::string out =
        run_uci({"bench 2", "position startpos moves g1h3", "go depth 2", "quit"});
    REQUIRE(contains(out, "Nodes searched  : "));
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: 'info' lines include 'seldepth', 'time', 'nps', and 'hashfull' -- ROADMAP.md "
          "Priority Fixes (2026-09-22), item 5b (finding 9)",
          "[uci][info]") {
    init_all();
    // `go movetime <n>` (this test file's own `movetime` tests below
    // already exercise the same option), NOT `go depth 3` -- filed and
    // fixed 2026-09-26 (docs/DECISIONS.md, 2026-09-26 (5)) after this
    // exact test flaked on real CI (both macOS Release and, separately,
    // Windows Release): `go depth 3` from the startpos is fast enough
    // on sufficiently quick hardware to legitimately complete within
    // the same millisecond it started, at which point `nps` (needing
    // `elapsed_ms > 0` to avoid a divide-by-zero -- emit_info()'s own
    // doc comment) is correctly, deliberately omitted -- a real,
    // intentional design point, not a bug, that made the FIXED depth
    // this test used to request an unreliable way to test it. `go
    // movetime 100` instead keeps the search running (checking its own
    // deadline between iterations, same iterative-deepening loop every
    // other `go`-with-a-time-budget already uses) until approximately
    // 100ms of wall-clock time has actually elapsed, independent of how
    // fast the hardware is -- the only way this could still legitimately
    // omit `nps` is a position where even the mandatory depth-1
    // iteration alone already exceeds the deadline before any depth-2
    // check ever happens, which a normal, non-terminal opening position
    // (this test's own `startpos moves g1h3`) is nowhere close to.
    const std::string out = run_uci({"position startpos moves g1h3", "go movetime 100", "quit"});
    REQUIRE(contains(out, "seldepth "));
    REQUIRE(contains(out, " time "));
    REQUIRE(contains(out, "hashfull "));
    REQUIRE(contains(out, "nps "));
}

TEST_CASE("uci: 'go nodes <n>' caps the search well short of what an unbounded 'go depth <d>' "
          "would take -- ROADMAP.md Priority Fixes (2026-09-22), item 5b (finding 9)",
          "[uci][go][nodes]") {
    init_all();
    // Kiwipete (a real, tactically rich middlegame position, and NOT an
    // opening-book position -- a book-known position such as the
    // 1.e4 e5 2.Nf3 Nc6 FEN this test previously used silently answers
    // from book, with no search and no "info" line, once any earlier
    // test in the SAME process has called book::init_book(): see this
    // file's own MultiPV test comment on the identical trap; this test
    // failed only when the test binary was run directly rather than
    // via ctest's one-process-per-case isolation, verification report
    // 2026-09-27). Same rationale as this project's
    // search-layer max_nodes test (tests/search_tests.cpp) -- a position
    // where depth 15 unbounded would take many tens of thousands of
    // nodes, so a small node cap actually being enforced is
    // demonstrated, not merely consistent with a trivially-short search
    // anyway.
    const std::string out =
        run_uci({"position fen r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
                  "go depth 15 nodes 1000", "quit"});
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));

    // Pull the LAST "nodes " value reported (the final, most complete
    // iteration) and confirm it's well below what an unbounded depth-15
    // search on this position would need.
    std::size_t search_from = out.rfind("nodes ");
    REQUIRE(search_from != std::string::npos);
    search_from += std::string("nodes ").size();
    const std::size_t end = out.find(' ', search_from);
    const std::uint64_t reported_nodes =
        std::stoull(out.substr(search_from, end - search_from));
    REQUIRE(reported_nodes < 10000);
}

TEST_CASE("uci: 'go searchmoves <m>' restricts 'bestmove' to the listed move -- ROADMAP.md "
          "Priority Fixes (2026-09-22), item 5b (finding 9)",
          "[uci][go][searchmoves]") {
    init_all();
    // After 1.Nh3 (deliberately off-book -- a bare "position startpos"
    // silently answers from book once any earlier test in the same
    // process has called book::init_book(), skipping search entirely;
    // this test failed only under direct-binary runs for exactly that
    // reason, verification report 2026-09-27), h7h5 is legal but a
    // deliberately weak, unusual reply -- an unrestricted search would
    // essentially never pick it on its own merits, making this the
    // strongest possible confirmation that `searchmoves` is the reason
    // it was played, not a coincidence.
    const std::string out =
        run_uci({"position startpos moves g1h3", "go depth 4 searchmoves h7h5", "quit"});
    REQUIRE(contains(out, "bestmove h7h5"));
}

TEST_CASE("uci: 'go mate <n>' is accepted and parsed, not silently dropped -- ROADMAP.md "
          "Priority Fixes (2026-09-22), item 5b (finding 9)",
          "[uci][go][mate]") {
    init_all();
    // Same bare-king mate-in-1 FEN as this project's mate-vs-fifty-move
    // regression test (tests/search_tests.cpp) -- `go mate 1` is
    // implemented as a depth-2-ply ceiling (compute_search_budget()'s
    // own doc comment on this design choice), comfortably enough to
    // find this mate-in-1 and report it correctly, confirming the token
    // is actually consumed as a depth-driving option rather than
    // ignored (the pre-fix behavior, which would fall through to
    // "go" with no sub-options at all -- an unbounded, infinite-style
    // search that would never reach 'quit' on its own within this
    // test's own timeout).
    const std::string out =
        run_uci({"position fen 7k/5K2/8/8/8/8/8/6Q1 w - - 0 1", "go mate 1", "quit"});
    REQUIRE(contains(out, "score mate 1"));
    REQUIRE(contains(out, "bestmove "));
}

TEST_CASE("uci: a 'position ... moves' list with an illegal move partway through reports an "
          "'info string' diagnostic instead of failing silently -- ROADMAP.md Priority Fixes "
          "(2026-09-22), item 5b (finding 9)",
          "[uci][position]") {
    init_all();
    // e2e4 (legal), e7e5 (legal), then e2e4 again -- illegal the second
    // time, since the e2 pawn already moved. apply_uci_moves() stops
    // there (its own pre-existing, deliberate robustness behavior --
    // this test isn't about changing that), so the position ends up
    // exactly as it did before this fix: after 1.e4 e5. What's new is
    // the diagnostic.
    const std::string out = run_uci(
        {"position startpos moves e2e4 e7e5 e2e4", "go depth 1", "quit"});
    REQUIRE(contains(out, "info string position: stopped after 2 of 3 moves"));
    REQUIRE(contains(out, "e2e4"));
    // The position itself is still usable afterward -- a real search
    // still runs and reports a legal bestmove, not a crash or an empty
    // response.
    REQUIRE(contains(out, "bestmove "));
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: a 'position ... moves' list with every move legal reports NO 'info string' "
          "diagnostic -- the new reporting in the previous test doesn't fire on ordinary input",
          "[uci][position]") {
    init_all();
    const std::string out =
        run_uci({"position startpos moves e2e4 e7e5", "go depth 1", "quit"});
    REQUIRE_FALSE(contains(out, "info string position:"));
}

// ---------------------------------------------------------------------------
// OwnBook UCI option (ROADMAP.md's "OwnBook UCI option" item,
// docs/DECISIONS.md 2026-10-02 (2)). Each case calls init_book() itself:
// every TEST_CASE is its own process (init_all()'s own doc comment).
// ---------------------------------------------------------------------------

TEST_CASE("uci: 'uci' advertises 'OwnBook' as a check option defaulting to true", "[uci][ownbook]") {
    init_all();
    const std::string out = run_uci({"uci", "quit"});
    REQUIRE(contains(out, "option name OwnBook type check default true"));
}

TEST_CASE("uci: by default (OwnBook never set), a book-covered startpos 'go' answers from the "
          "book -- 'bestmove' with no 'info' lines",
          "[uci][ownbook]") {
    init_all();
    nightwing::book::init_book();
    const std::string out = run_uci({"position startpos", "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove e2e4"));
    REQUIRE_FALSE(contains(out, "info depth"));
}

TEST_CASE("uci: 'setoption name OwnBook value true' behaves exactly like the default", "[uci][ownbook]") {
    init_all();
    nightwing::book::init_book();
    const std::string out = run_uci(
        {"setoption name OwnBook value true", "position startpos", "go depth 3", "quit"});
    REQUIRE(contains(out, "bestmove e2e4"));
    REQUIRE_FALSE(contains(out, "info depth"));
}

TEST_CASE("uci: 'setoption name OwnBook value false' makes a book-covered startpos 'go' run a "
          "real search ('info depth' lines, then a legal bestmove)",
          "[uci][ownbook]") {
    init_all();
    nightwing::book::init_book();
    const std::string out = run_uci(
        {"setoption name OwnBook value false", "position startpos", "go depth 3", "quit"});
    REQUIRE(contains(out, "info depth 1 "));
    REQUIRE(contains(out, "info depth 3 "));
    const std::size_t info_idx = out.find("info depth");
    const std::size_t best_idx = out.find("bestmove ");
    REQUIRE(best_idx != std::string::npos);
    REQUIRE(info_idx < best_idx);
    REQUIRE_FALSE(contains(out, "bestmove 0000"));
}

TEST_CASE("uci: OwnBook value is matched case-insensitively and can be switched back on",
          "[uci][ownbook]") {
    init_all();
    nightwing::book::init_book();
    const std::string off = run_uci(
        {"setoption name OwnBook value FALSE", "position startpos", "go depth 2", "quit"});
    REQUIRE(contains(off, "info depth"));
    const std::string on = run_uci({"setoption name OwnBook value false",
                                    "setoption name OwnBook value True", "position startpos",
                                    "go depth 2", "quit"});
    REQUIRE(contains(on, "bestmove e2e4"));
    REQUIRE_FALSE(contains(on, "info depth"));
}

TEST_CASE("uci: a malformed OwnBook value is ignored, leaving the previous setting unchanged",
          "[uci][ownbook]") {
    init_all();
    nightwing::book::init_book();
    // Default (on) stays on after a garbage value ...
    const std::string still_on = run_uci(
        {"setoption name OwnBook value maybe", "position startpos", "go depth 2", "quit"});
    REQUIRE(contains(still_on, "bestmove e2e4"));
    REQUIRE_FALSE(contains(still_on, "info depth"));
    // ... and an explicit off stays off after one.
    const std::string still_off =
        run_uci({"setoption name OwnBook value false", "setoption name OwnBook value 42",
                 "position startpos", "go depth 2", "quit"});
    REQUIRE(contains(still_off, "info depth"));
}

TEST_CASE("uci: OwnBook survives 'ucinewgame' (session-lifetime option, like every other)",
          "[uci][ownbook]") {
    init_all();
    nightwing::book::init_book();
    const std::string out = run_uci({"setoption name OwnBook value false", "ucinewgame",
                                     "position startpos", "go depth 2", "quit"});
    REQUIRE(contains(out, "info depth"));
}

// ---------------------------------------------------------------------------
// External review batch 1 (2026-10-18; docs/DECISIONS.md 2026-10-18 (7)):
// FEN legality reporting, `go movetime 0`, and `quit` during a bounded
// search. Kiwipete is used wherever a search must really run, because the
// start position is answered from the opening book without searching.
// ---------------------------------------------------------------------------

namespace {
constexpr const char* kKiwipeteFen = "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1";
} // namespace

TEST_CASE("uci: an illegal 'position fen' reports 'info string invalid FEN:' and does not crash",
          "[uci][fen]") {
    init_all();
    const char* bad_fens[] = {
        "8/8/8/8/8/8/8/8 w - - 0 1",                // no kings
        "4k3/8/8/8/8/8/8/8 w - - 0 1",              // white king missing
        "8/8/8/8/8/8/8/4K3 w - - 0 1",              // black king missing
        "8/8/8/3kK3/8/8/8/8 w - - 0 1",             // adjacent kings
        "4k3/8/8/8/8/8/8/4K3 w K - 0 1",            // castling right without a rook
        "4k3/4R3/8/8/8/8/8/4K3 w - - 0 1",          // side not to move is in check
    };
    for (const char* fen : bad_fens) {
        const std::string out = run_uci({std::string("position fen ") + fen, "go depth 1"});
        INFO(fen);
        REQUIRE(contains(out, "info string invalid FEN:"));
    }
}

TEST_CASE("uci: an illegal 'position fen' leaves the previous position in place", "[uci][fen]") {
    init_all();
    // Bare kings: the only legal moves are king moves. If the illegal FEN
    // had replaced the position the search would have nothing to play.
    const std::string out = run_uci({"position fen 4k3/8/8/8/8/8/8/4K3 w - - 0 1",
                                     "position fen 8/8/8/8/8/8/8/8 w - - 0 1",
                                     "go depth 1"});
    REQUIRE(contains(out, "info string invalid FEN:"));
    REQUIRE(contains(out, "bestmove e1"));
}

TEST_CASE("uci: a valid 'position fen' prints no invalid-FEN message", "[uci][fen]") {
    init_all();
    const std::string out = run_uci({std::string("position fen ") + kKiwipeteFen, "isready"});
    REQUIRE_FALSE(contains(out, "invalid FEN"));
    REQUIRE(contains(out, "readyok"));
}

TEST_CASE("uci: 'go movetime 0' followed by 'quit' exits instead of hanging", "[uci][quit]") {
    init_all();
    // `movetime 0` is an unbounded search. `quit` must abandon it (no
    // bestmove) -- before the fix the search was treated as bounded and
    // `quit` joined a search nothing would ever stop.
    const std::string out =
        run_uci_raw({std::string("position fen ") + kKiwipeteFen, "go movetime 0", "quit"});
    REQUIRE_FALSE(contains(out, "bestmove"));
}

TEST_CASE("uci: 'go movetime 0' followed by 'stop' returns a bestmove", "[uci][quit]") {
    init_all();
    const std::string out =
        run_uci_raw({std::string("position fen ") + kKiwipeteFen, "go movetime 0", "stop", "quit"});
    REQUIRE(contains(out, "bestmove "));
}

TEST_CASE("uci: 'go nodes 0' is treated as no node limit and 'quit' exits instead of hanging",
          "[uci][quit]") {
    init_all();
    // A zero node count is not a budget (parsed > 0 is required), so with
    // no other limit the search is unbounded, exactly like `go movetime 0`
    // and Stockfish's convention for zero limits; `quit` must abandon it.
    const std::string out =
        run_uci_raw({std::string("position fen ") + kKiwipeteFen, "go nodes 0", "quit"});
    REQUIRE_FALSE(contains(out, "bestmove"));
}

TEST_CASE("uci: 'go nodes 0' followed by 'stop' returns a bestmove", "[uci][quit]") {
    init_all();
    const std::string out =
        run_uci_raw({std::string("position fen ") + kKiwipeteFen, "go nodes 0", "stop", "quit"});
    REQUIRE(contains(out, "bestmove "));
}

TEST_CASE("uci: 'go nodes 0 depth 3' still honours the depth limit and finishes by itself",
          "[uci][quit]") {
    init_all();
    // The zero node count is ignored, not treated as "search nothing", so
    // the explicit depth still bounds the search with no `stop` needed.
    const std::string out =
        run_uci_raw({std::string("position fen ") + kKiwipeteFen, "go nodes 0 depth 3"});
    REQUIRE(contains(out, "bestmove "));
}

TEST_CASE("uci: an explicit 'quit' during a bounded search stops it promptly", "[uci][quit]") {
    init_all();
    const auto start = std::chrono::steady_clock::now();
    const std::string out =
        run_uci_raw({std::string("position fen ") + kKiwipeteFen, "go movetime 8000", "quit"});
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    // The search would otherwise run the full 8000 ms.
    REQUIRE(elapsed_ms < 4000);
    // A stopped search still reports its move, as for any `stop`.
    REQUIRE(contains(out, "bestmove "));
}

TEST_CASE("uci: allocate_with_halving keeps the requested size when the first attempt succeeds",
          "[uci][alloc]") {
    std::vector<std::size_t> tried;
    const std::size_t used = nightwing::uci::allocate_with_halving(
        64, [&](std::size_t mb) { tried.push_back(mb); });
    REQUIRE(used == 64);
    REQUIRE(tried == std::vector<std::size_t>{64});
}

TEST_CASE("uci: allocate_with_halving halves on bad_alloc until an attempt fits", "[uci][alloc]") {
    std::vector<std::size_t> tried;
    const std::size_t used = nightwing::uci::allocate_with_halving(64, [&](std::size_t mb) {
        tried.push_back(mb);
        if (mb > 8) {
            throw std::bad_alloc();
        }
    });
    REQUIRE(used == 8);
    REQUIRE(tried == std::vector<std::size_t>{64, 32, 16, 8});
}

TEST_CASE("uci: allocate_with_halving raises a zero request to 1 MB", "[uci][alloc]") {
    std::vector<std::size_t> tried;
    const std::size_t used = nightwing::uci::allocate_with_halving(
        0, [&](std::size_t mb) { tried.push_back(mb); });
    REQUIRE(used == 1);
    REQUIRE(tried == std::vector<std::size_t>{1});
}

TEST_CASE("uci: allocate_with_halving reports failure (0) instead of throwing when even 1 MB fails",
          "[uci][alloc]") {
    // The review's scenario: the final 1 MB allocation fails. The caller
    // must be told so (and must not use the empty table) rather than
    // receiving an exception after the old table is already gone.
    std::vector<std::size_t> tried;
    std::size_t used = 12345;
    REQUIRE_NOTHROW(used = nightwing::uci::allocate_with_halving(4, [&](std::size_t mb) {
        tried.push_back(mb);
        throw std::bad_alloc();
    }));
    REQUIRE(used == 0);
    REQUIRE(tried == std::vector<std::size_t>{4, 2, 1});
}

TEST_CASE("uci: allocate_with_halving does not swallow other exceptions", "[uci][alloc]") {
    REQUIRE_THROWS_AS(nightwing::uci::allocate_with_halving(
                          8, [](std::size_t) { throw std::runtime_error("boom"); }),
                      std::runtime_error);
}
