// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
#pragma once
// src/tuner/uci_match.h
//
// Two-process UCI-vs-UCI match runner — ROADMAP.md Priority Fixes
// (2026-09-22), "Engine-vs-engine match infrastructure for search-code
// changes", the larger-lift option.
//
// WHAT THIS ADDS THAT tuner::play_match() (match.h) CANNOT DO: play_match()
// compares two eval-weight vectors (or two thread counts) inside ONE
// process running ONE compiled copy of the search code. It cannot compare
// two different versions of the search code itself (for example the
// pre- and post-Step-2b `negamax()` of the staged-move-generation item).
// This module spawns two SEPARATE engine executables, speaks UCI to each
// over stdin/stdout pipes, and referees games between them, so any two
// commits built separately (or any two UCI engines at all) can be
// compared with no new toggle inside `negamax()`.
//
// REFEREE: this module, not either engine, owns the game state. It keeps
// its own Position, validates every reported `bestmove` against its own
// legal move generator (an illegal or unparsable move forfeits that game
// for the engine that sent it), and adjudicates checkmate, stalemate, the
// 50-move rule, threefold repetition, insufficient material (bare kings,
// or a lone minor piece against a bare king) and a `max_plies` safety cap,
// the same end conditions as tuner::play_match() (match.h) plus
// insufficient material.
//
// OPENINGS: each game starts with `random_opening_plies` uniformly random
// legal plies (same mechanism and reasoning as match.h's `MatchConfig`),
// then both engines are asked to play on. Colors alternate every game
// (game 0: engine A plays White), for the reason given in match.h.
//
// SCORING: results are reported in the same MatchResult (match.h) that
// play_match() returns, from engine A's perspective, so the existing
// score/Elo helpers and tuner::compute_sprt() (sprt.h) apply unchanged.
//
// FAILURE POLICY: an illegal move forfeits that single game and the match
// continues. A crash, closed pipe, or timeout leaves the engine in an
// unknown protocol state, so the match is aborted instead (`aborted`,
// `error`); games already finished stay counted.
//
// PLATFORMS: POSIX (fork/exec/poll) and Windows (CreateProcess, pipes).
// This file and uci_match.cpp are compiled into a separate library that
// the wasm build never builds (no process spawning under Emscripten).
//
// From-scratch implementation. The UCI wire protocol is the public
// specification only; no code was taken from cutechess-cli, fastchess,
// OpenBench, or any other tool.

#include <csignal>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "tuner/match.h"
#include "tuner/sprt.h"

namespace nightwing::tuner {

/// Describes one engine process to launch and configure.
struct UciEngineSpec {
    /// Label used in diagnostics only.
    std::string name = "engine";

    /// Executable path (resolved through PATH if it has no directory part).
    std::string command;

    /// Extra command-line arguments passed to the executable.
    std::vector<std::string> args;

    /// `setoption name <first> value <second>` pairs sent after `uciok`,
    /// in order (for example {"Threads", "1"}, {"Hash", "64"}).
    std::vector<std::pair<std::string, std::string>> options;

    /// Option names that must appear in the engine's `uci` response (as
    /// `option name <name> type ...`). When any is missing the session
    /// fails to start with an error naming it. Empty (the default)
    /// performs no check. Needed because an engine ignores `setoption` for
    /// an unknown name, so a tuning run pointed at a binary without the
    /// tuned options would otherwise look like a null result
    /// (docs/DECISIONS.md, 2026-10-09 (4)).
    std::vector<std::string> required_options;
};

/// Match parameters shared by both engines.
struct UciMatchConfig {
    /// Number of games `play_uci_match()` plays. Ignored by
    /// UciMatchSession, whose caller chooses how many games to request.
    int num_games = 20;

    /// Fixed search depth sent as `go depth N`. Used when both
    /// `movetime_ms` and `nodes` are 0. Fixed depth keeps a match
    /// reproducible and machine-speed independent, the same reasoning as
    /// MatchConfig::search_depth.
    int depth = 4;

