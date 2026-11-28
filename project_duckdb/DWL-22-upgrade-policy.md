# DWL#22: Upgrade policy

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: GA

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Define how users move to a new plugin version and a new DuckDB version
without losing the copies, and what happens with the server version.

### CURRENT STATE

DuckDB v2.0.0 (released 2026-10-21) is pinned as a submodule. The
repository file uses DuckDB's storage format; a one-time migration from
DuckLake exists (2026-11-25). There is no version stamp of the plugin's
own schema (`lake.__mysql`) and no upgrade procedure.

## Requirements

1. A version stamp of the repository layout (`lake.__mysql` tables) and
   migrations run at open when it is older.
2. DuckDB upgrades: storage format compatibility checked per DuckDB
   release; a migration path when the format changes (copy into a new
   file, as the DuckLake migration).
3. Downgrade policy (supported or refused with a clear message).
4. Server upgrades: in-place upgrade of mysqld with loaded copies (the
   copies stay valid; the applied position stays meaningful).

## Dependent Tasks

- DWL#2 (repository file), DWL#1 (DuckDB submodule).

## High Level Architecture

A `lake.__mysql.version` row checked at open; migrations as ordered SQL
steps in one DuckDB transaction; refused to open with a newer version
than the plugin knows.

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- Open a repository made by the previous release; migrations applied;
  copies and history intact (consistency command, DWL#10).
- Refusal to open a newer repository.

## Open points

- How long a DuckDB version is supported before an upgrade is required.
