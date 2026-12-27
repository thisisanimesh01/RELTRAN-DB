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
benchmark, and generated build files are outside the production filters. The
initial measured line/branch baseline and least-covered modules will be
recorded here from the first successful GCC 13 CI report. No coverage
threshold is configured.
