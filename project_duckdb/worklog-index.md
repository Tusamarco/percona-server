# DuckDB secondary engine: worklogs

Worklogs for the DuckDB secondary engine POC, one per function, in the style of
MySQL worklogs (Description, Requirements, Dependent Tasks, High Level
Architecture, Low Level Design), plus a Test Plan. The overall design is in
`duckdb-secondary-engine-design.md` (v0.3); each worklog refers to it instead of
repeating it, and the design document wins in case of conflict.

Numbering uses the local prefix DWL (DuckDB worklog) to avoid confusion with
MySQL WL numbers.

DWL#1 to DWL#8 are the POC. DWL#9 to DWL#23 (created 2026-11-28) are the
work from POC to beta and to general availability, from the design
document's "Production readiness", "SQL gaps by priority", "Phased plan"
and "Open questions"; each says its target (Beta or GA), the target being
a proposal to agree. DWL#24 (created 2026-12-04) came from a discussion
with Marco on indexes in the DuckDB copies.

| ID | Title | Status | Depends on |
|---|---|---|---|
| [DWL#1](DWL-01-build-integration.md) | Build integration of DuckDB, DuckLake and CRoaring | Implemented, verified | none |
| [DWL#2](DWL-02-plugin-infrastructure.md) | Plugin infrastructure, configuration and DuckLake storage | Implemented (2a, executor pool); MTR `duckdb_plugin`; 2026-11-25: storage moved to a native DuckDB file, `repository.duckdb`, with a one-time migration of DuckLake lakes | DWL#1 |
| [DWL#3](DWL-03-secondary-load-unload.md) | Secondary tables: SECONDARY_LOAD and SECONDARY_UNLOAD | 3a implemented, under test; 3b (reattach, resync, adopt_history_from, structure check, confirmed discard, two-transaction load) implemented, verified on a throwaway instance; MTR `duckdb_plugin`, `history`, `foreign_keys`, `json_geometry` | DWL#2 |
| [DWL#4](DWL-04-binlog-applier.md) | Change propagation: binlog applier | 4a verified; 4b implemented, under test; 4c-1 implemented, under test (gaps and repoint verified); 4c-2 implemented, under test; 4d (DDL refresh, compressed payloads) implemented, verified on a throwaway instance; MTR `applier`, `super_read_only`, `binlog_reset`, `ddl_wait`, `json_geometry` | DWL#3 |
| [DWL#5](DWL-05-history-retention.md) | History retention: purge marker and archive marks | Implemented (fixed purge tag, counters, `duckdb_history_scope` and `DUCKDB_HISTORY_READER`), verified on a throwaway instance; MTR `history` | DWL#4 |
| [DWL#6](DWL-06-query-offload.md) | Query offload through the external executor | Done for the POC (2026-11-28); the remaining SQL coverage continues in DWL#9. 6a (single table, external executor, read your own writes) and 6b (expressions, PAD SPACE collations, TIMESTAMP constants) verified on the reference instance; 6c-1 (joins, semi/anti joins, derived tables, views, CTEs) and 6c-2 (UNION, INTERSECT, EXCEPT) verified on the reference instance; 6c-3 (subqueries) implemented, verified on a throwaway instance; types, DECIMAL overflow, LIKE, grouped CHAR, function review implemented, MTR tests; T1 parameters and variables, T2 DuckDB errors at the start of execution, JSON and spatial columns (2026-11-23); NOW() family, CAST / CONVERT, DATE_FORMAT, NOT EXISTS as anti join (2026-11-24), MTR tests; TPC-H 22 of 22 | DWL#3, DWL#4, DWL#5 |
| [DWL#7](DWL-07-full-scope-guard.md) | FULL scope guard plugin | Implemented (duckdb_guard audit plugin), verified on a throwaway instance; MTR `guard` | DWL#6 |
| [DWL#8](DWL-08-history-maintenance.md) | History maintenance: `duckdb_history_delete` and `duckdb_history_update` (loadable functions; local by default, replicated through the binary log on request) | Done (2026-11-29): `duckdb_history_delete`, `duckdb_history_update`, `duckdb_history_count`, undo per table, local and replicated mode (MTR `history_request_local`, `_update`, `_undo`, `_replicated`, `_rpl`); part of the POC | DWL#4, DWL#5, DWL#6, DWL#7 |
| [DWL#9](DWL-09-sql-coverage-extension.md) | SQL coverage extension: window functions, `_ci` LIKE, TIMESTAMPDIFF / STR_TO_DATE, named time zones, ROLLUP, GROUP_CONCAT, CAST rest, ... | In progress (branch `duckdb-beta-dwl9`) — target Beta (high priority), GA (rest). Done: item 2 (`_ci` LIKE, string expressions, DISTINCT / set operations, LOCATE; 2026-12-01 to 12-04), item 13 (dependent GROUP BY columns, 2026-12-02), item 1 steps 1a and 1b (ranking window functions, aggregates over a window with frames, 2026-12-04) | DWL#6 |
| [DWL#10](DWL-10-crash-safety-consistency.md) | Crash safety and consistency check | Planned — target Beta (must-have) | DWL#3, DWL#4, DWL#8 |
| [DWL#11](DWL-11-apply-throughput-ddl-refresh.md) | Apply throughput, lag targets and refresh after DDL (non-blocking, incremental) | Planned — target Beta (must-have) | DWL#4 |
| [DWL#12](DWL-12-resource-governance.md) | Resource governance: per-query memory, short queries behind heavy ones, container-aware CPUs | Planned — target Beta (must-have) | DWL#2, DWL#6 |
| [DWL#13](DWL-13-storage-space-lifecycle.md) | Storage space lifecycle: repository size, checkpoints, compaction | Planned — target Beta (must-have) | DWL#2, DWL#4, DWL#8 |
| [DWL#14](DWL-14-backup-restore-provisioning.md) | Backup, restore and replica provisioning | Planned — target Beta (must-have) | DWL#2, DWL#4, DWL#5 |
| [DWL#15](DWL-15-ci-quality-gates.md) | CI and quality gates: CI, sanitizers, differential testing, performance regression | Planned — target Beta | all |
| [DWL#16](DWL-16-target-release-portability.md) | Target release and portability: Percona Server, upstream MySQL 9.7, 8.4 | Planned — target Beta (decision, MySQL 9.7), GA (8.4 if chosen) | DWL#1 |
| [DWL#17](DWL-17-history-retention-completion.md) | History retention completion: partition archiving, history name, erasure | Planned — target GA | DWL#3, DWL#5, DWL#8 |
| [DWL#18](DWL-18-table-type-coverage.md) | Table and type coverage: tables without primary key, VECTOR, DECIMAL above 38, partial JSON | Planned — target GA | DWL#3, DWL#4, DWL#6 |
| [DWL#19](DWL-19-security-encryption.md) | Security: encryption at rest, encrypted binary logs, privilege review | Planned — target GA | DWL#2, DWL#4 |
| [DWL#20](DWL-20-observability-completion.md) | Observability completion: refusal reasons aggregated, lag per table, repository size | Planned — target GA | DWL#4, DWL#6 |
| [DWL#21](DWL-21-packaging.md) | Packaging: packages, container image, size, ICU | Planned — target GA | DWL#1, DWL#16 |
| [DWL#22](DWL-22-upgrade-policy.md) | Upgrade policy: repository version, DuckDB upgrades, server upgrades | Planned — target GA | DWL#1, DWL#2 |
| [DWL#23](DWL-23-operations-guide.md) | Operations guide: sizing, monitoring, runbooks | Planned — target GA | all |
| [DWL#24](DWL-24-data-layout-and-indexes.md) | Data layout and indexes: zone maps with clustering, DuckDB ART indexes, predicate rewrite into ranges; internal cases (applier, load, history) and user cases (time windows, needle lookups, star joins) | Planned (created 2026-12-04) — target Beta; measurement spike after DWL#9 | DWL#3, DWL#4, DWL#9, DWL#11, DWL#12, DWL#13 |

Done 2026-11-15/16: replica test (test plan section 18, with the guard and
super_read_only fixes), `INFORMATION_SCHEMA.DUCKDB_TABLES` (the registry as a
table: copies with their state, history flag, primary key, weight columns,
load position; section 35), the types YEAR, BIT, TIME, ENUM and SET
(DWL-03, DWL-06; sections 36-38).

Done 2026-11-17: tutorial (`TUTORIAL.md`), foreign keys allowed, DECIMAL
beyond 38 digits (`duckdb_decimal_overflow`), LIKE on binary collations,
grouped CHAR in joins, function review (dates, numbers, strings; DWL-06),
TPC-H check 19/22 (sections 39-42, `tpch/README.md`). Next (design doc
plan): data check for grouped strings (Q16, Q22), Q21, HammerDB run on the
release build, the 9.7 / 8.4 decision, production hardening (crash and
consistency tests, compaction, lag, resource governance, backup), then
translations by real usage (design doc "Production readiness" and "SQL
gaps by priority").

Done 2026-11-18: review fixes (REVERSE by code points, FLOAT sent as FLOAT,
literals over 38 digits refused, DECIMAL overflow by error type),
`duckdb_offload_float_aggregates` (default APPROXIMATE),
`duckdb_offload_wait_timeout_ms`, offload counters (MTR `offload_counters`,
26 tests). **TODO from now**: design doc "TODO from 2026-11-18: limits that
stop a result set" (T1 prepared statements and variables, T2 DuckDB errors
during execution, T3 FULL scope survival, T4 loadability, T5 concurrency,
leftovers B1, D1, E1).

Done 2026-11-19 to 2026-11-24: T0 (the statement after a DDL waits for the
copy refresh, `duckdb_ddl_wait_refresh`, with progress), T1, T2, JSON and
spatial columns loadable, T3 translations (NOW() family, CAST / CONVERT,
DATE_FORMAT), TPC-H 22 of 22 (Q21 at scale factor 100: 5.2 s on the release
build). MTR suite: 37 tests; unit tests `duckdb_apply-t`: 41. Next: functions
on TIMESTAMP columns (design doc "TODO from 2026-11-18").

Done 2026-11-25: the lake storage moved from DuckLake to a native DuckDB
database file, `repository.duckdb` (DuckLake scans were 2-3x slower); a DuckLake
lake of an earlier version is migrated at the first start (DWL-02, design
document "Storage"). DuckLake compaction and snapshot expiry no longer apply.

Done 2026-11-25/26 (DWL-06, "Performance review against AliSQL and
MariaDB"): correlated subqueries as LATERAL, EXISTS / IN / NOT EXISTS inside
OR, fewer DECIMAL casts, CHAR without rtrim(), constant SUBSTRING; the file
renamed `repository.duckdb`. HammerDB TPROC-H SF100 (2026-11-28, AliSQL and MariaDB rerun): within 1.08x of AliSQL's total at 1-8 VUsers and ahead of MariaDB; at 16 VUsers 1.13x AliSQL's and 1.01x MariaDB's total (all three engines completed) (`.github/README.md`, Performance). MTR suite: 44 tests; unit tests: 42.

Done 2026-11-27: `duckdb_max_concurrent_queries` (query slots; a killed
query is never retried on InnoDB), `duckdb_tmp_path`, leftover spill files
removed at startup, `tpch/tpch_spill_check.sh`, PMM dashboard row
"Offloaded queries now"; DWL#8 design note (history maintenance). MTR
suite: 46 tests; unit tests: 42.

Development order follows the table. DWL#6 must not be enabled before DWL#4:
without the applier, DML on InnoDB does not reach DuckDB and offloaded queries
would return stale data. Its translation code can be developed earlier, with
offload kept off.

How to build, configure and use what is implemented: `HOWTO.md` (reference)
and `TUTORIAL.md` (step by step guide).

What offloaded queries can contain, against the SQL standard: the **SQL
coverage tracker** in `duckdb-secondary-engine-design.md` (update it with
every step that changes coverage). TPC-H / HammerDB readiness and its plan:
`tpch/README.md` (19 of 22 queries offloaded on 2026-11-17; 22 of 22 since
2026-11-23).

Manual test commands for what is implemented: `manual-test-plan.md` (and the MTR suite
`storage/duckdb/mysql-test/duckdb`).

Outside the POC, to be written later: encryption, DROP PARTITION as purge,
backup integration, compaction and snapshot expiry (2026-11-25: obsolete with
native storage), `orders_history` name.
(The freshness wait, `duckdb_offload_wait_applied`, and DDL on history
tables, by refresh with the archived rows kept, were added to the POC.)

Conventions for all worklogs:

- No core server code changes: all code lives in `storage/duckdb/`,
  `extra/duckdb/` and `cmake/duckdb.cmake`.
- Every behavior change gets a test in the MTR suite
  `storage/duckdb/mysql-test/duckdb` (since 2026-11-15), or in
  `manual-test-plan.md` when it needs restarts, a replica or long runs.
- Items marked "to verify" must be confirmed in the 9.7 source or by a test
  before the code relies on them. Items marked "proposal" need Marco's decision.