    /// When greater than 0, `go movetime N` is used. Takes precedence
    /// over `nodes` and `depth`.
    int movetime_ms = 0;

    /// When greater than 0 (and `movetime_ms` is 0), `go nodes N` is used
    /// instead of `depth`. A node budget is reproducible and machine-speed
    /// independent like fixed depth, but unlike fixed depth it credits a
    /// pruning or reduction parameter for the nodes it saves, which makes
    /// it the appropriate currency when tuning search constants
    /// (docs/DECISIONS.md, 2026-10-09). The engine treats `go nodes` as a
    /// soft limit applied from depth 2 onward, so games stay deterministic
    /// for a deterministic engine but node counts are approximate.
    int nodes = 0;

    /// When greater than 0, the match is played on a real game clock
    /// (Session 225): each side starts every game with `base_time_ms`, each
    /// `go` carries `wtime`/`btime`/`winc`/`binc`, the referee measures the
    /// wall-clock time from sending `go` to receiving `bestmove`, subtracts
    /// it from the mover's clock and then adds `increment_ms`. A side whose
    /// move takes longer than its remaining clock loses the game on time
    /// (counted as a loss, reported in UciMatchResult::time_forfeits_*).
    /// Takes precedence over `movetime_ms`, `nodes` and `depth`. This is the
    /// only mode in which time management (soft/hard budgets, the stability
    /// stop, Move Overhead) affects the result, so it is the mode a change to
    /// that code must be judged in. Random opening plies use no clock.
    int base_time_ms = 0;

    /// Increment added to the mover's clock after each of its moves in clock
    /// mode (see `base_time_ms`). Ignored otherwise.
    int increment_ms = 0;

    /// Random opening plies at the start of each game (see match.h).
    int random_opening_plies = 8;

    /// Hard game-length cap in plies; a game reaching it is a draw.
    int max_plies = 300;

    /// Time allowed for the `uci`/`uciok` and `isready`/`readyok`
    /// handshakes, in milliseconds.
    int handshake_timeout_ms = 15000;

    /// Time allowed for one `go` to produce `bestmove`. 0 selects an
    /// automatic value: `movetime_ms` + 5000 for timed play, and 120000
    /// for fixed-depth play.
    int move_timeout_ms = 0;

    /// When true, `setoption name OwnBook value false` is sent to both
    /// engines so the opening book never replaces real search (an
    /// engine without that option ignores it, per the UCI specification).
    bool disable_own_book = true;
};

/// Outcome of a UciMatchSession or play_uci_match() run.
struct UciMatchResult {
    /// Win/draw/loss tally from engine A's perspective (match.h).
    MatchResult tally;

    /// Games lost by an illegal or unparsable `bestmove` (already
    /// included in `tally` as a loss for the offending engine).
    int illegal_moves_a = 0;
    int illegal_moves_b = 0;

    /// Games lost on time in clock mode (UciMatchConfig::base_time_ms > 0);
    /// already included in `tally` as a loss for the engine that ran out of
    /// time.
    int time_forfeits_a = 0;
    int time_forfeits_b = 0;

    /// True when the match stopped early because an engine crashed,
    /// closed its pipe, or timed out; `error` then says which.
    bool aborted = false;
    std::string error;
};

/// A running pair of engine processes that plays games one at a time.
///
/// Engines are launched once by start() and reused for every game
/// (`ucinewgame` + `isready` between games), so a caller that needs
/// batch-by-batch decisions (for example an SPRT loop) pays process
/// start-up cost once, not per batch.
class UciMatchSession {
public:
    /// Stores the specs and config. Does not launch anything yet.
    UciMatchSession(UciEngineSpec spec_a, UciEngineSpec spec_b, UciMatchConfig config);
    ~UciMatchSession();

    UciMatchSession(const UciMatchSession&) = delete;
    UciMatchSession& operator=(const UciMatchSession&) = delete;

    /// Launches both engines and completes the UCI handshake and option
    /// setup. Returns false (and sets result().error) on any failure.
    /// Precondition: init_masks()/init_magic_bitboards()/
    /// init_zobrist_keys() have been called (this module's own referee
    /// uses the board layer).
    [[nodiscard]] bool start();

