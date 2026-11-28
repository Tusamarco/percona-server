# DWL#20: Observability completion

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Give operators what they need to run the plugin without reading the error
log: lag per table, why queries are refused (all of them, not the last
one), the size of the copies.

### CURRENT STATE

Status variables (lag in seconds and bytes, state code, memory, spill,
offloaded query time, executor and query slots), Performance Schema
stages with progress, `INFORMATION_SCHEMA.DUCKDB_TABLES`, a PMM / Grafana
dashboard and custom queries (2026-11-20, extended 2026-11-28; not yet
checked on a live PMM). Missing: lag per table, aggregated refusal
reasons (only `duckdb_offload_last_refusal`), repository size, time split
between decode and commit in the applier.

## Requirements

1. Refusal reasons aggregated: an I_S or Performance Schema table with a
   count per reason code (and the last example query digest).
2. Apply lag per table and changes applied per table.
3. Repository size, free space, size per copy (DWL#13).
4. Applier time split: reading, decoding, DuckDB commit.
5. The PMM dashboard checked on a live PMM; alert rules shipped.
6. Offloaded query statistics per digest (time in DuckDB) next to
   `events_statements_summary_by_digest`.

## Dependent Tasks

- DWL#4, DWL#6, the PMM dashboard (`monitoring/`).

## High Level Architecture

New INFORMATION_SCHEMA tables in the plugin (as DUCKDB_TABLES):
`DUCKDB_REFUSALS`, `DUCKDB_TABLE_STATS`; counters kept in memory and
reset with a function or at restart.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- MTR: refused queries counted per reason; per-table counters after
  changes.
- PMM: every panel shows data on a live install.

## Open points

- Performance Schema table vs INFORMATION_SCHEMA table (PS needs a
  component service; I_S is what DUCKDB_TABLES uses).
