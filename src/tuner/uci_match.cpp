// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Gokul Chandar
// src/tuner/uci_match.cpp
//
// Implementation of the two-process UCI-vs-UCI match runner declared in
// uci_match.h (see that file's header comment for scope, referee rules,
// and failure policy).
//
// Layout of this file:
//   1. Process      — a minimal child-process wrapper with line-oriented,
//                     time-limited reads (POSIX and Windows variants).
//   2. Referee      — game-state helpers built on the board layer.
//   3. UciMatchSession / play_uci_match() / parse_bestmove_line().
//
// From-scratch implementation; no code copied from any existing match
// runner or process library.

#include "tuner/uci_match.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#include "board/board.h"
#include "board/move.h"
#include "board/movegen.h"
#include "support/rng.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace nightwing::tuner {
namespace {

using Clock = std::chrono::steady_clock;

/// Result of one time-limited line read.
enum class ReadStatus { Line, Timeout, Closed };

/// Serializes child-process creation across threads. Parallel matches
/// (run_uci_match_parallel) launch engines from several threads; without
/// this, a fork() in one thread could run between another thread's pipe()
/// and its FD_CLOEXEC step and hand that thread's pipe ends to an unrelated
/// engine (Windows: handle inheritance has the same hazard).
[[nodiscard]] std::mutex& launch_mutex() {
    static std::mutex mutex;
    return mutex;
}

/// Milliseconds left until `deadline`, never negative.
[[nodiscard]] int remaining_ms(Clock::time_point deadline) {
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    return left > 0 ? static_cast<int>(left) : 0;
}

// ---------------------------------------------------------------------------
// 1. Process
// ---------------------------------------------------------------------------

#if defined(_WIN32)

/// Child process with piped stdin/stdout (Windows variant).
class Process {
public:
    Process() = default;
    ~Process() { terminate(); }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    /// Launches `command` with `args`. Returns false and sets `error`
    /// on failure.
    bool launch(const std::string& command, const std::vector<std::string>& args,
                std::string& error) {
        const std::lock_guard<std::mutex> launch_lock(launch_mutex());
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE child_out_r = nullptr;
        HANDLE child_out_w = nullptr;
        HANDLE child_in_r = nullptr;
        HANDLE child_in_w = nullptr;
        if (!CreatePipe(&child_out_r, &child_out_w, &sa, 0) ||
            !CreatePipe(&child_in_r, &child_in_w, &sa, 0)) {
            error = "CreatePipe failed";
            return false;
        }
        // The parent's ends must not be inherited by the child.
        SetHandleInformation(child_out_r, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(child_in_w, HANDLE_FLAG_INHERIT, 0);

        std::string cmdline = quote(command);
        for (const std::string& arg : args) {
            cmdline += ' ';
            cmdline += quote(arg);
        }

        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = child_in_r;
        si.hStdOutput = child_out_w;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, TRUE, 0, nullptr,
                                       nullptr, &si, &pi);
        // The child's own ends are closed in the parent either way.
        CloseHandle(child_out_w);
        CloseHandle(child_in_r);
        if (!ok) {
            CloseHandle(child_out_r);
            CloseHandle(child_in_w);
            error = "CreateProcess failed for '" + command + "'";
            return false;
        }
        CloseHandle(pi.hThread);
        process_ = pi.hProcess;
        out_read_ = child_out_r;
        in_write_ = child_in_w;
        return true;
    }

    /// Writes `line` plus a newline to the child's stdin.
    bool write_line(const std::string& line) {
        if (in_write_ == nullptr) {
            return false;
        }
        const std::string data = line + "\n";
        DWORD written = 0;
        return WriteFile(in_write_, data.data(), static_cast<DWORD>(data.size()), &written,
                         nullptr) != 0 &&
               written == data.size();
    }

    /// Reads one line (without its terminator) within `timeout_ms`.
    ReadStatus read_line(std::string& out, int timeout_ms) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (extract_line(out)) {
                return ReadStatus::Line;
            }
            if (out_read_ == nullptr) {
                return ReadStatus::Closed;
            }
            DWORD available = 0;
            if (!PeekNamedPipe(out_read_, nullptr, 0, nullptr, &available, nullptr)) {
                return flush_or_closed(out);
            }
            if (available > 0) {
                char chunk[4096];
                const DWORD want = std::min<DWORD>(available, sizeof(chunk));
                DWORD got = 0;
                if (!ReadFile(out_read_, chunk, want, &got, nullptr) || got == 0) {
                    return flush_or_closed(out);
                }
                buffer_.append(chunk, got);
                continue;
            }
            if (WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
                // Exited with nothing left in the pipe.
                return flush_or_closed(out);
            }
            if (Clock::now() >= deadline) {
                return ReadStatus::Timeout;
            }
            Sleep(1);
        }
    }

    /// Asks the child to quit, then force-kills it if it does not exit.
    void terminate() {
        if (process_ == nullptr) {
            return;
        }
        write_line("quit");
        if (in_write_ != nullptr) {
            CloseHandle(in_write_);
            in_write_ = nullptr;
        }
        if (WaitForSingleObject(process_, 1000) != WAIT_OBJECT_0) {
            TerminateProcess(process_, 1);
            WaitForSingleObject(process_, 2000);
        }
        CloseHandle(process_);
        process_ = nullptr;
        if (out_read_ != nullptr) {
            CloseHandle(out_read_);
            out_read_ = nullptr;
        }
    }

