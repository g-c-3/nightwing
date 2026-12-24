# Nightwing

Nightwing is a from-scratch, classical (hand-crafted evaluation) UCI chess
engine written in C++20. It plays standard chess only — no variants.

**Deliberately, permanently NOT included:** NNUE, any neural network of any
kind, and Syzygy or any other external endgame tablebase. This is a hard
design constraint of the project, not a placeholder for later — Nightwing's
evaluation is entirely hand-crafted and tunable, and its endgame knowledge
is entirely algorithmic (opposition, key squares, Lucena/Philidor
recognition, and similar theory implemented as real geometric rules, not
lookup tables or a bitbase).

## Features

- **Board representation:** 64-bit bitboards, magic bitboards for sliding
  pieces (with a BMI2/PEXT fast path and a portable fallback), Zobrist
  hashing, fully legal move generation (pins, checks, castling, en
  passant, promotions).
- **Search:** Principal Variation Search (PVS) over iterative deepening,
  aspiration windows, a lock-free transposition table, and the standard
  set of modern pruning techniques and extensions — null-move pruning,
  late move reductions/pruning, futility pruning, razoring, ProbCut,
  history and continuation-history pruning, check and singular
  extensions. Lazy SMP for multithreading.
- **Evaluation:** hand-crafted (HCE) — material, piece-square tables,
  mobility, king safety, pawn structure, space, threats, king tropism,
  trapped pieces, tempo, and a material-imbalance table — every term a
  named, tunable constant. Algorithmic endgame knowledge on top: King+Pawn
  theory (rule of the square, key squares, opposition), rook-endgame
  patterns (Lucena, Philidor, Tarrasch's Rule), minor-piece-endgame and
  fortress detection, and basic mate technique (KRK, KBNK) — all
  structural rules, not tables.
- **Tuning and testing infrastructure:** a self-play data generator and a
  Texel/SPSA-style gradient-descent tuner (`nightwing_selfplay`/
  `nightwing_tune`), a head-to-head match harness (`nightwing_match`), and
  a proper SPRT (Sequential Probability Ratio Test) tool for validating
  whether a change is a real improvement rather than noise
  (`nightwing_sprt`).
- **UCI protocol:** `Hash`, `Threads`, `MultiPV`, `Move Overhead`,
  `Ponder`, `Skill Level` (0–20, for practice/handicap play), and
  `Contempt` (draw-score adjustment) are all implemented, along with full
  pondering (`go ponder`/`ponderhit`), a small curated opening book, and a
  `bench` command for fishtest/OpenBench-style regression benchmarking.

## Downloads

Prebuilt binaries are attached to every GitHub Release (the rolling
`latest` release and the versioned `vX.Y.Z` releases). The version is the CI
run number written as X.Y.Z: the last two digits are Y and Z, the rest is X,
so run 663 is 6.6.3 and run 1019 is 10.1.9:

| File | For |
|---|---|
| `nightwing-linux`, `nightwing-windows.exe`, `nightwing-macos` | portable builds, run on any x86-64 (Linux, Windows) or Apple Silicon (macOS) machine |
| `nightwing-linux-avx2`, `nightwing-windows-avx2.exe` | AVX2 (x86-64-v3) builds, faster; need a Haswell (2013) or newer Intel CPU or an AMD CPU from 2015 on |
| `SHA256SUMS` | checksums of every file in the release |
| `nightwing.js`, `nightwing.wasm`, `nightwing.min.js` | WebAssembly build for Node |
| `nightwing-st.js`, `nightwing-st.wasm` | WebAssembly build without threads, for browsers and WebViews that have no shared memory |

If an AVX2 binary exits immediately or prints "illegal instruction", use
the portable build instead.

## UCI options

`Hash` (MB, default 16), `Threads` (default 1, Lazy SMP), `MultiPV`,
`Move Overhead` (ms), `IncrementPercent`, `Skill Level` (0-20),
`Contempt`, `Ponder`, and `OwnBook` (small curated book; turn it off for
engine testing). Engine name `Nightwing`, author Gokul Chandar.

## Building

Requirements: CMake 3.20+, and a C++20 compiler (GCC or Clang recommended).

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Optional x86-64 CPU builds (both default OFF): `-DNIGHTWING_X86_64_V3=ON`
builds for the AVX2 level used by the `-avx2` release files, and
`-DNIGHTWING_NATIVE_BUILD=ON` builds for the host CPU only (not portable).

This produces the UCI engine binary at `build/src/nightwing`. It speaks
the standard UCI protocol and works with any UCI-compatible GUI (Arena,
CuteChess, etc.), or can be driven directly over stdin/stdout.

To run the benchmark used for regression tracking:

```
build/src/nightwing bench
```

### Running the test suite

The Catch2-based test suite is built by default (`NIGHTWING_BUILD_TESTS`,
`ON` unless set otherwise) and run via CTest:

```
cmake -B build -DNIGHTWING_BUILD_TESTS=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

GitHub Actions (`.github/workflows/ci.yml`) builds and tests every push
across Linux/macOS/Windows automatically; a person building locally
doesn't need to do anything beyond the two commands above.

A few other CMake options exist for special-purpose builds — Profile-
Guided Optimization (`NIGHTWING_PGO_PHASE`) and a portable non-BMI2
fallback (`NIGHTWING_ENABLE_BMI2=OFF`) — both documented in comments at
the top of the root `CMakeLists.txt`.

## Repository layout

```
nightwing/
├── src/                  — engine source (board/, search/, eval/, uci/, tuner/, book/)
├── tests/                — the Catch2 test suite
├── .github/workflows/    — CI (build+test on every push; PGO/tuning/SPRT
│                            pipelines available via manual dispatch)
├── CMakeLists.txt        — root build configuration (options: see Building above)
├── .gitignore            — build directories, compiled objects, editor/OS files
├── THIRD_PARTY_NOTICES.md — credits and third-party license notices
└── LICENSE               — GNU GPL v3 or later (GPL-3.0-or-later)
```

## Attribution

Nightwing is an original implementation: no source code is copied from any
other engine. It does build on published ideas and data, which are credited
here and in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md):

- **Piece-square tables and material values** are Tomasz Michniewski's
  "Simplified Evaluation Function" (Chess Programming Wiki), used as the
  baseline for tuning.
- **Search and evaluation techniques** come from the Chess Programming Wiki
  and from ideas also found in Stockfish's classical engine and Ethereal
  (both GPL). Only the ideas are used, not their code. Individual source
  files credit specific techniques in their comments.
- **Tuning methods:** Texel's tuning method (Peter Osterlund) and SPSA.
- **Testing and builds:** Catch2 (BSL-1.0, downloaded at build time for the
  test suite only, not part of the engine binaries) and Emscripten (for the
  WebAssembly build).

## Author

Gokul Chandar

## License

Nightwing is free software, licensed under the
[GNU General Public License, version 3 or (at your option) any later
version](LICENSE) (SPDX: `GPL-3.0-or-later`). You may use, modify, and
redistribute it, but any distributed derivative must also be released
under the same license with its source code and notices intact.

Nightwing is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
FITNESS FOR A PARTICULAR PURPOSE.
