# DWL#13: Storage space lifecycle

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Keep the repository file's size under control under continuous updates
and deletes, after dropped copies and after history maintenance, and make
its size visible.

### CURRENT STATE

Since 2026-11-25 the copies are in one native DuckDB file
(`repository.duckdb`). DuckDB reuses the space of deleted rows after
checkpoints, but the file never shrinks. The size has not been measured
under continuous changes (design document, "Production readiness": to
measure). The lake size is not exposed.

## Requirements

1. Measure: file size and free blocks over days of continuous updates and
   deletes (sysbench), after SECONDARY_UNLOAD of large copies, after
   history requests and undo expiry.
2. Checkpoint policy: when the plugin checkpoints (DuckDB's automatic
   checkpoint threshold, a periodic checkpoint when the applier is idle).
3. A way to give space back to the file system when much is free (DuckDB's
   offline compaction by copying the database, run with `duckdb_enable =
   OFF`, or a documented procedure).
4. Size visible: status variables for the file size and free space, the
   size per copy in `INFORMATION_SCHEMA.DUCKDB_TABLES` (DWL#20).

## Dependent Tasks

- DWL#2 (native storage), DWL#4 (applier), DWL#8 (undo expiry).

## High Level Architecture

Measurements first. Free space and block counts from DuckDB's
`pragma_database_size()`; per-table size from `duckdb_tables()` /
storage info. Compaction: `COPY FROM DATABASE` into a new file (the
mechanism of the DuckLake migration), verified by row counts, swapped at
open.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Release build: multi-day update / delete load; size and free space
  recorded; stable after the first days.
- MTR: unload of a copy frees its blocks (free space grows); the status
  variables report it.
- Compaction procedure: row counts and the consistency command (DWL#10)
  identical before and after.

## Open points

- Whether online compaction is needed for GA or the offline procedure is
  enough.