private:
    static std::string quote(const std::string& s) {
        if (s.find_first_of(" \t\"") == std::string::npos && !s.empty()) {
            return s;
        }
        std::string r = "\"";
        for (const char c : s) {
            if (c == '"') {
                r += '\\';
            }
            r += c;
        }
        r += '"';
        return r;
    }

    bool extract_line(std::string& out) {
        const std::size_t pos = buffer_.find('\n');
        if (pos == std::string::npos) {
            return false;
        }
        out = buffer_.substr(0, pos);
        buffer_.erase(0, pos + 1);
        if (!out.empty() && out.back() == '\r') {
            out.pop_back();
        }
        return true;
    }

    ReadStatus flush_or_closed(std::string& out) {
        if (!buffer_.empty()) {
            out = buffer_;
            buffer_.clear();
            return ReadStatus::Line;
        }
        return ReadStatus::Closed;
    }

    HANDLE process_ = nullptr;
    HANDLE in_write_ = nullptr;
    HANDLE out_read_ = nullptr;
    std::string buffer_;
};

#else // POSIX

/// Child process with piped stdin/stdout (POSIX variant).
class Process {
public:
    Process() = default;
    ~Process() { terminate(); }
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    /// Launches `command` with `args`. Returns false and sets `error`
    /// on failure. An executable that cannot be started is detected by
    /// the child exiting with status 127, which shows up to the caller
    /// as a closed pipe during the handshake.
    bool launch(const std::string& command, const std::vector<std::string>& args,
                std::string& error) {
        const std::lock_guard<std::mutex> launch_lock(launch_mutex());
        // A write to a dead child's stdin must return EPIPE, not kill
        // this process.
        std::signal(SIGPIPE, SIG_IGN);

        int to_child[2] = {-1, -1};
        int from_child[2] = {-1, -1};
        if (pipe(to_child) != 0 || pipe(from_child) != 0) {
            error = "pipe() failed";
            return false;
        }
        // Parent-side ends must not leak into the child (or into any
        // later-spawned engine).
        fcntl(to_child[1], F_SETFD, FD_CLOEXEC);
        fcntl(from_child[0], F_SETFD, FD_CLOEXEC);

        std::vector<std::string> argv_storage;
        argv_storage.push_back(command);
        argv_storage.insert(argv_storage.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (std::string& s : argv_storage) {
            argv.push_back(s.data());
        }
        argv.push_back(nullptr);

        const pid_t pid = fork();
        if (pid < 0) {
            error = "fork() failed";
            close(to_child[0]);
            close(to_child[1]);
            close(from_child[0]);
            close(from_child[1]);
            return false;
        }
        if (pid == 0) {
            dup2(to_child[0], STDIN_FILENO);
            dup2(from_child[1], STDOUT_FILENO);
            // The original pipe fds are closed by exec (parent ends via
            // FD_CLOEXEC) or explicitly here (child ends).
            close(to_child[0]);
            close(from_child[1]);
            execvp(argv[0], argv.data());
            _exit(127);
        }
        close(to_child[0]);
        close(from_child[1]);
        pid_ = pid;
        in_fd_ = to_child[1];
        out_fd_ = from_child[0];
        return true;
    }

    /// Writes `line` plus a newline to the child's stdin.
    bool write_line(const std::string& line) {
        if (in_fd_ < 0) {
            return false;
        }
        const std::string data = line + "\n";
        std::size_t done = 0;
        while (done < data.size()) {
            const ssize_t n = write(in_fd_, data.data() + done, data.size() - done);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            done += static_cast<std::size_t>(n);
        }
        return true;
    }

    /// Reads one line (without its terminator) within `timeout_ms`.
    ReadStatus read_line(std::string& out, int timeout_ms) {
        const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (extract_line(out)) {
                return ReadStatus::Line;
            }
            if (out_fd_ < 0) {
                return ReadStatus::Closed;
            }
            struct pollfd pfd{};
            pfd.fd = out_fd_;
            pfd.events = POLLIN;
            const int rc = poll(&pfd, 1, remaining_ms(deadline));
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return flush_or_closed(out);
            }
            if (rc == 0) {
                return ReadStatus::Timeout;
            }
            char chunk[4096];
            const ssize_t n = read(out_fd_, chunk, sizeof(chunk));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return flush_or_closed(out);
            }
            if (n == 0) {
                return flush_or_closed(out);
            }
            buffer_.append(chunk, static_cast<std::size_t>(n));
        }
    }

    /// Asks the child to quit, then force-kills it if it does not exit,
    /// and always reaps it (no zombies).
    void terminate() {
        if (pid_ <= 0) {
            return;
        }
        write_line("quit");
        if (in_fd_ >= 0) {
            close(in_fd_);
            in_fd_ = -1;
        }
        bool exited = false;
        for (int i = 0; i < 100; ++i) { // up to ~1 s
            int status = 0;
            const pid_t r = waitpid(pid_, &status, WNOHANG);
            if (r == pid_ || (r < 0 && errno != EINTR)) {
                exited = true;
                break;
            }
            usleep(10000);
        }
        if (!exited) {
            kill(pid_, SIGKILL);
            int status = 0;
            while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
        }
        pid_ = -1;
        if (out_fd_ >= 0) {
            close(out_fd_);
            out_fd_ = -1;
        }
    }

