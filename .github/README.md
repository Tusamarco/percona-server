# DuckDB secondary engine for Percona Server 9.7

> **Branch `9.7-duckdb`** — Percona Server 9.7 plus a DuckDB secondary engine
> plugin under [`storage/duckdb`](/storage/duckdb). This page describes the
> plugin; the upstream Percona Server README is at [`/README.md`](/README.md).
>
> **Status: proof of concept.** Not for production use.

InnoDB stays the source of truth. A loadable plugin keeps a columnar copy of
selected tables in [DuckDB](https://duckdb.org) (one native DuckDB
database file, `repository.duckdb`), fed from the binary log, and the
optimizer sends analytical queries to it automatically. Every query that
runs in DuckDB returns exactly what InnoDB would return, or it is not sent
there.

Optionally, the DuckDB copy keeps **rows purged from InnoDB**, so the
operational tables stay small while the full history remains queryable under
the same table names.

```mermaid
flowchart LR
    App[Application] -->|SQL| Opt[MySQL optimizer]
    Opt -->|OLTP, point reads| InnoDB[(InnoDB<br/>live data)]
    Opt -->|analytical queries<br/>translated to DuckDB SQL| Duck[(DuckDB repository.duckdb<br/>live + history)]
    InnoDB -->|binary log| Applier[Plugin applier] --> Duck
```

## What makes it different

- **A plugin, not a fork of the server.** It's a loadable `ha_duckdb.so` built
  on the existing secondary engine and external executor interfaces. No server
  code changes outside `storage/duckdb`, apart from build integration (DuckDB,
  DuckLake and CRoaring as submodules, `cmake/duckdb.cmake`, one line in
  `plugin.defs`; DuckLake only migrates a lake of an earlier version).
- **Results identical to InnoDB.** The translator either produces DuckDB SQL
  with exactly MySQL's semantics or refuses the query with a named reason, and
  the query then runs on InnoDB. MySQL semantics covered include:
  - DECIMAL arithmetic and division with `div_precision_increment`;
  - NULL ordering and unsigned ranges;
  - the session time zone for TIMESTAMP.
- **Every collation, exactly.** Columns with `_ci`, `_ai`, `general_ci` or
  non-UTF-8 collations get a hidden column holding MySQL's own weight string.
  Comparisons, GROUP BY, DISTINCT, ORDER BY and MIN/MAX use those weights, so
  `utf8mb4_0900_ai_ci` behaves as it does in InnoDB.
- **History retention.** Deletes tagged as purges (GTID tag
  `duckdb_avoid_purge`) become archive marks instead of deletes.
  `duckdb_history_scope = LIVE | FULL` (session variable or `SET_VAR` hint)
  chooses between live rows only and the full history. FULL scope requires
  the `DUCKDB_HISTORY_READER` privilege. Obsolete history is removed or corrected with
  `SELECT duckdb_history_delete('DELETE FROM t WHERE ...', FALSE)` and
  `duckdb_history_update('UPDATE t SET flag = 1 WHERE ...', FALSE)`,
  functions of the plugin that evaluate the statement exactly as MySQL
  would (`DUCKDB_HISTORY_ADMIN`; local to each server for now). Tables that
  ask for it (`"history_undo_days": 1`) can undo such a request for a day.
- **Consistent with InnoDB.** A transaction becomes visible in DuckDB only
  after its InnoDB commit. The applied position is committed in the same
  DuckDB transaction as the data. `duckdb_offload_wait_applied` gives
  read-your-own-writes.
- **Replicas.** It works on a replica of a source that doesn't have the
  plugin, including the multi-threaded applier, restarts, tagged purges and
  `super_read_only`.

## How it works

**A write** reaches the DuckDB copy through the binary log, after its
InnoDB commit:

