# Third-Party Notices

Nightwing is Copyright (C) 2026 Gokul Chandar and licensed under the GNU
General Public License, version 3 or (at your option) any later version
(SPDX: `GPL-3.0-or-later`). See [LICENSE](LICENSE).

Nightwing is an original implementation. It contains no source code copied
from other chess engines. The items below are the published data, ideas and
tools it builds on.

## Data included in the source

### Piece-square tables and material values
- Source: Tomasz Michniewski, "Simplified Evaluation Function", published on
  the Chess Programming Wiki:
  https://www.chessprogramming.org/Simplified_Evaluation_Function
- Used verbatim as the baseline evaluation tables in `src/eval/psqt.h` and
  `src/eval/psqt.cpp`, then refined by Nightwing's own tuning.
- These are published numeric tables with no stated license. Credit is given
  here and in the source files.

### Opening book
- `src/book/book.cpp` holds a small set of standard opening-theory move
  sequences (public chess knowledge). The lines are replayed through
  Nightwing's own move generator at startup.

### Test and benchmark positions
- `src/bench_positions.h` uses standard, widely published test positions
  (for example "Kiwipete" from the Chess Programming Wiki perft page).

## Ideas and techniques (no code used)

- **Chess Programming Wiki** (https://www.chessprogramming.org): magic
  bitboards and PEXT indexing, Zobrist hashing, move encoding, PVS,
  aspiration windows, null-move pruning, LMR, LMP, futility, razoring,
  ProbCut, singular extensions, SEE, and others. Source-file comments name
  the article each technique follows.
- **Stockfish** (GPL v3 or later, https://github.com/official-stockfish/Stockfish)
  and **Ethereal** (GPL v3 or later, https://github.com/AndyGrant/Ethereal):
  general techniques and conventions that also appear in these engines
  (for example the shape of the LMR formula, correction history, the
  `Skill Level` 0-20 convention). Only the ideas are used. No code from
  either project was copied.
- **Texel's tuning method** (Peter Osterlund) and **SPSA** (J. C. Spall):
  used for the tuner.

## Build and test tools (not part of the engine binaries)

### Catch2
- https://github.com/catchorg/Catch2, v3.7.1, Boost Software License 1.0
- Downloaded at build time by `tests/CMakeLists.txt` (CMake FetchContent) to
  build the test suite only. It is not included in this repository or in the
  released engine binaries.

### Emscripten
- https://emscripten.org, MIT license (with the bundled musl libc, MIT)
- Used to build the WebAssembly release (`nightwing.js`, `nightwing.wasm`).
  The generated files contain Emscripten runtime code. Keep any license
  headers Emscripten emits when you redistribute them.

### OpenBench
- `docs/openbench/Nightwing.json` is a configuration file for an OpenBench
  testing server. It references the third-party opening book
  `UHO_Lichess_4852_v1.epd`, which is **not** part of this repository. Check
  that book's license before redistributing it.

### GitHub Actions
- The CI workflows use third-party GitHub Actions (checkout, artifact
  upload/download, vs-shell, setup-emsdk), pinned by commit. They run on
  GitHub's runners and are not distributed with Nightwing.

## Name

"Nightwing" is also the name of a well-known fictional character. The GPL
covers the source code, not the project name. Check the name for conflicts
before commercial use or a wide launch.