private:
    bool extract_line(std::string& out) {
        const std::size_t pos = buffer_.find('\n');
        if (pos == std::string::npos) {
            return false;
        }
        out = buffer_.substr(0, pos);
        buffer_.erase(0, pos + 1);
        if (!out.empty() && out.back() == '\r') {
            out.pop_back();
        }
        return true;
    }

    ReadStatus flush_or_closed(std::string& out) {
        if (!buffer_.empty()) {
            out = buffer_;
            buffer_.clear();
            return ReadStatus::Line;
        }
        return ReadStatus::Closed;
    }

    pid_t pid_ = -1;
    int in_fd_ = -1;
    int out_fd_ = -1;
    std::string buffer_;
};

#endif

/// Reads lines from `proc` until one equals `token` exactly, within
/// `timeout_ms` overall. Other lines (for example `id`/`option` lines
/// during the handshake) are discarded.
[[nodiscard]] ReadStatus wait_for_line(Process& proc, const std::string& token, int timeout_ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string line;
    for (;;) {
        const ReadStatus status = proc.read_line(line, remaining_ms(deadline));
        if (status != ReadStatus::Line) {
            return status;
        }
        if (line == token) {
            return ReadStatus::Line;
        }
    }
}

/// Like wait_for_line(proc, "uciok", ...) but also records the name of
/// every `option name <name> type ...` line seen on the way into
/// `option_names` (the name is the tokens between `name` and `type`, joined
/// by single spaces).
[[nodiscard]] ReadStatus wait_for_uciok(Process& proc, int timeout_ms,
                                        std::vector<std::string>& option_names) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string line;
    for (;;) {
        const ReadStatus status = proc.read_line(line, remaining_ms(deadline));
        if (status != ReadStatus::Line) {
            return status;
        }
        if (line == "uciok") {
            return ReadStatus::Line;
        }
        std::istringstream in(line);
        std::string first;
        std::string second;
        if (!(in >> first >> second) || first != "option" || second != "name") {
            continue;
        }
        std::string name;
        std::string token;
        while (in >> token && token != "type") {
            if (!name.empty()) {
                name += ' ';
            }
            name += token;
        }
        option_names.push_back(name);
    }
}

// ---------------------------------------------------------------------------
// 2. Referee
// ---------------------------------------------------------------------------

using board::Color;
using board::Move;
using board::MoveList;
using board::PieceType;
using board::Position;
using board::UndoInfo;

[[nodiscard]] bool side_in_check(const Position& pos) noexcept {
    const board::Bitboard king_bb = pos.pieces(pos.side_to_move, PieceType::King);
    const board::Square king_sq = board::bitscan_forward(king_bb);
    return board::is_square_attacked(pos, king_sq, board::opposite(pos.side_to_move));
}

/// True for the positions no legal sequence of moves can win from: bare
/// kings, or one lone minor piece (either side) against a bare king.
/// Deliberately conservative (it does not try to recognise blocked
/// same-colored-bishop endings); anything else is left to the other end
/// conditions and `max_plies`.
[[nodiscard]] bool insufficient_material(const Position& pos) noexcept {
    int minors = 0;
    for (const Color c : {Color::White, Color::Black}) {
        if (pos.pieces(c, PieceType::Pawn) != 0 || pos.pieces(c, PieceType::Rook) != 0 ||
            pos.pieces(c, PieceType::Queen) != 0) {
            return false;
        }
        minors += board::popcount(pos.pieces(c, PieceType::Knight)) +
                  board::popcount(pos.pieces(c, PieceType::Bishop));
    }
    return minors <= 1;
}

/// Finds the legal move whose UCI string equals `text`; returns false
/// when there is none (illegal or unparsable).
[[nodiscard]] bool find_legal_move(const MoveList& moves, const std::string& text, Move& out) {
    for (int i = 0; i < moves.size(); ++i) {
        if (moves[i].to_uci() == text) {
            out = moves[i];
            return true;
        }
    }
    return false;
}

/// How one refereed game ended.
struct GameOutcome {
    double white_score = 0.5; ///< 1 White won, 0 Black won, 0.5 draw.
    int illegal_by = -1;      ///< 0 White, 1 Black sent an illegal move, -1 none.
    int time_forfeit_by = -1; ///< 0 White, 1 Black lost on time (clock mode), -1 none.
    bool aborted = false;     ///< An engine crashed/closed/timed out.
    std::string error;
};

} // namespace

// ---------------------------------------------------------------------------
// 3. Session
// ---------------------------------------------------------------------------

struct UciMatchSession::Impl {
    UciEngineSpec spec_a;
    UciEngineSpec spec_b;
    UciMatchConfig config;
    Process proc_a;
    Process proc_b;
    UciMatchResult result;
    bool started = false;

