# RelTran-DB Agent & Engineering Conventions

This document defines the development workflow and engineering standards for both **Codex** and **Antigravity**.

## Division of Responsibilities

- **Antigravity**: Repository setup, Phase 1 coordination, milestone branching, PR verification, and final verified merge of every milestone.
- **Codex**: Primary implementation agent for subsequent complex database subsystems and independent code review when available.
- **Concurrency rule**: Never allow two agents to modify the same files or branch simultaneously.

## Engineering Standards

- **Language**: Modern C++20 (`-std=c++20`, `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror`).
- **Build & Test**: CMake + Ninja (`CMakePresets.json` provides `debug`, `release`, `asan-ubsan`), GoogleTest via `FetchContent`.
- **Formatting**: `clang-format` using `.clang-format` (Google style, 2-space indent, 100-column limit).
- **Safety & Ownership**: RAII, explicit ownership, value/move semantics, strongly typed identifiers, checked arithmetic, bounds-checked serialization. No raw owning pointers, no undefined behavior, no direct serialization of native C++ structs to disk.

## Git & Milestone Workflow

1. Sync local `main` with `origin/main`.
2. Create a concise GitHub issue for the milestone under the corresponding Phase milestone.
3. Create a dedicated branch (`pX-mY-short-name`).
4. Implement, build, and run tests (Debug, Release, and ASan/UBSan).
5. Review the diff and fix genuine defects.
6. Commit with natural, descriptive messages and push.
7. Open a PR using `.github/PULL_REQUEST_TEMPLATE.md` with `Closes #ISSUE_NUMBER`.
8. Verify all GitHub Actions CI checks pass and perform independent review.
9. Merge via PR (never force-push, never bypass protections), sync `main`, verify post-merge CI, and update the master roadmap checklist.
