# DUCKDB_SE: proof of concept summary

Copyright (c) 2026-present, Marco Tusa.

Status on 2026-11-29. The proof of concept of DuckDB as a secondary engine
for Percona Server 9.7 (branch `9.7-duckdb`) is complete: DWL-01 to DWL-08
are done, the last being history maintenance (DWL-08: deleting and
updating archived rows, locally or on every server through the binary log,
with undo per table). This document says what was built, what it proves,
what it does not do yet, and what comes next. Details are in the README,
the design document and the worklogs.

## 1. The question

Many MySQL databases have a small live dataset and a few huge tables kept
for reporting. Reports on those tables compete with the application on
the OLTP server and are slow anyway: InnoDB is not built to scan and
aggregate hundreds of millions of rows. The usual answers (sharding, a
separate warehouse with ETL) are often more than what is needed.

Could DuckDB, an embedded columnar engine, live inside mysqld next to
InnoDB, answer the heavy queries with exactly InnoDB's results, keep the
history InnoDB purges, and do it without changing the server core?

## 2. What was built

A loadable plugin, `ha_duckdb.so`, on MySQL's secondary engine framework
and external executor. No server code is changed: everything is in
`storage/duckdb`, plus build integration (DuckDB, DuckLake and CRoaring as
submodules under `extra/duckdb`, `cmake/duckdb.cmake`, one line in
`plugin.defs`). DuckDB v2.0.0 is used as released upstream.

| Feature (POC scope) | Worklog | State |
|---|---|---|
| Build integration, plugin infrastructure, native DuckDB storage (`repository.duckdb`) | DWL-01, 02 | done |
| `SECONDARY_LOAD` / `SECONDARY_UNLOAD`; history copies kept, reattached, resynced, adopted | DWL-03 | done |
| Change propagation from the binary log: crash-safe batches, large transactions in pieces, DDL followed (refresh, rename), compressed payloads | DWL-04 | done |
| History retention: purges tagged `duckdb_avoid_purge` become archive marks; `duckdb_history_scope` LIVE / FULL, `DUCKDB_HISTORY_READER` | DWL-05 | done |
| Query offload: translation to DuckDB SQL with MySQL's exact semantics or a named refusal (InnoDB answers) | DWL-06 | done for the POC scope |
| FULL scope guard: a FULL query never falls back to InnoDB | DWL-07 | done |
| History maintenance: `duckdb_history_delete` / `duckdb_history_update`, local or replicated, with undo | DWL-08 | done (delete, update, dry run, undo per table, local and replicated mode, 2026-11-28/29) |

Added during the POC beyond the original scope: read-your-own-writes,
DDL on loaded and history tables, collation weight columns for every
collation, the types YEAR, BIT, TIME, ENUM, SET, JSON and spatial,
generated columns, exact DECIMAL division and results above 38 digits,
prepared statement parameters and variables, CAST / CONVERT, DATE_FORMAT,
the clock functions, TIMESTAMP functions under fixed-offset time zones,
foreign keys, the binary log safety checks (guard and applier), query
slots for concurrency, a spill directory, an `INFORMATION_SCHEMA` table,
Performance Schema stages with progress, a PMM dashboard and a container
image.

In figures (2026-11-29): about 19,400 lines of C++ in 23 source files, 30
system variables, 51 status variables, 51 MTR tests (every offloaded query
run with offload OFF and FORCED and the results compared), 43 unit tests, a
manual test plan of 44 sections with a results log.

## 3. Principles kept

- **No server core change.** Only the plugin and build integration. This
  keeps upstream merges and security fixes simple, and makes a port to
  upstream MySQL 9.7 realistic (DWL-16).
- **Exactly InnoDB's results, or InnoDB answers.** Every construct is
  translated with MySQL's semantics (collations through MySQL's own weight
  strings, NULL ordering, DECIMAL scale and division, PAD SPACE, the
  session time zone) or refused with a reason. No wrong result was found
  in the TPC-H check or the edge-data tests.
- **InnoDB stays the primary engine.** Every write goes to InnoDB; the copy
  follows the binary log, after the InnoDB commit, with its applied
  position committed in the same DuckDB transaction as the data.