    int go_timeout_ms() const {
        if (config.move_timeout_ms > 0) {
            return config.move_timeout_ms;
        }
        return config.movetime_ms > 0 ? config.movetime_ms + 5000 : 120000;
    }

    std::string go_command() const {
        return uci_go_command(config);
    }

    bool fail(const std::string& message) {
        result.aborted = true;
        result.error = message;
        return false;
    }

    /// Launches one engine and runs its handshake and option setup.
    bool bring_up(Process& proc, const UciEngineSpec& spec) {
        std::string error;
        if (!proc.launch(spec.command, spec.args, error)) {
            return fail(spec.name + ": " + error);
        }
        std::vector<std::string> advertised;
        if (!proc.write_line("uci") ||
            wait_for_uciok(proc, config.handshake_timeout_ms, advertised) != ReadStatus::Line) {
            return fail(spec.name + ": no 'uciok' (executable missing, crashed, or not a UCI "
                                    "engine): " +
                        spec.command);
        }
        for (const std::string& required : spec.required_options) {
            if (std::find(advertised.begin(), advertised.end(), required) == advertised.end()) {
                return fail(spec.name + ": engine does not advertise required option '" + required +
                            "' (is " + spec.command + " built with NIGHTWING_SEARCH_TUNING=ON?)");
            }
        }
        if (config.disable_own_book) {
            proc.write_line("setoption name OwnBook value false");
        }
        for (const auto& [name, value] : spec.options) {
            proc.write_line("setoption name " + name + " value " + value);
        }
        return sync(proc, spec);
    }

    /// `isready` / `readyok` round trip.
    bool sync(Process& proc, const UciEngineSpec& spec) {
        if (!proc.write_line("isready") ||
            wait_for_line(proc, "readyok", config.handshake_timeout_ms) != ReadStatus::Line) {
            return fail(spec.name + ": no 'readyok'");
        }
        return true;
    }

    /// Plays one refereed game; `white` and `black` are the engines'
    /// processes for this game.
    GameOutcome referee(Process& white, const UciEngineSpec& white_spec, Process& black,
                        const UciEngineSpec& black_spec, std::uint64_t seed) {
        GameOutcome outcome;
        support::Xorshift64Star rng(seed);
        Position pos = board::start_position();
        std::vector<std::uint64_t> history;
        std::vector<std::string> played;
        // Clock mode (UciMatchConfig::base_time_ms): each side's remaining time.
        const bool clock_mode = config.base_time_ms > 0;
        long long clock_white_ms = config.base_time_ms;
        long long clock_black_ms = config.base_time_ms;

        for (int ply = 0; ply < config.max_plies; ++ply) {
            MoveList moves;
            board::generate_legal_moves(pos, moves);

            if (moves.size() == 0) {
                if (side_in_check(pos)) {
                    outcome.white_score = (pos.side_to_move == Color::White) ? 0.0 : 1.0;
                } else {
                    outcome.white_score = 0.5; // stalemate
                }
                return outcome;
            }
            if (pos.halfmove_clock >= 100 || insufficient_material(pos)) {
                outcome.white_score = 0.5;
                return outcome;
            }
            int occurrences = 1;
            for (const std::uint64_t past : history) {
                if (past == pos.zobrist_hash) {
                    ++occurrences;
                }
            }
            if (occurrences >= 3) {
                outcome.white_score = 0.5;
                return outcome;
            }

            Move move;
            if (ply < config.random_opening_plies) {
                const std::size_t index = static_cast<std::size_t>(
                    rng.next() % static_cast<std::uint64_t>(moves.size()));
                move = moves[static_cast<int>(index)];
            } else {
                const bool white_to_move = (pos.side_to_move == Color::White);
                Process& mover = white_to_move ? white : black;
                const UciEngineSpec& mover_spec = white_to_move ? white_spec : black_spec;

                std::string position_cmd = "position startpos";
                if (!played.empty()) {
                    position_cmd += " moves";
                    for (const std::string& m : played) {
                        position_cmd += ' ';
                        position_cmd += m;
                    }
                }
                long long& mover_clock_ms = white_to_move ? clock_white_ms : clock_black_ms;
                const std::string go_line =
                    clock_mode ? uci_clock_go_command(clock_white_ms, clock_black_ms,
                                                      config.increment_ms)
                               : go_command();
                // The clock starts when `go` is written, so the position
                // command is sent first and is not charged to the mover.
                if (!mover.write_line(position_cmd)) {
                    outcome.aborted = true;
                    outcome.error = mover_spec.name + ": could not write to the engine (crashed?)";
                    return outcome;
                }
                const auto go_sent = Clock::now();
                if (!mover.write_line(go_line)) {
                    outcome.aborted = true;
                    outcome.error = mover_spec.name + ": could not write to the engine (crashed?)";
                    return outcome;
                }

                // Clock mode waits for the mover's clock plus a grace period
                // (an engine that ignores the clock is stopped and forfeits
                // on time instead of aborting the match).
                constexpr int kClockGraceMs = 1000;
                constexpr int kStopReplyMs = 5000;
                const int wait_ms =
                    clock_mode ? static_cast<int>(std::min<long long>(
                                     mover_clock_ms + kClockGraceMs, 2000000000LL))
                               : go_timeout_ms();
                const auto deadline = go_sent + std::chrono::milliseconds(wait_ms);
                std::string line;
                std::string text;
                bool timed_out_in_clock_mode = false;
                for (;;) {
                    const ReadStatus status = mover.read_line(line, remaining_ms(deadline));
                    if (status == ReadStatus::Timeout) {
                        if (!clock_mode) {
                            outcome.aborted = true;
                            outcome.error = mover_spec.name + ": timed out waiting for 'bestmove'";
                            return outcome;
                        }
                        // Resynchronise: stop the search and drain its bestmove
                        // so the next game starts from a clean protocol state.
                        mover.write_line("stop");
                        const auto stop_deadline =
                            Clock::now() + std::chrono::milliseconds(kStopReplyMs);
                        bool drained = false;
                        while (mover.read_line(line, remaining_ms(stop_deadline)) ==
                               ReadStatus::Line) {
                            if (line.rfind("bestmove", 0) == 0) {
                                drained = true;
                                break;
                            }
                        }
                        if (!drained) {
                            outcome.aborted = true;
                            outcome.error = mover_spec.name +
                                            ": did not answer 'stop' after running out of time";
                            return outcome;
                        }
                        timed_out_in_clock_mode = true;
                        break;
                    }
                    if (status == ReadStatus::Closed) {
                        outcome.aborted = true;
                        outcome.error = mover_spec.name + ": closed its output (crashed?)";
                        return outcome;
                    }
                    if (line.rfind("bestmove", 0) == 0) {
                        text = parse_bestmove_line(line);
                        break;
                    }
                }

                if (clock_mode) {
                    const long long elapsed_ms =
                        timed_out_in_clock_mode
                            ? mover_clock_ms + 1
                            : std::chrono::duration_cast<std::chrono::milliseconds>(
                                  Clock::now() - go_sent)
                                  .count();
                    long long new_clock_ms = 0;
                    if (!clock_after_move(mover_clock_ms, elapsed_ms, config.increment_ms,
                                          new_clock_ms)) {
                        outcome.time_forfeit_by = white_to_move ? 0 : 1;
                        outcome.white_score = white_to_move ? 0.0 : 1.0;
                        return outcome;
                    }
                    mover_clock_ms = new_clock_ms;
                }

                if (!find_legal_move(moves, text, move)) {
                    outcome.illegal_by = white_to_move ? 0 : 1;
                    outcome.white_score = white_to_move ? 0.0 : 1.0;
                    return outcome;
                }
            }

            played.push_back(move.to_uci());
            history.push_back(pos.zobrist_hash);
            UndoInfo undo;
            board::make_move(pos, move, undo);
        }
        outcome.white_score = 0.5; // max_plies safety net
        return outcome;
    }
};

