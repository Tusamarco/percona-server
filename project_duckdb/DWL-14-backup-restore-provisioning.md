# DWL#14: Backup, restore and replica provisioning

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (must-have)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

For history tables the DuckDB copy holds the only copy of purged rows, so
it must be backed up with InnoDB, consistently, and a new replica must get
it.

### CURRENT STATE

Documented today: copy `repository.duckdb` and its WAL with mysqld
stopped, or with `duckdb_enable = OFF` (the plugin closes and checkpoints
the file), then ON (the applier resumes from the applied position stored
in the file). No XtraBackup integration; no procedure for a hot backup of
both; a replica built from a backup needs the history too (it cannot be
rebuilt from purged binary logs).

## Requirements

1. A hot backup that keeps InnoDB and the copy consistent: the copy's
   applied position must be at or before the InnoDB backup's position, so
   the applier replays the rest after restore.
2. XtraBackup integration (with the XtraBackup team) or a supported
   procedure: for example a plugin function that checkpoints and copies
   the repository file while the applier is paused, at a recorded
   position, called by the backup tool.
3. Restore: point-in-time recovery with binary logs applied to InnoDB and
   to the copy.
4. Replica provisioning: a clone or backup of the source gives the replica
   its copies with the history; documented for CLONE and XtraBackup.
5. Partial restore of one table's history (from a backup's repository file
   into the live one).

## Dependent Tasks

- DWL#2 (repository file), DWL#4 (applied position), DWL#5 (history).

## High Level Architecture

- Pause point: the applier commits its batch and stops at a position;
  DuckDB checkpoints; the file is copied (or snapshotted); the applier
  resumes. The InnoDB backup must end after that position.
- CLONE: the clone plugin copies only InnoDB; the repository file needs a
  separate step or a clone extension (to investigate).

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Backup during write load and offloaded queries, restore on another
  host, the consistency command (DWL#10) finds no difference, archived
  rows all present.
- A replica built from the backup applies the source's changes, history
  included.

## Open points

- XtraBackup integration in XtraBackup itself or a plugin-side function
  the tool calls.
- CLONE support.