```mermaid
flowchart LR
    W[INSERT / UPDATE / DELETE] --> GD[Guard: refused if the binary log<br/>would not carry it in full]
    GD --> C[COMMIT]
    C --> BL[binary log +<br/>InnoDB commit]
    BL -->|after_commit hook| RD[Plugin reader thread<br/>reads the binary log]
    RD --> DC[Decode rows<br/>UTF-8 text + collation weights]
    DC --> CL[Collapse per primary key<br/>tagged purges = archive marks]
    CL --> BT[Batch: deletes, archive marks,<br/>inserts + applied position]
    BT -->|one DuckDB commit| DL[(DuckDB repository.duckdb)]
    RD -->|DDL on a loaded table| RF[Rename or refresh the copy]
    RF --> DL
    RD -->|change it cannot apply exactly| SC[Copy marked stale,<br/>applier goes on]
```

**A query** goes to DuckDB only when it is expensive enough and every part
of it can be translated exactly; otherwise InnoDB answers:

```mermaid
flowchart LR
    Q[SELECT] --> OPT[MySQL optimizer<br/>InnoDB plan and cost]
    OPT -->|cheap| INNO[(InnoDB)]
    OPT -->|expensive, loaded tables| TR[Plugin: translate to DuckDB SQL<br/>exactly, or refuse with a reason]
    TR -->|refused| INNO
    TR --> FR[Wait for the session's<br/>last commit]
    FR --> SL[Wait for a query slot<br/>duckdb_max_concurrent_queries]
    SL -->|killed| KL[Interrupted error,<br/>never retried on InnoDB]
    SL --> ST[Start in DuckDB,<br/>fetch the first chunk]
    ST -->|DuckDB error| INNO
    ST --> EX[Stream the rows back through<br/>MySQL's result path]
    EX --> CL[Client]
    INNO --> CL
```