UciMatchSession::UciMatchSession(UciEngineSpec spec_a, UciEngineSpec spec_b, UciMatchConfig config)
    : impl_(std::make_unique<Impl>()) {
    impl_->spec_a = std::move(spec_a);
    impl_->spec_b = std::move(spec_b);
    impl_->config = config;
}

UciMatchSession::~UciMatchSession() {
    stop();
}

bool UciMatchSession::start() {
    if (impl_->started) {
        return true;
    }
    if (!impl_->bring_up(impl_->proc_a, impl_->spec_a) ||
        !impl_->bring_up(impl_->proc_b, impl_->spec_b)) {
        stop();
        return false;
    }
    impl_->started = true;
    return true;
}

bool UciMatchSession::play_game(int game_index, std::uint64_t seed) {
    Impl& s = *impl_;
    if (!s.started || s.result.aborted) {
        return false;
    }

    for (Process* proc : {&s.proc_a, &s.proc_b}) {
        const UciEngineSpec& spec = (proc == &s.proc_a) ? s.spec_a : s.spec_b;
        if (!proc->write_line("ucinewgame") || !s.sync(*proc, spec)) {
            return false; // fail() already recorded the abort
        }
    }

    const bool a_white = (game_index % 2 == 0);
    Process& white = a_white ? s.proc_a : s.proc_b;
    Process& black = a_white ? s.proc_b : s.proc_a;
    const UciEngineSpec& white_spec = a_white ? s.spec_a : s.spec_b;
    const UciEngineSpec& black_spec = a_white ? s.spec_b : s.spec_a;

    const GameOutcome outcome = s.referee(white, white_spec, black, black_spec, seed);
    if (outcome.aborted) {
        return s.fail(outcome.error);
    }

    const double score_a = a_white ? outcome.white_score : 1.0 - outcome.white_score;
    if (score_a == 1.0) {
        ++s.result.tally.wins_a;
    } else if (score_a == 0.0) {
        ++s.result.tally.wins_b;
    } else {
        ++s.result.tally.draws;
    }
    ++s.result.tally.games_played;

    if (outcome.illegal_by >= 0) {
        const bool a_offended = (outcome.illegal_by == 0) == a_white;
        if (a_offended) {
            ++s.result.illegal_moves_a;
        } else {
            ++s.result.illegal_moves_b;
        }
    }
    if (outcome.time_forfeit_by >= 0) {
        const bool a_flagged = (outcome.time_forfeit_by == 0) == a_white;
        if (a_flagged) {
            ++s.result.time_forfeits_a;
        } else {
            ++s.result.time_forfeits_b;
        }
    }
    return true;
}