    /// Plays one game. `game_index` decides colors (even: A is White) and
    /// `seed` drives the random opening. Returns false when the session
    /// is aborted (result().aborted); a finished game, including one
    /// lost by an illegal move, returns true.
    [[nodiscard]] bool play_game(int game_index, std::uint64_t seed);

    /// Cumulative result so far.
    [[nodiscard]] const UciMatchResult& result() const noexcept;

    /// Asks both engines to quit and reaps them. Called by the
    /// destructor; safe to call more than once.
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Convenience wrapper: starts a session, plays `config.num_games` games
/// seeded `base_seed`, `base_seed + 1`, ..., stops it, and returns the
/// cumulative result.
[[nodiscard]] UciMatchResult play_uci_match(const UciEngineSpec& spec_a,
                                            const UciEngineSpec& spec_b,
                                            std::uint64_t base_seed,
                                            const UciMatchConfig& config = {});

/// Parameters of run_uci_match_loop(): how many games to request and how
/// the run may end early.
struct UciMatchRunOptions {
    /// Maximum number of games to play.
    int max_games = 100;

    /// Game `i` is seeded `base_seed + i`.
    std::uint64_t base_seed = 1;

    /// When true, the SPRT (sprt.h) is evaluated for B-minus-A after every
    /// completed colour pair and the loop ends once it accepts H0 or H1.
    bool use_sprt = false;
    SprtConfig sprt;

    /// Optional stop request, polled before each game starts. A signal
    /// handler may set it (the type is the one the C++ standard allows a
    /// handler to write). When it is non-zero the loop plays no further
    /// game, so the tally never contains a half-played game. A game that
    /// is already running is allowed to finish.
    const volatile std::sig_atomic_t* stop_flag = nullptr;

    /// Optional sink for one-line progress messages (no trailing newline).
    std::function<void(const std::string&)> progress;
};

/// What run_uci_match_loop() ended with.
struct UciMatchRunOutcome {
    /// Last SPRT state computed (default-constructed when `use_sprt` was
    /// false or no colour pair finished).
    SprtState sprt_state;

    /// True when the loop skipped at least one requested game because
    /// `stop_flag` was set, or a game was interrupted while it was set
    /// (the process group, engines included, may be signalled together),
    /// i.e. the result is a partial one and not an engine failure.
    bool stopped_by_request = false;
};

/// Plays games on an already started `session` until `options.max_games`
/// are done, the SPRT decides, the session aborts, or `options.stop_flag`
/// is set. Cumulative counts stay in `session.result()`. Used by the
/// `nightwing_uci_match` command line so that a workflow time limit
/// (SIGTERM from `timeout`) ends the run with a normal summary instead of
/// no data.
UciMatchRunOutcome run_uci_match_loop(UciMatchSession& session, const UciMatchRunOptions& options);

/// Result of run_uci_match_parallel(): the merged counts plus how the run ended.
struct UciParallelOutcome {
    /// Counts merged from every worker, engine A's perspective.
    UciMatchResult result;