- **DuckDB upstream, unmodified.** No fork to carry.

## 4. Results

### Correctness

- TPC-H, 22 queries in HammerDB's MySQL form: 22 of 22 offloaded with
  InnoDB's results (scale factor 0.01 check), and all 22 run offloaded in
  HammerDB TPROC-H at scale factor 100.
- 51 MTR tests (one with a source and a replica), among them 8 collations with edge strings (combining
  marks, ß, Turkish i, trailing spaces), client character sets other than
  utf8mb4, TIMESTAMP functions under several session time zones, DECIMAL
  overflow, generated columns, binary log safety, kill and concurrency.

### Performance against InnoDB

A wind-farm monitoring workload (10.5 million readings, release build, 14
November 2026, DuckLake storage at the time): offloaded queries ran 54 to
574 times faster than InnoDB with identical results; point lookups and
short ranges stay on InnoDB (`perf/results-2026-11-14-release-A2.txt`).

### Performance against AliSQL and MariaDB

HammerDB TPROC-H at scale factor 100 (about 600 million LINEITEM rows),
release builds, the same workload on the three DuckDB engines, 28
November 2026. Sum of the mean query times in seconds (Q15 left out: no
valid time on the other two):

| VUsers | DUCKDB_SE | AliSQL | MariaDB | vs AliSQL | vs MariaDB | DUCKDB_SE fastest on |
|---|---|---|---|---|---|---|
| 1 | 21.7 | **20.6** | 25.7 | 1.06 | 0.85 | 12 of 21 |
| 2 | **37.3** | 38.5 | 43.1 | 0.97 | 0.87 | 12 of 21 |
| 4 | 69.1 | **67.7** | 75.9 | 1.02 | 0.91 | 8 of 21 |
| 8 | 134.7 | **125.3** | 153.6 | 1.08 | 0.88 | 5 of 21 |
| 16 | 279.7 | **246.5** | 275.9 | 1.13 | 1.01 | 6 of 21 |

Being strict about results costs little: within 8% of AliSQL's total up to
8 users, ahead of MariaDB at every load but 16 users (level). At 1 user the
sum of the 22 query means went from 63.8 s to 22.1 s during the
performance review of 25-26 November. Per-query tables:
`.github/README.md`, Performance; raw data:
`perf/tproch-sf100-2026-11-28.tsv`.

## 5. What we learned

- **MySQL plans for HeatWave, not for DuckDB.** For a secondary engine the
  optimizer rewrites correlated scalar subqueries into grouped derived
  tables over the whole inner table and NOT EXISTS into `LEFT JOIN
  (SELECT DISTINCT ...) IS NULL`; it anchors join keys on semi-join tables.
  Sent as is, DuckDB aggregated 600 million rows for Q17 and built a
  cross product for Q21. Printing them back as LATERAL, `[NOT] EXISTS` and
  implied equalities (with the result provably unchanged) took Q17 from 10x
  slower than AliSQL to faster than it, and Q21 from "never returns" to
  about 2 s.
- **Storage format matters more than expected.** DuckLake (Parquet) scans
  were 2-3x slower than DuckDB's native format; moving to one native file
  (25 November) was the largest single gain.
- **Exactness is mostly about collations and types.** MySQL's weight
  strings in hidden columns made every collation exact for comparison,
  grouping and ordering; LIKE and string functions on `_ci` collations are
  the main gap left (DWL-09).
- **Concurrency needs admission control.** At 16 streams memory-heavy
  queries overlapped above `duckdb_memory_limit` and spilled 94 GB; query
  slots (`duckdb_max_concurrent_queries`) fixed the spill but short
  queries now wait behind heavy ones (DWL-12).
- **The server's retry path has traps.** A killed query under
  `use_secondary_engine = ON` was retried on InnoDB because the statement
  cleanup clears KILL QUERY before the retry check; a fatal error fixes it
  without a server change.
- **The binary log is the contract.** Writes the binary log does not carry
  in full (`sql_log_bin = 0`, STATEMENT format, partial row images) must be
  refused before they happen (guard) or mark the copy stale (applier).