const UciMatchResult& UciMatchSession::result() const noexcept {
    return impl_->result;
}

void UciMatchSession::stop() {
    impl_->proc_a.terminate();
    impl_->proc_b.terminate();
    impl_->started = false;
}

UciMatchResult play_uci_match(const UciEngineSpec& spec_a, const UciEngineSpec& spec_b,
                              std::uint64_t base_seed, const UciMatchConfig& config) {
    UciMatchSession session(spec_a, spec_b, config);
    if (session.start()) {
        for (int i = 0; i < config.num_games; ++i) {
            if (!session.play_game(i, base_seed + static_cast<std::uint64_t>(i))) {
                break;
            }
        }
    }
    UciMatchResult result = session.result();
    session.stop();
    return result;
}

std::string combine_uci_match_summaries(const std::vector<std::string>& summaries,
                                        const SprtConfig& sprt, std::string& error) {
    error.clear();
    MatchResult tally;
    int illegal_a = 0;
    int illegal_b = 0;
    int forfeits_a = 0;
    int forfeits_b = 0;
    bool any_forfeit_line = false;
    int runs = 0;

    for (std::size_t i = 0; i < summaries.size(); ++i) {
        bool found_tally = false;
        std::size_t pos = 0;
        const std::string& text = summaries[i];
        while (pos < text.size()) {
            std::size_t end = text.find('\n', pos);
            if (end == std::string::npos) {
                end = text.size();
            }
            const std::string line = text.substr(pos, end - pos);
            pos = end + 1;
            int games = 0;
            int wins_b = 0;
            int draws = 0;
            int wins_a = 0;
            int a = 0;
            int b = 0;
            if (!found_tally &&
                std::sscanf(line.c_str(), "games=%d candidate_wins=%d draws=%d baseline_wins=%d",
                            &games, &wins_b, &draws, &wins_a) == 4) {
                tally.wins_b += wins_b;
                tally.draws += draws;
                tally.wins_a += wins_a;
                tally.games_played += wins_b + draws + wins_a;
                found_tally = true;
            } else if (std::sscanf(line.c_str(), "illegal_moves: baseline=%d candidate=%d", &a,
                                   &b) == 2) {
                illegal_a += a;
                illegal_b += b;
            } else if (std::sscanf(line.c_str(), "time_forfeits: baseline=%d candidate=%d", &a,
                                   &b) == 2) {
                forfeits_a += a;
                forfeits_b += b;
                any_forfeit_line = true;
            }
        }
        if (!found_tally) {
            error = "run " + std::to_string(i + 1) + " of " + std::to_string(summaries.size()) +
                    " has no 'games=' tally line";
            return {};
        }
        ++runs;
    }
    if (runs == 0) {
        error = "no run summaries given";
        return {};
    }

    std::string out;
    char buffer[256];
    std::snprintf(buffer, sizeof buffer, "combined: %d runs\n", runs);
    out += buffer;
    std::snprintf(buffer, sizeof buffer, "games=%d candidate_wins=%d draws=%d baseline_wins=%d\n",
                  tally.games_played, tally.wins_b, tally.draws, tally.wins_a);
    out += buffer;
    std::snprintf(buffer, sizeof buffer, "illegal_moves: baseline=%d candidate=%d\n", illegal_a,
                  illegal_b);
    out += buffer;
    if (any_forfeit_line) {
        std::snprintf(buffer, sizeof buffer, "time_forfeits: baseline=%d candidate=%d\n",
                      forfeits_a, forfeits_b);
        out += buffer;
    }
    std::snprintf(buffer, sizeof buffer,
                  "candidate_elo_vs_baseline=%.1f (rough; see match.h on sample size)\n",
                  -tally.elo_diff());
    out += buffer;
    const SprtState state = compute_sprt(tally.wins_b, tally.draws, tally.wins_a, sprt);
    std::snprintf(buffer, sizeof buffer, "sprt: llr=%.3f bounds=[%.3f, %.3f] status=%s\n",
                  state.llr, state.lower_bound, state.upper_bound, sprt_status_text(state.status));
    out += buffer;
    out += "COMBINED: the SPRT was evaluated once on the pooled tally of independent runs "
           "(no early stop); Continue means inconclusive\n";
    return out;
}

const char* sprt_status_text(SprtStatus status) noexcept {
    switch (status) {
        case SprtStatus::AcceptH0:
            return "AcceptH0 (no improvement -- reject the change)";
        case SprtStatus::AcceptH1:
            return "AcceptH1 (real improvement -- accept the change)";
        case SprtStatus::Continue:
        default:
            return "Continue (inconclusive)";
    }
}

