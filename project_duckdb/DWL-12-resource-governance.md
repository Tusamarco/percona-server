# DWL#12: Resource governance

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

DuckDB runs inside mysqld: a runaway analytical query must never hurt the
OLTP workload or the server. Bound memory, threads and concurrency per
query and overall, and keep short queries responsive when heavy ones run.

### CURRENT STATE

Global limits exist: `duckdb_memory_limit`, `duckdb_threads`,
`duckdb_max_concurrent_queries` (query slots, 2026-11-27), `duckdb_tmp_path`
for spills, KILL and `max_execution_time`. A DuckDB error at the start of a
query sends it to InnoDB. Missing: a per-query memory limit; at 16 VUsers
(TPC-H SF100, 2026-11-28) short queries (Q2, Q11, Q22) became 2-3x slower
waiting behind heavy ones in the slot queue; the plugin counts the host's
cores (`std::thread::hardware_concurrency()`), not a container's CPU
limit.

## Requirements

1. A per-query memory limit (DuckDB's per-connection settings, or a
   check against `duckdb_memory()` that interrupts a query above it with a
   clear error).
2. Short queries not stuck behind heavy ones: for example a second queue
   for queries with a low cost estimate, or slots weighted by the
   optimizer's cost (the user decides with the 16-VU results).
3. DuckDB out of memory during a query: a clean error (or InnoDB, before
   rows were sent), never a crash; tested.
4. Container-aware defaults: CPU count from the cgroup limits, as the
   server's `my_num_vcpus()` does.
5. Per-user or per-account limits (optional, GA): offload allowed or not,
   priority.

## Dependent Tasks

- DWL#2 (executor pool), DWL#6 (offload), the query slots of 2026-11-27.

## High Level Architecture

- Requirement 2 from the slot queue of `duckdb_progress.cc` (QuerySlot):
  admission by estimated cost, with the counters per queue in status
  variables and the PMM dashboard.
- Requirement 4: use the server's `my_num_vcpus()` (mysys, cgroup-aware)
  instead of `hardware_concurrency()`.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- TPC-H at 8 and 16 streams (`tpch_spill_check.sh`, HammerDB): short query
  times close to their solo times while heavy ones run; no spill growth.
- MTR: a query above the per-query limit fails with the expected error;
  other sessions unaffected.
- A container with `--cpus=4`: defaults sized for 4 CPUs.

## Open points

- Queueing policy for requirement 2 (two queues, cost-weighted slots, or
  per-query thread limits).
- Whether per-account limits are needed for beta.
