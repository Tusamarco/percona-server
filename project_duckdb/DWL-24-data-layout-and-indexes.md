# DWL#24: Data layout and indexes

Affects: Percona Server 9.7 — Status: planned (created 2026-12-04; measurement spike after DWL#9) — Target: Beta

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Make the DuckDB copies fast for the accesses that do not read a whole
table: a report on one month of twenty years, the history of one
customer, the rows a binlog batch changes in a large copy. Three tools,
chosen per case by measurement, not by mirroring InnoDB's indexes:

1. **Zone maps used well**: DuckDB keeps min / max per row group and skips
   row groups that cannot match. They work when the data is laid out in
   the order of the filtered column (clustering) and when the filter is
   written on the column itself (a range), not through a function.
2. **ART indexes** (DuckDB's own, `CREATE INDEX` on the copy, kept in
   memory, used by DuckDB's planner): for needle lookups on scattered
   values. Opt-in per column; an index the plugin kept on its own side
   would be invisible to DuckDB's planner.
3. **Predicate rewrite** in the generator: `YEAR(d) = 2000 AND MONTH(d) =
   9` written as `d >= '2000-09-01' AND d < '2000-10-01'`, exactly
   equivalent, so the zone maps can prune.

Discussed with Marco on 2026-12-04.

### CURRENT STATE

- No index in the copies: every filter is a scan, pruned only by zone
  maps.
- `SECONDARY_LOAD` reads InnoDB in primary key order: with an
  auto-increment key close to time order; with a composite key such as
  TPC-C's `(o_w_id, o_d_id, o_id)` every row group holds all the dates of
  a district, so the zone maps of a date column prune nothing.
- The applier appends inserts and archived rows in commit order (mostly
  time order), and finds the rows a batch deletes or archives with
  `DELETE ... WHERE EXISTS (SELECT 1 FROM <batch keys> ...)` /
  `UPDATE ... FROM <batch keys>` (`duckdb_applier.cc`, `commit_batch()`):
  DuckDB joins the batch keys with the whole copy; with keys scattered
  over a large table the cost follows the table's size, not the batch's.
- The generator translates `YEAR(d)`, `MONTH(d)`, `DATE(ts)`,
  `DATE_FORMAT(d, ...)` as functions of the column: correct, but no
  pruning.

## Cases

### Internal (the plugin's own data management)

| # | Case | Today | Candidate |
|---|---|---|---|
| I1 | Applier deletes and archive marks: the rows of a batch's keys in a large copy | semi-join of the batch keys with the whole copy (DuckDB may push the keys' min / max into the scan: prunes only when the keys are clustered, e.g. recent auto-increment ids) | ART on the primary key, if DuckDB uses it for the `EXISTS` / `UPDATE ... FROM` join; measure the write cost too |
| I2 | Applier updates of random keys (TPC-C: stock, customer) | the same semi-join, per batch | the same |
| I3 | History maintenance (DWL#8): `rowid IN (SELECT ... WHERE <condition>)` | a scan with the translated condition | the user-side tools (clustering, ART on the filtered column) |
| I4 | Undo of an update (DWL#8): old values written back by primary key and `__archived_at` | a join on the key | ART on the primary key |
| I5 | Load, reload after DDL, resync: the order the rows are written | InnoDB's primary key order | "cluster by" a column: the copy sorted at load, so the zone maps of that column prune |
| I6 | The order drifting after months of applied changes | not handled | re-cluster with a reload, or with the compaction of DWL#13 |

### User queries

| # | Case | Example | Candidate |
|---|---|---|---|
| U1 | A time window in long history | orders of September 2000 in 20 years | clustering by date + predicate rewrite; an ART is expected to lose here (1/240 of the rows read row by row) |
| U2 | A needle in the history (FULL scope: only DuckDB has the archived rows) | every order of customer 42 over 5 years | ART on `customer_id` (opt-in) |
| U3 | A range on a non-time column | `price BETWEEN 100 AND 110` | clustering if it is the main access, else a scan |
| U4 | Star joins: a selective dimension filter, then the fact table | sales of the stores of one city | DuckDB's join filter pushdown (min / max of the build side into the fact scan) + clustering of the fact by the key; ART on the foreign key to measure |
| U5 | Point lookups under FORCED / FULL | one archived order by id | ART on the primary key (shared with I1) |
| U6 | Top-N of the newest | `ORDER BY order_date DESC LIMIT 10` | clustering by date (DuckDB's top-N reads the last row groups first?) |
| U7 | Filters through functions | `YEAR(d) = 2000`, `DATE(ts) = '2000-09-15'`, `DATE_FORMAT(d, '%Y-%m') = '2000-09'`, `d BETWEEN ...` on a DATETIME with a DATE | predicate rewrite into ranges, exact under MySQL's semantics (time zones for TIMESTAMP: done in the session zone as today) |
| U8 | `_ci` string equality | `name = 'José'` (compared on the weight column `__w_name`) | an ART on the weight column, not on the value |

## Requirements

1. **Measurement spike first** (release build, `duckq` and the plugin;
   100 million rows over 20 years; sysbench-tpcc for the applier):
   - U1 with and without clustering, with `YEAR() / MONTH()` against the
     range;
   - U2, U5, U8 with and without an ART index;
   - I1, I2 with and without an ART on the primary key: apply throughput
     and lag, at scales where the copy does not fit the cache;
   - memory of each ART (and whether DuckDB can evict it under
     `duckdb_memory_limit`), load time with clustering and with indexes,
     write cost of the indexes on the applier.
2. Then a design note for Marco's review, per tool:
   - table attributes, e.g. `"duckdb_cluster_by": "order_date"`,
     `"duckdb_indexes": ["customer_id"]`, checked at SECONDARY_LOAD like
     `retain_history`;
   - whether the primary key ART is automatic (if I1 / I2 show it pays);
   - the predicate rewrites (U7), which need no attribute.
3. Visible: the indexes and the clustering of each copy in
   `INFORMATION_SCHEMA.DUCKDB_TABLES`, their memory in the status
   variables (DWL#12, DWL#20).
4. Exactness unchanged: an index or a layout never changes a result
   (MTR: every query of the offload tests run with and without them).

## Open questions (to verify in DuckDB v2.0, not assumed)

- Which filters DuckDB's planner answers with an ART: equality, IN,
  ranges, joins; in particular the applier's `EXISTS` semi-join and
  `UPDATE ... FROM`.
- ART memory: per row, and whether it can be evicted to disk.
- Whether an ART slows bulk appends and deletes enough to hurt the apply
  lag.
- Whether DuckDB's join filter pushdown already makes I1 cheap when the
  batch keys are recent.

## Dependent Tasks

- DWL#3 (load), DWL#4 (applier), DWL#6 / DWL#9 (generator), DWL#11 (apply
  throughput), DWL#12 (memory), DWL#13 (compaction, re-clustering).
