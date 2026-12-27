# Testing & Coverage

## Test suites

The `reltran_tests` GoogleTest executable is registered with CTest through
`gtest_discover_tests`. It includes unit tests for the core types, pages,
serialization, disk manager, page manager, heap/catalog, B+ tree and buffer
pool; storage integration tests; and randomized B+ tree oracle stress tests.

Run the existing presets:

```bash
cmake --preset debug
cmake --build --preset debug
ctest --preset debug

cmake --preset release
cmake --build --preset release
ctest --preset release

cmake --preset asan-ubsan
cmake --build --preset asan-ubsan
ctest --preset asan-ubsan
```

## GCC coverage

Coverage is opt-in through `RELTRAN_ENABLE_COVERAGE` and is independent of the
ASan/UBSan presets. The coverage workflow uses GCC 13, Ninja, and gcovr 8.9.
The option applies GCC's `--coverage` compile and link flags through the
existing interface target, so instrumented translation units include
production headers and template implementations as well as `src/` files.
No compiler warnings are disabled.

To reproduce the coverage build locally with GCC 13, gcov 13, Ninja and Python
3 installed:

```bash
python3 -m venv .venv-gcovr
.venv-gcovr/bin/python -m pip install gcovr==8.9
cmake -S . -B build/coverage -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_COMPILER=g++-13 \
  -DRELTRAN_ENABLE_COVERAGE=ON \
  -DRELTRAN_BUILD_TESTS=ON
cmake --build build/coverage --parallel
ctest --test-dir build/coverage --output-on-failure
.venv-gcovr/bin/gcovr \
  --root . \
  --filter '^src/' \
  --filter '^include/' \
  --gcov-executable gcov-13 \
  --xml-pretty \
  --output build/coverage/coverage.xml \
  --print-summary \
  build/coverage
```

The Cobertura XML and gcovr summary cover all production code under `src/` and
`include/`. The `include/` filter retains template implementations; only test,
benchmark, and generated build files are outside the production filters.

The first successful GCC 13 CI report, generated from commit
`2375e391447293e9640cc09128a8f4f8ef858f5d`, measured:

- Line coverage: 2,332 / 2,935 (79.5%)
- Branch coverage: 2,047 / 5,798 (35.3%)

These are separate gcovr measurements from the same Cobertura report. Branch
coverage counts branch outcomes and should not be read as a subset or
re-expression of line coverage. The least-covered production files by line
coverage were `src/main.cpp` (0.0%), `src/error.cpp` (35.0%), and
`src/logger.cpp` (54.5%). Among headers, `include/reltran/types.hpp` was at
69.6% and `include/reltran/checked_math.hpp` at 70.2%. In particular, the
current CTest workload does not exercise the CLI entry point in `src/main.cpp`.

The successful follow-up report for docs-only commit
`e6889da2c3397542d688eed86a0d27cc97045d19` measured 2,324 / 2,935 lines
(79.2%) and 2,041 / 5,798 branches (35.2%). Comparing the two Cobertura
artifacts, the totals varied by 8 covered lines and 6 covered branch outcomes;
the per-file coverage rates changed only for `src/buffer_pool.cpp` and
`src/lru_k_replacer.cpp`. The reason for this same-source run-to-run variation
has not been established, so the first report remains the initial baseline and
no threshold is inferred from either result.

The Codecov OIDC upload for this report was accepted and queued successfully:
[commit report](https://app.codecov.io/github/thisisanimesh01/reltran-db/commit/2375e391447293e9640cc09128a8f4f8ef858f5d).
The follow-up report is available at
[its commit report](https://app.codecov.io/github/thisisanimesh01/reltran-db/commit/e6889da2c3397542d688eed86a0d27cc97045d19).
No coverage threshold is configured.

## gcovr vs. Codecov metrics

For commit `4e11701e43156541887906fc5f867547b9d7bc27` (run `52075573492`),
`gcovr 8.9` and Codecov report distinct metrics from the same Cobertura XML
artifact (`coverage.xml`):

- **gcovr line coverage**: **79.5%** (`2,332 / 2,935` line records with
  `hits > 0`).
- **gcovr branch coverage**: **35.3%** (`2,048 / 5,798` branch outcomes taken).
- **gcovr function coverage**: **86.3%** (`452 / 524` functions).
- **Codecov coverage**: **37.25%** (`897` full hits, `1,011` partial lines,
  `500` misses across `2,408` lines and `1,452` branch-lines in `34` files on
  [the Codecov commit report](https://app.codecov.io/github/thisisanimesh01/reltran-db/commit/4e11701e43156541887906fc5f867547b9d7bc27)).

Two structural factors explain the gap between gcovr's `79.5%` line coverage
and Codecov's `37.25%` headline percentage:

1. **Full-hit vs. executed-line accounting**: Codecov computes its headline
   percentage as `hits / (hits + partials + misses)` (`897 / 2,408 = 37.25%`).
   Any executed line that has `< 100%` of its Cobertura `condition-coverage`
   branches taken is classified as a **partial** (`1,011` lines) rather than a
   full hit. In C++20, GCC `--coverage` emits many exception-unwinding and
   standard-library branches on ordinary statements, so `897 + 1,011 = 1,908`
   of `2,408` lines (`79.2%`) were actually executed despite only `37.25%`
   counting as full hits.
2. **Line record aggregation**: `gcovr` emits `2,935` `<line>` elements in
   `coverage.xml` (including duplicate line numbers for template instantiations
   or inlined scopes, corresponding to `2,580` unique `(file, line)` pairs),
   which Codecov normalizes to `2,408` lines.

By Codecov full-hit coverage on `4e11701`, the lowest-scoring files are
`src/main.cpp` (`0.0%`, `0/6`), `src/error.cpp` (`10.25%`, `4/39`),
`src/catalog.cpp` (`17.64%`, `39/221`, `144` partials), `src/disk_manager.cpp`
(`18.64%`, `22/118`, `74` partials), and `src/heap_table.cpp` (`21.55%`,
`36/167`, `114` partials).

## README badge status

A dynamic Codecov badge is **deferred until post-merge verification**, because
`main` does not yet have a published Codecov report (`No Branch matches the
given query` in the Codecov API prior to merging PR #25).