## 6. Limits of the POC

- SQL not translated yet: window functions, ROLLUP, GROUP_CONCAT, LIKE and
  string functions on `_ci` collations, TIMESTAMPDIFF / STR_TO_DATE,
  TIMESTAMP functions under named time zones, some casts (they run on
  InnoDB, correct but without the speedup).
- No offload inside multi-statement transactions (MySQL's rule).
- Tables need a primary key; DECIMAL columns above 38 digits, VECTOR
  columns and zero dates cannot be loaded.
- A refresh after DDL reloads the table and pauses the applier for all
  tables.
- The repository file never shrinks; its size under continuous updates is
  not measured.
- Backup only with the plugin stopped; no encryption; no systematic crash
  tests or consistency command.
- Archived rows can be deleted and updated with constant values only
  (no `SET c = c + 1`); undo is per server and newest first.
- A replicated `SECONDARY_UNLOAD` of a history table stops the replica's
  SQL thread: `duckdb_unload_history_confirm` is a session variable and
  does not travel with the statement (found 2026-11-29; to fix in beta).
- Built and tested on Percona Server 9.7 only.

## 7. The last POC feature: history maintenance (done)

DWL-08, history maintenance, done 2026-11-29. Phase 1 (2026-11-28):
`duckdb_history_delete` and the dry run `duckdb_history_count`, as
loadable functions, WHERE required, translated with MySQL's semantics and
the caller's privileges, local mode, force (copy `DIVERGED` until a
reload), request log in `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`.
Phase 2 is done (2026-11-29): `duckdb_history_update` with constant
values, stored exactly as a load stores them. Phase 3 is done
(2026-11-29): undo, opt-in per table with `"history_undo_days"`, at most 1
day by default, row marks instead of copies, never for live rows. Phase 4
is done (2026-11-29): the replicated mode, `replicate` TRUE as third
argument. The request is a row of `__duckdb.history_requests` written by
a plugin session with its own GTID; every server's binlog applier, the
source's included, applies it at its binary log position, in one DuckDB
transaction with its applied position, using the source's translation
(SET values as exact DuckDB literals). A server without the copy records
the request as failed and goes on (MTR `history_request_rpl`, source and
replica).

## 8. From POC to beta and general availability

Fifteen worklogs, DWL-09 to DWL-23 (worklog index), with a proposed target
each:

- **Beta, must-have:** crash safety and consistency check (DWL-10), apply
  throughput and refresh after DDL (DWL-11), resource governance (DWL-12),
  storage space (DWL-13), backup and provisioning (DWL-14).
- **Beta:** the high-priority SQL coverage (DWL-09: window functions, `_ci`
  LIKE, TIMESTAMPDIFF / STR_TO_DATE, named time zones, ROLLUP,
  GROUP_CONCAT), CI and quality gates (DWL-15), the target release and an
  upstream MySQL 9.7 build (DWL-16).
- **General availability:** history completion (DWL-17), table and type
  coverage (DWL-18), security (DWL-19), observability (DWL-20), packaging
  (DWL-21), upgrade policy (DWL-22), operations guide (DWL-23), the rest of
  DWL-09.

## 9. Documentation

| Document | For |
|---|---|
| `.github/README.md` | Overview, status, quick start, performance |
| `project_duckdb/TUTORIAL.md` | A first session, step by step |
| `project_duckdb/HOWTO.md` | Reference: build, configuration, variables, status, limits |
| `project_duckdb/duckdb-secondary-engine-design.md` | Goals, architecture, decisions, code paths, risks, readiness |
| `project_duckdb/worklog-index.md` | DWL-01 to DWL-08 (POC), DWL-09 to DWL-23 (beta, GA) |
| `project_duckdb/tpch/README.md` | TPC-H check, HammerDB, spill check script |
| `project_duckdb/monitoring/README.md` | PMM dashboard and custom queries |
| `project_duckdb/docker/README.md` | Container image |
| `storage/duckdb/mysql-test/duckdb/README.md`, `project_duckdb/manual-test-plan.md` | Automated and manual tests |
| `project_duckdb/perf/` | Raw performance results |
