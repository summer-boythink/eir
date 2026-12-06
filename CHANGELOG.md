# Changelog

All notable changes to Eir are documented here.

## [0.2.0] - 2026-12-06

Initial public prototype release.

### Added

- LLVM 18 native compiler pipeline (`eir build`, `eir run`, `eir emit-llvm`)
- Erlang-style modules, function clauses, guards, pattern matching, case/receive
- Lightweight processes, mailboxes, selective receive, `spawn`, `spawn_link`
- `link` / `unlink` / `process_flag(trap_exit, true)` and `'EXIT'` propagation
- Per-process precise, non-moving mark-sweep GC with explicit root frames
- Function effect analysis that keeps pure numeric functions root-free
- Iterative deep-term copy and structural equality
- Multi-module compilation with `mod:fun(...)` remote calls and unified atoms
- Stable exported-function slots and `eir_hot_swap` C API
- `main/0` / `main/1` entry points and CLI arguments
- CMake install rules, relocatable runtime-library lookup, packaging script
- CI and tag-driven GitHub release workflows

### Known limitations

- 61-bit small integers; no bignums
- No binaries/maps, `receive after`, try/catch, list comprehensions
- No monitors, kill signals, OTP supervisor library, or distribution
- Hot reload currently provides stable slots/API, not a dynamic loader
- GC is non-moving and does not coalesce free blocks