UciMatchRunOutcome run_uci_match_loop(UciMatchSession& session, const UciMatchRunOptions& options) {
    UciMatchRunOutcome outcome;
    auto report = [&](const std::string& line) {
        if (options.progress) {
            options.progress(line);
        }
    };
    for (int game = 0; game < options.max_games; ++game) {
        if (options.stop_flag != nullptr && *options.stop_flag != 0) {
            outcome.stopped_by_request = true;
            break;
        }
        if (!session.play_game(game, options.base_seed + static_cast<std::uint64_t>(game))) {
            // `timeout` signals the whole process group, so the engines can be
            // killed together with the runner. An abort that coincides with
            // a stop request is therefore the stop, not an engine failure;
            // the interrupted game is not in the tally.
            if (options.stop_flag != nullptr && *options.stop_flag != 0) {
                outcome.stopped_by_request = true;
            }
            break;
        }
        const auto& t = session.result().tally;
        report("game " + std::to_string(t.games_played) + " done: B wins=" +
               std::to_string(t.wins_b) + " draws=" + std::to_string(t.draws) +
               " A wins=" + std::to_string(t.wins_a));

        // Check the SPRT after each completed colour pair.
        if (options.use_sprt && t.games_played % 2 == 0) {
            outcome.sprt_state = compute_sprt(t.wins_b, t.draws, t.wins_a, options.sprt);
            char buffer[160];
            std::snprintf(buffer, sizeof buffer, "  llr=%.3f bounds=[%.3f, %.3f] status=%s",
                          outcome.sprt_state.llr, outcome.sprt_state.lower_bound,
                          outcome.sprt_state.upper_bound,
                          sprt_status_text(outcome.sprt_state.status));
            report(buffer);
            if (outcome.sprt_state.status != SprtStatus::Continue) {
                break;
            }
        }
    }
    return outcome;
}

namespace {

/// Counts accumulated by `after` beyond `before` (both cumulative results of
/// one UciMatchSession), i.e. what the games played in between added.
[[nodiscard]] UciMatchResult result_delta(const UciMatchResult& after,
                                          const UciMatchResult& before) {
    UciMatchResult d;
    d.tally.wins_a = after.tally.wins_a - before.tally.wins_a;
    d.tally.wins_b = after.tally.wins_b - before.tally.wins_b;
    d.tally.draws = after.tally.draws - before.tally.draws;
    d.tally.games_played = after.tally.games_played - before.tally.games_played;
    d.illegal_moves_a = after.illegal_moves_a - before.illegal_moves_a;
    d.illegal_moves_b = after.illegal_moves_b - before.illegal_moves_b;
    d.time_forfeits_a = after.time_forfeits_a - before.time_forfeits_a;
    d.time_forfeits_b = after.time_forfeits_b - before.time_forfeits_b;
    return d;
}

/// Adds `delta` (one colour pair's counts) to `total`.
void add_result(UciMatchResult& total, const UciMatchResult& delta) {
    total.tally.wins_a += delta.tally.wins_a;
    total.tally.wins_b += delta.tally.wins_b;
    total.tally.draws += delta.tally.draws;
    total.tally.games_played += delta.tally.games_played;
    total.illegal_moves_a += delta.illegal_moves_a;
    total.illegal_moves_b += delta.illegal_moves_b;
    total.time_forfeits_a += delta.time_forfeits_a;
    total.time_forfeits_b += delta.time_forfeits_b;
}

} // namespace