The function-by-function version of both paths is in the
[design document](/project_duckdb/duckdb-secondary-engine-design.md#paths-through-the-code).

## Status

| Area | State |
|---|---|
| Build integration, plugin infrastructure (DWL-01, 02) | done |
| `SECONDARY_LOAD` / `UNLOAD`, detach and reattach, history copies (DWL-03) | done |
| Binlog applier: DML, large transactions, DDL follow-up, compressed payloads (DWL-04) | done |
| History retention, tagged purges, LIVE/FULL scope (DWL-05) | done |
| History maintenance: `duckdb_history_delete` / `duckdb_history_update` on archived rows, local or replicated, with undo (DWL-08) | done (`duckdb_history_delete`, `duckdb_history_update`, `duckdb_history_count`, undo per table, local and replicated mode, 2026-11-28/29) |
| From POC to beta and GA: SQL coverage, crash safety and consistency check, apply throughput, resource governance, storage space, backup, CI, target release; then history completion, types, security, observability, packaging, upgrades, operations guide (DWL-09 … DWL-23) | planned — [worklog index](/project_duckdb/worklog-index.md) |
| Query offload: expressions, joins, subqueries, derived tables, views, CTEs, UNION / INTERSECT / EXCEPT, LIKE, collations, prepared statement parameters and variables, CAST / CONVERT, DATE_FORMAT, NOW() and the other clock functions (DWL-06) | done for the POC; the remaining SQL (window functions, ROLLUP, `_ci` LIKE, GROUP_CONCAT, ...) is [DWL-09](/project_duckdb/DWL-09-sql-coverage-extension.md) |
| JSON and spatial columns (loaded; the column itself, IS NULL and COUNT offloaded) | done |
| DuckDB errors at the start of execution (out of memory, temporary disk full): the query runs on InnoDB | done |
| Performance work against AliSQL and MariaDB: native DuckDB storage (`repository.duckdb`), correlated subqueries as LATERAL, NOT EXISTS / EXISTS inside OR as anti / semi joins, fewer casts, CHAR compared without rtrim | done (2026-11-25/26) — see [Performance](#performance) |
| FULL scope guard (DWL-07) | done |
| TPC-H, 22 queries (correctness check at scale factor 0.01) | **22 of 22 offloaded with identical results**, none wrong — [details](/project_duckdb/tpch/README.md); all 22 also run offloaded in HammerDB TPROC-H at scale factor 100 on a release build |
| Tests | 55 MTR tests (one with a source and a replica), each offloaded query run with offload OFF and FORCED and the results compared; 43 unit tests |

Not yet supported:
- Window functions, ROLLUP, GROUP_CONCAT.
- Functions on TIMESTAMP columns when the session time zone has daylight
  saving (UTC and fixed offsets are translated).
- Functions and comparisons on JSON and spatial columns (the columns
  themselves are loaded and can be selected).
- VECTOR columns, DECIMAL columns above precision 38, tables without a
  primary key.
- Offload inside multi-statement transactions (`autocommit = 0`, `BEGIN`):
  MySQL never uses a secondary engine there.

The full list is in [HOWTO § 12](/project_duckdb/HOWTO.md); the plan to
cover them is [DWL-09](/project_duckdb/DWL-09-sql-coverage-extension.md).

## Quick start

Build (the first build compiles DuckDB and takes a while):

```bash
git clone -b 9.7-duckdb https://github.com/Tusamarco/percona-server-duckdb-se.git percona-server
cd percona-server
git submodule update --init extra/duckdb/duckdb extra/duckdb/ducklake extra/duckdb/croaring
mkdir ../build && cd ../build
cmake ../percona-server -DCMAKE_BUILD_TYPE=RelWithDebInfo -DWITH_DUCKDB=ON
cmake --build . -j 8
```

Configure (`my.cnf`, minimum):

```ini
[mysqld]
plugin-load-add           = ha_duckdb.so
loose-duckdb_memory_limit = 4G      # mandatory
loose-duckdb_threads      = 4       # mandatory
log_bin                   = binlog
binlog_format             = ROW
binlog_row_image          = FULL
binlog_row_metadata       = FULL
gtid_mode                 = ON
enforce_gtid_consistency  = ON
sync_binlog               = 1
```

Use it:

```sql
CREATE TABLE orders (
  id BIGINT PRIMARY KEY,
  customer VARCHAR(64),
  amount DECIMAL(12,2),
  created_at DATETIME
) SECONDARY_ENGINE = duckdb
  SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true}';

ALTER TABLE orders SECONDARY_LOAD;

-- analytical queries go to DuckDB when the cost is high enough
SET use_secondary_engine = ON;          -- FORCED: DuckDB or an error with the reason
SELECT customer, SUM(amount) FROM orders GROUP BY customer;
SHOW STATUS LIKE 'duckdb_offload%';     -- queries, refused, last refusal reason

-- purge old rows from InnoDB, keep them in DuckDB
SET gtid_next = 'AUTOMATIC:duckdb_avoid_purge';
DELETE FROM orders WHERE created_at < NOW() - INTERVAL 1 YEAR;
SET gtid_next = 'AUTOMATIC';

-- query the full history
SELECT /*+ SET_VAR(duckdb_history_scope = FULL) */ COUNT(*) FROM orders;
```

The [tutorial](/project_duckdb/TUTORIAL.md) walks through all of this step by
step. Read the replica section of the [HOWTO](/project_duckdb/HOWTO.md) before
loading tables on a replica.

## Performance

HammerDB TPROC-H at scale factor 100 (about 600 million LINEITEM rows),
release build, results of 28 November 2026. duckdb_SE is this secondary
engine; the AliSQL and MariaDB DuckDB engines ran the same HammerDB
workload at the same scale factor. Each value is the mean query time in
seconds over 3 runs (per run: the mean over its VUsers). Ratios are duckdb_SE's time divided by the
other engine's: below 1.00 duckdb_SE is faster.

Sum of the query means per number of VUsers (seconds; lower is better, the
lowest in bold; Q15 left out, see the notes), on how many of the 21
queries duckdb_SE is the fastest of the three, and on how many queries the
standard deviation is above 10% of the mean (run-to-run variation):

| VUsers | duckdb_SE | AliSQL | MariaDB | duckdb_SE / AliSQL | duckdb_SE / MariaDB | duckdb_SE fastest on | SD > 10% (duckdb_SE / AliSQL / MariaDB) |
|---|---|---|---|---|---|---|---|
| 1 | 21.7 | **20.6** | 25.7 | 1.06 | 0.85 | 12 of 21 | 0 / 1 / 2 |
| 2 | **37.3** | 38.5 | 43.1 | 0.97 | 0.87 | 12 of 21 | 3 / 3 / 13 |
| 4 | 69.1 | **67.7** | 75.9 | 1.02 | 0.91 | 8 of 21 | 13 / 8 / 17 |
| 8 | 134.7 | **125.3** | 153.6 | 1.08 | 0.88 | 5 of 21 | 10 / 17 / 13 |
| 16 | 279.7 | **246.5** | 275.9 | 1.13 | 1.01 | 6 of 21 | 19 / 15 / 11 |

Notes:
- Q15 has no valid time on AliSQL and MariaDB (not reported in their
  results; in the earlier runs 0.006 s, a failed query): it is left out of
  the sums, the ratios and the fastest-engine counts. duckdb_SE runs it
  (0.43 s at 1 VUser).
- All three engines completed every number of VUsers, 16 included.
- Up to 8 VUsers duckdb_SE is within 1.08x of AliSQL's total and ahead of
  MariaDB's; at 16 VUsers it is 1.13x AliSQL's total and level with
  MariaDB's (1.01x).
- At 16 VUsers, against the duckdb_SE run of 26 November (total 283.8 s,
  now 279.7 s), the heavy queries got faster (Q13 35.4 s to 15.2 s, Q18
  35.0 s to 18.0 s, Q21 32.7 s to 23.5 s, Q3 and Q5 about 25% less) and the
  short ones slower (Q2 2.9 s to 8.0 s, Q11 2.9 s to 8.0 s, Q22 7.5 s to
  13.2 s, Q1 and Q4 more than 2x), consistent with short queries waiting
  behind heavy ones (the time of a query includes its wait). The run-to-run variation of
  duckdb_SE is low up to 8 VUsers (at 8: 10 queries above 10%, AliSQL 17)
  and higher at 16 (19 queries).
- Slower than AliSQL at 1 VUser: Q16, Q10, Q20, Q22, Q3, Q13, Q9, Q7, Q18 (by
  ratio, highest first).

Per query and number of VUsers (seconds, mean; the fastest of the three in
bold; the standard deviations are in the raw results):

**1 VUser**

| Query | duckdb_SE | AliSQL | MariaDB | duckdb_SE / AliSQL | duckdb_SE / MariaDB |
|---|---|---|---|---|---|
| Q1 | **0.97** | 1.26 | 1.33 | 0.77 | 0.73 |
| Q2 | **0.25** | 0.29 | 0.32 | 0.86 | 0.79 |
| Q3 | 1.05 | **0.84** | 1.01 | 1.26 | 1.04 |
| Q4 | **0.53** | 0.76 | 0.87 | 0.70 | 0.61 |
| Q5 | **0.77** | 0.93 | 1.01 | 0.83 | 0.77 |
| Q6 | **0.18** | 0.28 | 0.28 | 0.64 | 0.65 |
| Q7 | 0.74 | **0.65** | 0.72 | 1.14 | 1.03 |
| Q8 | **0.68** | 0.73 | 0.86 | 0.93 | 0.79 |
| Q9 | 2.69 | **2.36** | 3.50 | 1.14 | 0.77 |
| Q10 | 1.73 | **0.95** | 1.09 | 1.82 | 1.58 |
| Q11 | **0.25** | 0.31 | 0.40 | 0.81 | 0.63 |
| Q12 | **0.56** | 0.70 | 0.88 | 0.79 | 0.63 |
| Q13 | 2.60 | **2.10** | 3.69 | 1.24 | 0.70 |
| Q14 | **0.54** | 0.68 | 0.99 | 0.80 | 0.55 |
| Q15 | 0.43 | n/a | n/a | — | — |
| Q16 | 1.09 | **0.52** | 0.60 | 2.09 | 1.80 |
| Q17 | **0.58** | 0.75 | 0.78 | 0.77 | 0.75 |
| Q18 | 2.35 | **2.15** | 2.32 | 1.09 | 1.01 |
| Q19 | **0.41** | 0.84 | 0.95 | 0.49 | 0.43 |
| Q20 | 1.13 | **0.72** | 0.79 | 1.56 | 1.43 |
| Q21 | **2.17** | 2.41 | 2.92 | 0.90 | 0.74 |
| Q22 | 0.43 | **0.31** | 0.36 | 1.37 | 1.18 |

**2 VUsers**

| Query | duckdb_SE | AliSQL | MariaDB | duckdb_SE / AliSQL | duckdb_SE / MariaDB |
|---|---|---|---|---|---|
| Q1 | **1.00** | 2.33 | 1.34 | 0.43 | 0.74 |
| Q2 | 1.35 | **0.50** | 1.15 | 2.68 | 1.17 |
| Q3 | 1.81 | **1.61** | 1.97 | 1.13 | 0.92 |
| Q4 | **0.99** | 1.66 | 1.70 | 0.60 | 0.59 |
| Q5 | **1.41** | 1.95 | 1.53 | 0.73 | 0.92 |
| Q6 | 0.64 | 0.53 | **0.31** | 1.21 | 2.08 |
| Q7 | 2.57 | **1.03** | 2.27 | 2.49 | 1.13 |
| Q8 | **1.25** | 1.31 | 1.48 | 0.95 | 0.84 |
| Q9 | **3.69** | 4.43 | 4.54 | 0.83 | 0.81 |
| Q10 | 3.36 | **2.04** | 3.30 | 1.65 | 1.02 |
| Q11 | **0.43** | 0.54 | 0.75 | 0.79 | 0.57 |
| Q12 | **0.73** | 1.30 | 1.55 | 0.56 | 0.47 |
| Q13 | **3.38** | 4.17 | 5.27 | 0.81 | 0.64 |
| Q14 | 1.37 | **1.22** | 1.68 | 1.12 | 0.81 |
| Q15 | 0.50 | n/a | n/a | — | — |
| Q16 | 1.89 | **1.02** | 1.44 | 1.85 | 1.31 |
| Q17 | **1.12** | 1.34 | 1.21 | 0.83 | 0.92 |
| Q18 | **3.01** | 3.79 | 3.11 | 0.79 | 0.97 |
| Q19 | **1.18** | 1.60 | 1.67 | 0.74 | 0.71 |
| Q20 | 2.09 | 1.61 | **1.37** | 1.30 | 1.52 |
| Q21 | **3.21** | 4.02 | 4.70 | 0.80 | 0.68 |
| Q22 | 0.80 | **0.56** | 0.74 | 1.44 | 1.09 |

**4 VUsers**

| Query | duckdb_SE | AliSQL | MariaDB | duckdb_SE / AliSQL | duckdb_SE / MariaDB |
|---|---|---|---|---|---|
| Q1 | **1.60** | 3.08 | 2.12 | 0.52 | 0.75 |
| Q2 | 2.08 | **0.61** | 1.69 | 3.40 | 1.23 |
| Q3 | 3.12 | **2.11** | 2.21 | 1.48 | 1.41 |
| Q4 | **2.35** | 3.33 | 3.34 | 0.70 | 0.70 |
| Q5 | **2.69** | 5.19 | 3.74 | 0.52 | 0.72 |
| Q6 | 0.76 | **0.72** | 0.80 | 1.04 | 0.94 |
| Q7 | 3.12 | **1.78** | 2.55 | 1.76 | 1.22 |
| Q8 | **2.73** | 3.36 | 2.74 | 0.81 | 1.00 |
| Q9 | **7.13** | 7.91 | 8.92 | 0.90 | 0.80 |
| Q10 | 5.05 | **2.82** | 5.23 | 1.79 | 0.97 |
| Q11 | 1.81 | **0.74** | 1.36 | 2.43 | 1.33 |
| Q12 | 1.97 | **1.88** | 2.50 | 1.05 | 0.79 |
| Q13 | 5.43 | **4.87** | 5.63 | 1.11 | 0.96 |
| Q14 | 2.54 | **1.70** | 2.85 | 1.49 | 0.89 |
| Q15 | 1.92 | n/a | n/a | — | — |
| Q16 | 4.09 | **1.72** | 3.95 | 2.38 | 1.03 |
| Q17 | 1.99 | **1.90** | 2.45 | 1.05 | 0.81 |
| Q18 | **5.64** | 10.85 | 9.53 | 0.52 | 0.59 |
| Q19 | **1.65** | 2.39 | 2.56 | 0.69 | 0.65 |
| Q20 | 3.51 | **1.86** | 1.98 | 1.89 | 1.77 |
| Q21 | **6.80** | 8.01 | 8.16 | 0.85 | 0.83 |
| Q22 | 3.07 | **0.84** | 1.61 | 3.64 | 1.90 |

**8 VUsers**

| Query | duckdb_SE | AliSQL | MariaDB | duckdb_SE / AliSQL | duckdb_SE / MariaDB |
|---|---|---|---|---|---|
| Q1 | **3.09** | 7.95 | 5.08 | 0.39 | 0.61 |
| Q2 | 2.79 | **1.05** | 2.10 | 2.66 | 1.33 |
| Q3 | 7.12 | **6.50** | 8.04 | 1.10 | 0.89 |
| Q4 | 4.72 | **3.88** | 5.42 | 1.22 | 0.87 |
| Q5 | 5.63 | 4.96 | **4.20** | 1.13 | 1.34 |
| Q6 | 2.02 | **0.91** | 1.34 | 2.22 | 1.50 |
| Q7 | 6.26 | **3.23** | 4.14 | 1.94 | 1.51 |
| Q8 | 5.33 | **3.87** | 4.00 | 1.38 | 1.33 |
| Q9 | 11.51 | **9.82** | 15.38 | 1.17 | 0.75 |
| Q10 | 10.88 | 6.08 | **5.86** | 1.79 | 1.86 |
| Q11 | 2.48 | **1.09** | 1.80 | 2.27 | 1.38 |
| Q12 | 3.87 | **2.37** | 2.99 | 1.63 | 1.29 |
| Q13 | **9.18** | 15.26 | 23.83 | 0.60 | 0.39 |
| Q14 | 4.60 | **2.11** | 3.69 | 2.17 | 1.25 |
| Q15 | 2.96 | n/a | n/a | — | — |
| Q16 | 9.73 | **4.65** | 9.33 | 2.09 | 1.04 |
| Q17 | 3.70 | 3.10 | **2.46** | 1.19 | 1.50 |
| Q18 | **11.23** | 24.09 | 25.45 | 0.47 | 0.44 |
| Q19 | **3.05** | 6.86 | 7.25 | 0.45 | 0.42 |
| Q20 | 9.54 | **3.10** | 3.91 | 3.07 | 2.44 |
| Q21 | **12.53** | 12.94 | 15.05 | 0.97 | 0.83 |
| Q22 | 5.47 | **1.47** | 2.30 | 3.72 | 2.38 |

**16 VUsers**

| Query | duckdb_SE | AliSQL | MariaDB | duckdb_SE / AliSQL | duckdb_SE / MariaDB |
|---|---|---|---|---|---|
| Q1 | **10.29** | 17.37 | 13.90 | 0.59 | 0.74 |
| Q2 | 8.04 | **1.83** | 2.93 | 4.40 | 2.74 |
| Q3 | **12.93** | 18.12 | 17.20 | 0.71 | 0.75 |
| Q4 | 13.14 | **5.90** | 8.83 | 2.23 | 1.49 |
| Q5 | 11.43 | **7.65** | 8.32 | 1.49 | 1.37 |
| Q6 | 5.81 | **3.52** | 3.76 | 1.65 | 1.55 |
| Q7 | 12.31 | **7.23** | 9.91 | 1.70 | 1.24 |
| Q8 | 12.91 | 7.12 | **6.15** | 1.81 | 2.10 |
| Q9 | **21.20** | 26.44 | 31.09 | 0.80 | 0.68 |
| Q10 | 17.89 | **9.25** | 9.46 | 1.93 | 1.89 |
| Q11 | 7.99 | **1.51** | 2.09 | 5.29 | 3.82 |
| Q12 | 10.87 | **6.12** | 6.35 | 1.78 | 1.71 |
| Q13 | **15.16** | 29.10 | 36.87 | 0.52 | 0.41 |
| Q14 | 10.95 | 7.24 | **6.96** | 1.51 | 1.57 |
| Q15 | 12.04 | n/a | n/a | — | — |
| Q16 | 20.57 | **9.64** | 12.72 | 2.13 | 1.62 |
| Q17 | **10.46** | 13.20 | 12.15 | 0.79 | 0.86 |
| Q18 | **18.00** | 36.35 | 39.35 | 0.50 | 0.46 |
| Q19 | 7.16 | **6.94** | 7.88 | 1.03 | 0.91 |
| Q20 | 15.94 | **6.23** | 7.20 | 2.56 | 2.21 |
| Q21 | 23.49 | **23.32** | 29.22 | 1.01 | 0.80 |
| Q22 | 13.18 | **2.40** | 3.55 | 5.48 | 3.71 |

Raw results: [`project_duckdb/perf/tproch-sf100-2026-11-28.tsv`](/project_duckdb/perf/tproch-sf100-2026-11-28.tsv);
earlier measurements in [`project_duckdb/perf`](/project_duckdb/perf).

## Documentation

| Document | For |
|---|---|
| [POC summary](/project_duckdb/POC-summary.md) | What the proof of concept built and proves, its limits, the plan to beta and GA |
| [Design](/project_duckdb/duckdb-secondary-engine-design.md) | Goals, architecture, decisions and risks |
| [Tutorial](/project_duckdb/TUTORIAL.md) | A first session, step by step |
| [HOWTO](/project_duckdb/HOWTO.md) | Reference: configuration, variables, status, limitations |
| [Worklogs](/project_duckdb/worklog-index.md) | DWL-01 … DWL-08 (POC), DWL-09 … DWL-23 (beta and GA), the work item by item |
| [Manual test plan](/project_duckdb/manual-test-plan.md) | Scenarios run by hand, with results |
| [MTR suite](/storage/duckdb/mysql-test/duckdb) | Automated tests |
| [TPC-H check](/project_duckdb/tpch/README.md) | Query-by-query status |
| [Container image](/project_duckdb/docker/README.md) | Dockerfile: build and run the server with the plugin |

## Testing

```bash
cd build/mysql-test
./mtr --suite=/path/to/percona-server/storage/duckdb/mysql-test/duckdb --parallel=2
cd .. && ./runtime_output_directory/duckdb_apply-t
```

## License

GPL-2.0, as Percona Server. DuckDB, DuckLake and CRoaring are under their own
licenses (MIT, MIT, Apache-2.0 / MIT).

Copyright (c) 2026-present, Marco Tusa.
