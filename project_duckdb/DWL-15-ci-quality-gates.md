# DWL#15: CI and quality gates

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Run the tests automatically on every change and add the checks that catch
memory and concurrency bugs a manual run misses.

### CURRENT STATE

MTR suite `duckdb` (52 tests) and unit tests (43) are run by hand before
each commit; the build uses clang 21 (debug and RelWithDebInfo). No CI,
no sanitizer runs (`WITH_DUCKDB` refuses `WITH_MSAN`), no random query
testing.

## Requirements

1. CI: build (debug and release), unit tests and the MTR suite on every
   push; the container image built from the Dockerfile.
2. ASAN and UBSAN builds of the plugin with the MTR suite (DuckDB built
   without sanitizers where its own code does not support them).
3. TSAN or a targeted race review of the applier, the executor pool, the
   query slots and the registry.
4. Differential testing: generated queries (for example SQLancer-style or
   a grammar) run with OFF and FORCED, results compared; any difference is
   a bug or a missing refusal.
5. Performance regression check: a small fixed TPC-H run per release
   build, times compared with the previous one.

## Dependent Tasks

- All implemented DWLs (the MTR suite and unit tests exist).

## High Level Architecture

CI on the build machine (GitHub Actions self-hosted runner or Jenkins);
the full DuckDB build is cached between runs (ccache, or a prebuilt
DuckDB per submodule commit).

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- The CI itself: a planted failing test fails the pipeline.
- Sanitizer runs: clean MTR suite.

## Open points

- CI system and runner (with Percona's build infrastructure).
