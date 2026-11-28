# DWL#9: SQL coverage extension

Affects: Percona Server 9.7 — Status: planned (created 2026-11-28) — Target: Beta (high priority items), GA (the rest)

Copyright (c) 2026-present, Marco Tusa.

## Description

### GENERAL IDEA

Translate the SQL that DWL#6 still refuses, in order of how often it
appears in reporting and BI queries. The rule of DWL#6 stays: a construct
is translated with exactly MySQL's semantics or refused with a named
reason (the query then runs on InnoDB); a wrong result is never
acceptable.

### CURRENT STATE

DWL#6 closed with the POC (2026-11-28): TPC-H 22 of 22 offloaded with
identical results. The remaining gaps come from the design document ("SQL
coverage tracker", "SQL gaps by priority"); every one sends the query to
InnoDB today.

## Requirements

| # | Item | Priority | Phase | Notes |
|---|---|---|---|---|
| 1 | Window functions: ROW_NUMBER, RANK, DENSE_RANK, NTILE, LAG, LEAD, FIRST_VALUE, aggregates OVER, frames | high | Beta | ordering and peers under MySQL collations (weight columns), NULL ordering, frame semantics |
| 2 | LIKE and string functions on `_ci` and other non-binary collations; GROUP BY a string expression, IN, DISTINCT / UNION DISTINCT on such strings | high | Beta | most schemas use `utf8mb4_0900_ai_ci`; may stay partial |
| 3 | TIMESTAMPDIFF, STR_TO_DATE, multi-part interval units | high | Beta | MySQL rounding and invalid-date rules |
| 4 | Functions on TIMESTAMP columns under named time zones with daylight saving | high | Beta | today UTC and fixed offsets only |
| 5 | ROLLUP / CUBE / GROUPING SETS / GROUPING() | medium | Beta | subtotal rows, NULL markers, ordering |
| 6 | GROUP_CONCAT, STDDEV / VARIANCE, BIT_AND / OR / XOR | medium | Beta | GROUP_CONCAT: separator, ORDER BY, `group_concat_max_len` truncation and its warning |
| 7 | CAST / CONVERT from strings, DOUBLE, TIMESTAMP, TIME; casts MySQL clips with a warning; `CONVERT ... USING` | medium | GA | MySQL conversion and truncation rules |
| 8 | `<=>`, row constructors, strings compared with numbers | medium | GA | MySQL's comparison type rules |
| 9 | DATE_FORMAT week codes and comparisons with constants | low | GA | |
| 10 | UPPER / LOWER, ASCII, REGEXP, WEEK, SOUNDEX, FORMAT | low | GA | case mapping and regex engines differ |
| 11 | Recursive CTEs, JSON_TABLE, JSON and spatial functions | low | GA | |
| 12 | Unsigned subtraction, EXP / POW overflow errors, RAND | low | GA | MySQL raises errors DuckDB does not |

Each item: translated exactly or refused with a reason; the offload
reason list, the SQL coverage tracker and HOWTO section 6 updated.

## Dependent Tasks

- DWL#6 (query offload: generator, exactness rules, refusal reasons).

## High Level Architecture

Each item is a step in the DWL#6 style: design note, implementation in the
generator (`duckdb_offload_*.cc`), MTR comparison test (OFF against
FORCED), TPC-H unchanged, the tracker updated. Window functions and `_ci`
LIKE need their own design notes (collation-aware ordering and matching in
DuckDB).

## Low Level Design

To write when the work starts (design note for Marco's review first).

## Test Plan

- One MTR test per item (`duckdb_compare.inc`), with the edge data of
  `offload_edge_strings` (combining marks, ß, Turkish i, trailing spaces).
- TPC-H 22 of 22 still identical; the 41 other offload queries unchanged.
- A query mix of real BI tools (Metabase, Superset generated SQL) as a
  coverage measure.

## Open points

- Order after window functions: by real usage (ask early beta users for
  their refused reasons, DWL#20 aggregated refusal reasons).
- Whether `_ci` LIKE can be exact in DuckDB, or stays refused for some
  collations.