UciParallelOutcome run_uci_match_parallel(const UciEngineSpec& spec_a, const UciEngineSpec& spec_b,
                                          const UciMatchConfig& config,
                                          const UciMatchRunOptions& options, int concurrency) {
    UciParallelOutcome out;
    const int workers = std::max(1, concurrency);
    const int total_pairs = (std::max(0, options.max_games) + 1) / 2;

    std::mutex mutex; // guards everything below it
    std::map<int, UciMatchResult> finished; // pair index -> that pair's counts
    int next_pair = 0;  // next pair index to hand out
    int next_apply = 0; // next pair index to merge into out.result (pair order)
    bool decided = false;
    bool failed = false;
    std::string error;

    auto stop_requested = [&]() {
        return options.stop_flag != nullptr && *options.stop_flag != 0;
    };
    auto report = [&](const std::string& line) {
        if (options.progress) {
            options.progress(line);
        }
    };

    auto worker = [&]() {
        UciMatchSession session(spec_a, spec_b, config);
        if (!session.start()) {
            const std::lock_guard<std::mutex> lock(mutex);
            if (!failed && !stop_requested()) {
                failed = true;
                error = session.result().error;
            }
            return;
        }
        while (true) {
            int pair = 0;
            {
                const std::lock_guard<std::mutex> lock(mutex);
                if (decided || failed) {
                    return;
                }
                if (next_pair >= total_pairs) {
                    return;
                }
                if (stop_requested()) {
                    out.run.stopped_by_request = true;
                    return;
                }
                pair = next_pair++;
            }

            const UciMatchResult before = session.result();
            bool ok = true;
            for (int game = 2 * pair; game < std::min(2 * pair + 2, options.max_games); ++game) {
                if (!session.play_game(game, options.base_seed + static_cast<std::uint64_t>(game))) {
                    ok = false;
                    break;
                }
            }

            const std::lock_guard<std::mutex> lock(mutex);
            if (!ok) {
                // Same rule as run_uci_match_loop(): an abort that coincides
                // with a stop request is the stop, not an engine failure.
                if (stop_requested()) {
                    out.run.stopped_by_request = true;
                } else if (!failed) {
                    failed = true;
                    error = session.result().error;
                }
                return;
            }
            finished[pair] = result_delta(session.result(), before);

            // Merge strictly in pair order, so the tally and the SPRT see the
            // same prefix of games a serial run would have seen, whatever the
            // order the workers finish in. Pairs finished beyond a decided
            // verdict are discarded.
            while (!decided) {
                const auto it = finished.find(next_apply);
                if (it == finished.end()) {
                    break;
                }
                add_result(out.result, it->second);
                finished.erase(it);
                ++next_apply;
                const auto& t = out.result.tally;
                report("game " + std::to_string(t.games_played) + " done: B wins=" +
                       std::to_string(t.wins_b) + " draws=" + std::to_string(t.draws) +
                       " A wins=" + std::to_string(t.wins_a));
                if (options.use_sprt && t.games_played % 2 == 0) {
                    out.run.sprt_state = compute_sprt(t.wins_b, t.draws, t.wins_a, options.sprt);
                    char buffer[160];
                    std::snprintf(buffer, sizeof buffer,
                                  "  llr=%.3f bounds=[%.3f, %.3f] status=%s",
                                  out.run.sprt_state.llr, out.run.sprt_state.lower_bound,
                                  out.run.sprt_state.upper_bound,
                                  sprt_status_text(out.run.sprt_state.status));
                    report(buffer);
                    if (out.run.sprt_state.status != SprtStatus::Continue) {
                        decided = true;
                    }
                }
            }
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(workers));
    for (int i = 0; i < workers; ++i) {
        threads.emplace_back(worker);
    }
    for (std::thread& t : threads) {
        t.join();
    }

    if (failed) {
        out.result.aborted = true;
        out.result.error = error;
    }
    if (stop_requested() && !decided && next_apply < total_pairs) {
        out.run.stopped_by_request = true;
    }
    return out;
}

std::string format_uci_match_summary(const UciMatchConfig& config, const UciMatchResult& result,
                                     const UciMatchRunOptions& options,
                                     const UciMatchRunOutcome& outcome) {
    const auto& t = result.tally;
    std::string out;
    char buffer[256];
    std::snprintf(buffer, sizeof buffer, "games=%d candidate_wins=%d draws=%d baseline_wins=%d\n",
                  t.games_played, t.wins_b, t.draws, t.wins_a);
    out += buffer;
    std::snprintf(buffer, sizeof buffer, "illegal_moves: baseline=%d candidate=%d\n",
                  result.illegal_moves_a, result.illegal_moves_b);
    out += buffer;
    if (config.base_time_ms > 0) {
        std::snprintf(buffer, sizeof buffer, "time_forfeits: baseline=%d candidate=%d\n",
                      result.time_forfeits_a, result.time_forfeits_b);
        out += buffer;
    }
    // MatchResult::elo_diff() is A minus B; the candidate's view is the negation.
    std::snprintf(buffer, sizeof buffer,
                  "candidate_elo_vs_baseline=%.1f (rough; see match.h on sample size)\n",
                  -t.elo_diff());
    out += buffer;
    if (options.use_sprt) {
        std::snprintf(buffer, sizeof buffer, "sprt: llr=%.3f status=%s\n", outcome.sprt_state.llr,
                      sprt_status_text(outcome.sprt_state.status));
        out += buffer;
    }
    if (outcome.stopped_by_request) {
        std::snprintf(buffer, sizeof buffer,
                      "STOPPED: termination requested after %d of %d games -- partial result, "
                      "inconclusive\n",
                      t.games_played, options.max_games);
        out += buffer;
    }
    if (result.aborted && !outcome.stopped_by_request) {
        out += "ABORTED: " + result.error + "\n";
    }
    return out;
}

std::string uci_go_command(const UciMatchConfig& config) {
    if (config.base_time_ms > 0) {
        return uci_clock_go_command(config.base_time_ms, config.base_time_ms, config.increment_ms);
    }
    if (config.movetime_ms > 0) {
        return "go movetime " + std::to_string(config.movetime_ms);
    }
    if (config.nodes > 0) {
        return "go nodes " + std::to_string(config.nodes);
    }
    return "go depth " + std::to_string(config.depth);
}

std::string uci_clock_go_command(long long white_ms, long long black_ms, int increment_ms) {
    return "go wtime " + std::to_string(white_ms) + " btime " + std::to_string(black_ms) +
           " winc " + std::to_string(increment_ms) + " binc " + std::to_string(increment_ms);
}

bool clock_after_move(long long clock_ms, long long elapsed_ms, int increment_ms,
                      long long& new_clock_ms) noexcept {
    if (elapsed_ms > clock_ms) {
        new_clock_ms = 0;
        return false;
    }
    new_clock_ms = clock_ms - elapsed_ms + increment_ms;
    return true;
}

std::string parse_bestmove_line(const std::string& line) {
    std::istringstream in(line);
    std::string first;
    std::string move;
    if (!(in >> first) || first != "bestmove") {
        return {};
    }
    in >> move;
    return move;
}

} // namespace nightwing::tuner
