# DWL#10: Crash safety and consistency check

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Prove that the DuckDB copy never silently differs from InnoDB, whatever
happens to the server, and give operators a command that checks it.

### CURRENT STATE

The applied position is committed in the same DuckDB transaction as the
data, the load uses two transactions with leftover cleanup at open, a
migration is verified by row counts. Restarts and some crashes were tested
by hand (manual test plan); there is no systematic crash test and no
consistency command (design document, "Production readiness": missing).

## Requirements

1. Crash tests: mysqld killed at every applier stage (reading, mid batch,
   mid DuckDB commit, during a large transaction in pieces, during a
   refresh after DDL, during SECONDARY_LOAD T1 and T2, during a history
   request and its undo); after restart the copy equals InnoDB row by row
   (live rows; archived rows equal to a reference).
2. A consistency command, for example `SELECT
   duckdb_check_copy('db.table' [, 'range'])`: checksums of InnoDB and of
   the copy at the same applied position, per table or per primary key
   range, reporting the differing ranges; usable on a live server without
   blocking writes for long.
3. A divergence found by the command can be repaired (reload of the table
   or of the differing ranges; history: live rows only).

## Dependent Tasks

- DWL#4 (applier, applied position), DWL#3 (load), DWL#8 (history requests).

## High Level Architecture

- Crash points: debug points (`DBUG_EXECUTE_IF` ... `DBUG_SUICIDE`) at each
  stage, driven by MTR (`--source include/kill_and_restart_mysqld.inc`),
  plus kill -9 loops under load on the release build.
- Checksum: InnoDB side under a consistent snapshot at a known binary log
  position (as SECONDARY_LOAD reads it), DuckDB side once the applier has
  reached that position; hash per range of primary keys (bounded memory),
  values in the same text form as the applier writes.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- MTR: one crash test per stage (debug points), the copy compared after
  restart.
- Release build: kill -9 every N seconds during sysbench writes and
  offloaded queries for hours; the consistency command finds no difference.
- The consistency command finds a difference planted in the copy.

## Open points

- Checksum function: hash of a canonical text per row (simple, slower) or
  per-type binary forms (faster, more code).
- Ranges: fixed size by primary key, or adaptive.