    /// SPRT state and stop flag, as for run_uci_match_loop().
    UciMatchRunOutcome run;
};

/// Plays the same match as run_uci_match_loop() with `concurrency` games in
/// flight at once. Each worker thread owns its own engine pair (its own
/// processes, started with `spec_a`/`spec_b`) and plays whole colour pairs
/// (games 2k and 2k + 1), so every game keeps the seed `options.base_seed +
/// game` and the colours it has in a serial run. Finished pairs are merged
/// strictly in pair order and the SPRT is evaluated on that ordered prefix, so
/// for deterministic engines the tally and the SPRT verdict equal a serial
/// run's; pairs that finish beyond a verdict are discarded. `stop_flag` is
/// polled before each pair; pairs already running finish and are merged when
/// they extend the ordered prefix. `concurrency` below 1 is treated as 1.
///
/// Choose `concurrency` no larger than the physical cores available:
/// in clock mode every busy engine competes for CPU, and an overloaded
/// machine changes the games' strength and the time forfeits, so clock runs
/// want fewer workers than fixed-node runs (docs/DECISIONS.md).
[[nodiscard]] UciParallelOutcome run_uci_match_parallel(const UciEngineSpec& spec_a,
                                                        const UciEngineSpec& spec_b,
                                                        const UciMatchConfig& config,
                                                        const UciMatchRunOptions& options,
                                                        int concurrency);

/// Formats the end-of-run summary printed by `nightwing_uci_match`: the
/// tally, illegal moves, `time_forfeits` (clock mode only), the rough Elo,
/// the SPRT line when `use_sprt`, a `STOPPED` line when
/// `outcome.stopped_by_request`, and an `ABORTED` line when the session
/// aborted for any other reason. Every line ends in a newline. Exposed for tests.
[[nodiscard]] std::string format_uci_match_summary(const UciMatchConfig& config,
                                                   const UciMatchResult& result,
                                                   const UciMatchRunOptions& options,
                                                   const UciMatchRunOutcome& outcome);

/// Pools the end-of-run summaries of several finished runs of one match (for
/// example the shards of a sharded clock run, each played on its own seed
/// with no early stop) and evaluates the SPRT once on the pooled tally.
///
/// Each element of `summaries` is the text `nightwing_uci_match` printed:
/// the lines `games=N candidate_wins=N draws=N baseline_wins=N`,
/// `illegal_moves: baseline=N candidate=N` and, in clock mode,
/// `time_forfeits: baseline=N candidate=N` are read; every other line is
/// ignored. The returned text has the same layout as one run's summary plus
/// a `combined: N runs` line and a `sprt:` line from `compute_sprt()` under
/// `sprt`, with a `COMBINED:` note that the verdict is a single look at the
/// pooled tally, not a sequential stop. Returns an empty string and sets
/// `error` when a summary has no tally line. A single look at a pooled fixed
/// sample is not an early-stopping test, so it is no more likely to accept
/// than the sequential SPRT with the same bounds. Exposed for tests.
[[nodiscard]] std::string combine_uci_match_summaries(const std::vector<std::string>& summaries,
                                                      const SprtConfig& sprt, std::string& error);

/// Human-readable name of an SPRT status, as printed in progress and
/// summary lines.
[[nodiscard]] const char* sprt_status_text(SprtStatus status) noexcept;

/// Builds the `go` command line a match sends for `config`: in clock mode
/// (`base_time_ms` > 0) the opening `go wtime B btime B winc I binc I`
/// (the per-move form is uci_clock_go_command()), else `go movetime N` when
/// `movetime_ms` > 0, else `go nodes N` when `nodes` > 0, else
/// `go depth N`. Exposed for tests.
[[nodiscard]] std::string uci_go_command(const UciMatchConfig& config);

/// Builds the per-move clock-mode `go` line from the clocks as they stand
/// before the move: `go wtime W btime B winc I binc I`. Exposed for tests.
[[nodiscard]] std::string uci_clock_go_command(long long white_ms, long long black_ms,
                                               int increment_ms);

/// Decides the outcome of one clock-mode move. `clock_ms` is the mover's
/// clock before the move, `elapsed_ms` the measured wall time from `go` to
/// `bestmove`, `increment_ms` the increment. Returns true when the move was
/// made in time, and then sets `new_clock_ms` to `clock_ms - elapsed_ms +
/// increment_ms`; returns false when `elapsed_ms > clock_ms` (loss on time;
/// `new_clock_ms` is left at 0). Exposed for tests.
[[nodiscard]] bool clock_after_move(long long clock_ms, long long elapsed_ms, int increment_ms,
                                    long long& new_clock_ms) noexcept;

/// Extracts the move token from a UCI `bestmove` line. Returns an empty
/// string if `line` is not a `bestmove` line or carries no move token.
/// Exposed for tests.
[[nodiscard]] std::string parse_bestmove_line(const std::string& line);

} // namespace nightwing::tuner
