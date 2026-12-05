# DWL#9: SQL coverage extension

Affects: Percona Server 9.7 — Status: in progress (created 2026-11-28; item 2: design note 2026-11-30, steps 2a LIKE and 2b string expressions done 2026-12-01, 2c DISTINCT and set operations, 2d INSTR / LOCATE 2026-12-04, item 2 complete; branch duckdb-beta-dwl9) — Target: Beta (high priority items), GA (the rest)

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
| 1 | Window functions: ROW_NUMBER, RANK, DENSE_RANK, NTILE, LAG, LEAD, FIRST_VALUE, aggregates OVER, frames | high | Beta | ordering and peers under MySQL collations (weight columns), NULL ordering, frame semantics; **1a (ranking) and 1b (aggregates over a window, frames) done 2026-12-04** |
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
| 13 | Columns functionally dependent on the GROUP BY columns, shown without an aggregate (`GROUP BY w_id` showing `w_ytd`) | high | Beta | **done 2026-12-02**: found by the sysbench-tpcc duckdb_check (TPC-C checks 8 and 9 were refused with a DuckDB binder error) |

Each item: translated exactly or refused with a reason; the offload
reason list, the SQL coverage tracker and HOWTO section 6 updated.

#### Step 2d as implemented (2026-12-04)

- `mysql_locate(haystack VARCHAR, needle VARCHAR, start BIGINT, collation
  INTEGER) → BIGINT` (`duckdb_mysql_functions.cc`), a port of
  `Item_func_locate::val_int()`: both values converted to the collation's
  character set (`native_text()`, now shared), start ≤ 0 or beyond the
  number of characters → 0, an empty needle → the start position, else
  the collation's `strstr` from the start character (`charpos`), the
  match's character offset + start. NULL in, NULL out. (The design note
  named it `mysql_instr()` with the collation's `instr`; MySQL's LOCATE
  uses `strstr`, so the function follows it.)
- Generator (`duckdb_offload_functions.cc`): INSTR, LOCATE and POSITION
  by the function's own collation (not the arguments', which a COLLATE
  can change): a binary collation with two arguments keeps DuckDB's
  `instr`; every other case calls `mysql_locate()`, also LOCATE's start
  position (an integer; NULL gives NULL; another number refused,
  `integer_argument`: MySQL's `val_int()` rounds it). A NULL haystack or
  needle gives NULL. A column or expression of another character set than
  the collation's, which is not utf8mb4, is refused (`locate_charset`).
- `x COLLATE c` is now translated everywhere as the text of `x`
  (`Item_func::COLLATE_FUNC`): MySQL requires `c` to belong to `x`'s
  character set, and every collation-dependent operation reads the
  collation from the item (comparisons key it with `mysql_weight()`, LIKE
  and LOCATE pass it to MySQL's code). Refused before as
  `unsupported_function:collate`.
- MTR `offload_locate_ci` (22 queries against InnoDB: INSTR / LOCATE /
  POSITION under 6 collations and a binary one, sharp s, Turkish i,
  emoji, Å / AA, latin1, cp1251; start positions constant and from a
  column, 0, negative, NULL, beyond the end, with an empty needle; a
  column as needle, COLLATE on the needle, NULL arguments; in WHERE,
  ORDER BY and GROUP BY; a DECIMAL start position refused).
- Seen while writing the tutorial: `LOCATE('GARCIA' COLLATE
  utf8mb4_0900_as_cs, name)` returns 6 for 'jose garcia' on InnoDB too
  (DuckDB, running MySQL's code, agrees); why MySQL's case-sensitive
  search matches there is not understood yet, so the tutorial does not use
  it.

#### Step 2c as implemented (2026-12-04)

Coverage rule decided by Marco (2026-12-04): in beta, whatever is in the
SQL standard and implemented in DuckDB is supported; nothing is left out
as uncommon. So 2c covers every DISTINCT and every set operation on
strings whose equal values may differ in bytes (`_ci`, PAD SPACE), not
only the simple cases of the design note.

- `SELECT DISTINCT` (`Generator::block_sql()`): when a select item is
  such a string, `SELECT DISTINCT ON (<keys>)` over the keys of every item
  (the weight column, `mysql_weight()` of an expression, the PAD SPACE
  key, or the value), evaluated by DuckDB after the block's GROUP BY,
  HAVING and aggregates, before ORDER BY / LIMIT, as MySQL's DISTINCT;
  after GROUP BY the key is computed from the value itself
  (`text_key()`). Under `duckdb_grouped_spelling = STRICT` each such value
  is checked over the row's keys with a named window (`WINDOW __dw AS
  (PARTITION BY <keys>)`, `min(v) OVER __dw IS DISTINCT FROM max(v) OVER
  __dw` raises the marker): the single-table "smallest primary key" rule
  of the design note is not used for DISTINCT (STRICT is the conservative
  mode).
- Set operations (`Generator::combine_keyed()`): when they compare such
  strings, the operands (which carry their weight columns) are combined
  left to right on the keys: UNION ALL as is; UNION DISTINCT as UNION ALL
  then `DISTINCT ON` the keys; INTERSECT / EXCEPT DISTINCT as the left rows
  with / without `EXISTS` a right row whose keys are `IS NOT DISTINCT
  FROM` (NULLs match, as in set operations), then `DISTINCT ON`; INTERSECT
  / EXCEPT ALL as the left rows numbered per key (`row_number() OVER
  (PARTITION BY <keys>)`) kept while the number is at most / above the
  count of right rows with those keys (the standard multiplicities). The
  values come from the left operand, as MySQL's. Under STRICT the left
  rows are checked for two spellings per key before the operation.
- Verified in DuckDB v2.0 first (`duckq`): `DISTINCT ON` with GROUP BY and
  with an ORDER BY outside the select list, named windows with
  `DISTINCT ON` and `error()`, `* EXCLUDE`, `IS NOT DISTINCT FROM` on
  NULLs.
- MTR `offload_distinct_ci` (31 queries: DISTINCT with expressions,
  ORDER BY / LIMIT, GROUP BY and aggregates, PAD SPACE `'a'` / `'a '`;
  UNION / UNION ALL mixes in both orders, INTERSECT / EXCEPT DISTINCT and
  ALL, chains of three, two columns, NULLs; under ANY values compared
  case-insensitively and row counts exactly, under STRICT byte for byte
  or refused).

### Item 1: window functions (design note, 2026-12-04, agreed by Marco the same day)

#### What MySQL supports (the scope: all of it)

- Functions: ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST,
  NTILE(n), LEAD / LAG(expr [, offset [, default]]), FIRST_VALUE,
  LAST_VALUE, NTH_VALUE(expr, n) (FROM FIRST, RESPECT NULLS); the
  aggregates over a window: COUNT, SUM, AVG, MIN, MAX, BIT_AND / OR / XOR,
  STD / STDDEV / STDDEV_POP / STDDEV_SAMP, VARIANCE / VAR_POP / VAR_SAMP,
  JSON_ARRAYAGG / JSON_OBJECTAGG (added 2026-12-04: missed in the first
  version of this note; `Item_sum_json` accepts a window).
- `OVER (PARTITION BY ... ORDER BY ... frame)`, named windows (`WINDOW w AS
  (...)`) and inheritance (`OVER (w ORDER BY ...)`).
- Frames: ROWS and RANGE, with UNBOUNDED PRECEDING / FOLLOWING, CURRENT
  ROW, `N PRECEDING / FOLLOWING`, and for RANGE on a temporal ORDER BY
  `INTERVAL ... PRECEDING / FOLLOWING`; the default frame of the standard
  (with ORDER BY: RANGE from UNBOUNDED PRECEDING to CURRENT ROW, its
  peers included; without: the whole partition).
- Windows after GROUP BY (`SUM(SUM(x)) OVER (...)`, `RANK() OVER (ORDER BY
  COUNT(*) DESC)`), in the select list and in ORDER BY.
- MySQL itself refuses GROUPS frames, EXCLUDE, IGNORE NULLS, NTH_VALUE
  FROM LAST, DISTINCT in a window aggregate (`ER_NOT_SUPPORTED_YET`), and
  its grammar has no `FILTER (WHERE ...)`, no row pattern recognition
  (`MATCH_RECOGNIZE`), no CORR / COVAR / REGR_* aggregates: none reaches
  the plugin, and offering them would need a server core change (checked
  in `sql/window.cc`, `sql/item_sum.cc`, 2026-12-04).

DuckDB has every one of these functions and frames. JSON_ARRAYAGG /
JSON_OBJECTAGG over a window wait for JSON (item 11): refused
`window_function:json_arrayagg` / `json_objectagg` until then.

#### Translation

Today a block with windows is refused (`window`, `window_function`). The
proposal: each window function printed with its window inline, from
MySQL's resolved window (`Window::effective_partition_by()`,
`effective_order_by()`, `frame()`, so named windows and inheritance come
already resolved):

```
<function>(<args>) OVER (PARTITION BY <keys> ORDER BY <keys> <frame>)
```

- **PARTITION BY**: the collation key of each item, as GROUP BY (weight
  columns, `mysql_weight()`, PAD SPACE keys, the value otherwise), so
  `'Paris'` and `'paris'` are one partition under `_ci`.
- **ORDER BY**: the keys of the query's ORDER BY (`order_key()`: weights
  for `_ci`, the PAD SPACE sort key, ENUM by index), with MySQL's NULL
  placement made explicit (`NULLS FIRST` ascending, `NULLS LAST`
  descending). Peers (RANK, DENSE_RANK, RANGE frames, CUME_DIST) are rows
  with equal keys, which is MySQL's notion of peers under the collation.
- **Frame**: printed as MySQL resolved it (units, both borders, the
  offsets as literals; `INTERVAL n unit` for RANGE on DATE / DATETIME /
  TIMESTAMP, computed as MySQL does: TIMESTAMP in the session time zone,
  like the other date functions).
- **Aggregates over a window** reuse the aggregate translation (exact SUM /
  AVG of DECIMAL with MySQL's scale, integer SUM as DECIMAL, the
  `duckdb_offload_float_aggregates` rule for FLOAT / DOUBLE), each inner
  aggregate call of that translation (`sum(...)`, `count(...)`) getting
  the same `OVER (...)`.
- **MIN / MAX of a `_ci` / PAD SPACE string over a window**: equal values
  spelled differently tie; the value shown follows
  `duckdb_grouped_spelling` (ANY: any spelling; STRICT: refused), as for
  MIN / MAX in a join.
- **LEAD / LAG with a default**: MySQL's result type comes from the
  expression and the default together (`Item_lead_lag`: the aggregated
  type of both). The default is converted as MySQL converts it, also when
  it is of another kind (a string for a number, a date for a number), so
  the result is InnoDB's (revised 2026-12-04 with Marco, coverage rule:
  first version refused another kind). Any case found in 1c that cannot be
  made exact is shown to Marco before it is refused.
- **NTILE(n)**: n a positive integer constant or parameter, as MySQL
  requires.
- **Result types**: ROW_NUMBER, RANK, DENSE_RANK, NTILE, COUNT as BIGINT
  (UNSIGNED where MySQL declares it), PERCENT_RANK and CUME_DIST as
  DOUBLE, read back as for the other expressions (`output_kind()`).

#### Ties

ROW_NUMBER, FIRST_VALUE, LAST_VALUE, NTH_VALUE, LEAD / LAG over rows that
tie in the window's ORDER BY are not defined by SQL: MySQL's answer
depends on its sort, DuckDB's on its own. Both are correct, as for the
spelling of a group. The tests compare with an ORDER BY that has no ties
(ending with the primary key), and check the tied case by values that do
not depend on the order (counts, sums over the whole partition).

#### Steps

| Step | Content | Test |
|---|---|---|
| 1a | The window specification (PARTITION BY / ORDER BY keys, frames, named and inherited windows), ROW_NUMBER, RANK, DENSE_RANK, PERCENT_RANK, CUME_DIST, NTILE | `offload_window` |
| 1b | Aggregates over a window (COUNT, SUM, AVG exact, MIN / MAX, BIT, STD / VARIANCE), windows after GROUP BY, in ORDER BY | `offload_window` |
| 1c | LEAD / LAG, FIRST_VALUE, LAST_VALUE, NTH_VALUE, RANGE with INTERVAL | `offload_window` |

Each against InnoDB on edge data (NULLs, `_ci` strings, DECIMAL, dates,
TIMESTAMP in a session zone, ties), TPC-H unchanged, and the sysbench-tpcc
analytic set extended with a few ranking queries.

#### Decisions for Marco

1. Windows printed inline from MySQL's resolved window (named windows and
   inheritance need no separate handling).
2. Ties in a window's ORDER BY: DuckDB's order among peers is accepted
   (as undefined as MySQL's); tests use orders without ties.
3. MIN / MAX of `_ci` strings over a window follow
   `duckdb_grouped_spelling`.
4. LEAD / LAG defaults of another type kind: converted with MySQL's type
   rules (revised 2026-12-04; first version: refused).
5. The order of steps 1a to 1c.

### Step 1a as implemented (2026-12-04)

- `aggregate()` hands every window function (`m_is_window_function`) to
  `window_function()`; the block-level refusal `window` is gone.
- `window_over()` prints `OVER (PARTITION BY ... ORDER BY ...)` from
  `Window::effective_partition_by()` / `effective_order_by()`:
  - PARTITION BY: `string_key()` for strings that are not RAW (weight
    column, `mysql_weight()`, PAD SPACE key), the value otherwise;
  - ORDER BY: `order_key()`, ENUM / SET by `enum_index()`, `ASC NULLS
    FIRST` / `DESC NULLS LAST`;
  - a JSON or spatial item: refused `json_or_geometry_in_window`.
- `window_function()`: `row_number()`, `rank()`, `dense_rank()`,
  `percent_rank()`, `cume_dist()` with the window; `ntile(n)` with n the
  value of a positive integer constant or parameter (`ntile_argument`
  otherwise); every other window function refused
  `window_function:<name>` until 1b / 1c. The frame is not printed: the
  ranking functions ignore it (MySQL and DuckDB).
- Test `offload_window` (23 queries against InnoDB, all run in DuckDB).
  `guard` used a window function as its example of a query DuckDB cannot
  run under FULL: now `GET_LOCK()`, and the window query runs.
- Measured on a release build, 300,000 rows (TUTORIAL 4.9): top two totals
  per region with RANK / DENSE_RANK / ROW_NUMBER over a GROUP BY 0.03 s
  (InnoDB 0.62 s); NTILE(4) per region 0.22 s (InnoDB 3.46 s).
- Found while writing the tutorial, not caused by windows, still refused
  (to cover under the coverage rule): `ROUND()` of a DOUBLE
  (`round_of_double`, e.g. `ROUND(PERCENT_RANK() OVER w, 4)`), and an ENUM
  column of a derived table in the outer ORDER BY
  (`enum_order_outside_base_table`).

### Step 1b as implemented (2026-12-04)

- `window_function()` sends COUNT, SUM, AVG, MIN, MAX over a window to
  `aggregate_call(s, over)`, the body of `aggregate()` with ` OVER (...)`
  after each aggregate call it prints (`sum(x) OVER w`, the exact AVG as
  `sum(x) OVER w` divided by `count(x) OVER w`, `arg_min(...) FILTER
  (...) OVER w`). A window aggregate does not count as an aggregate level,
  so the aggregates of the GROUP BY inside it are allowed.
- `window_over(w, true)` adds the frame from `Window::frame()` unless MySQL
  marks it `m_originally_absent` (the default frame, the same in DuckDB):
  ROWS / RANGE BETWEEN two borders (`window_border()`); an offset is a
  constant or parameter printed as a literal; RANGE with an offset only on
  one numeric ORDER BY item (`window_range_order` otherwise; MySQL refuses
  the other cases itself); INTERVAL offsets refused `window_interval`
  (1c); GROUPS and EXCLUDE, which MySQL refuses, `window_frame`.
- MIN / MAX of PAD / WEIGHT strings over a window: ANY prints `arg_min /
  arg_max` on the sort key, STRICT refuses `padded_min_max_in_window`.
- Three places where the server's plan hands a window function columns of
  its temporary tables instead of the statement's items:
  - an aggregate of the GROUP BY inside a window function (`SUM(SUM(x))
    OVER`): a column of the window's table named after the aggregate's
    result column; `grouped_aggregate()` finds the aggregate among the
    block's items by that name (two different aggregates with one name:
    refused as before);
  - a column of the same table twice (`ws a JOIN ws b`):
    `source_column()` now picks the copy whose alias the column still
    names;
  - the weight of a `_ci` column through a temporary column
    (`weight_expr()`): mapped back with `source_column()`.
- Test `offload_window`: 39 queries against InnoDB, all run in DuckDB,
  plus a prepared statement with a frame offset as a parameter, MIN / MAX
  of `_ci` text under STRICT refused, LAG and FIRST_VALUE refused until
  1c.
- Measured on a release build, 300,000 rows (TUTORIAL 4.9): daily totals
  with a running total and a 7-day average 0.04 s (InnoDB 0.44 s); share
  of each customer in its region 0.09 s (InnoDB 0.65 s).
- BIT_AND / OR / XOR and STD / VARIANCE over a window come with item 6
  (those aggregates are not translated without a window either): through
  `aggregate_call()` they get the window form at the same time.

### duckdb_grouped_spelling (decided 2026-12-02)

A grouped `_ci` or PAD SPACE string whose group holds values equal under
the collation but spelled differently (`'Paris'`, `'paris'`) has no
defined value in MySQL either: it shows the first row it meets, which
depends on its plan. Until now the plugin refused such queries (InnoDB
answered), to stay byte for byte equal to InnoDB. Marco's decision: serve
as much as possible from DuckDB, with user control, when the meaning does
not change. The session variable `duckdb_grouped_spelling` (also a
`SET_VAR` hint):

- `ANY` (default): `any_value()` of the group: one of its spellings, the
  same value for the collation. Covers a grouped column in a join
  (`grouped_value()`), a grouped string expression
  (`grouped_expression()`), a column dependent on GROUP BY (item 13), MIN /
  MAX of such strings in a join (`arg_min` / `arg_max` on the key, any
  spelling among equal keys; refused before as `padded_min_max_in_join`).
  No in-query check, so no first run during optimization either.
- `STRICT`: the rule before: a group with more than one spelling sends the
  query to InnoDB (`grouped_string_value_in_join`,
  `padded_min_max_in_join`). For byte-for-byte comparisons: the
  sysbench-tpcc `duckdb_check` and the MTR tests that compare bytes set
  it.

Exact in both modes, unchanged: the primary key in GROUP BY, a CHAR
column under a binary collation, one table (the smallest primary key).
The same variable will decide SELECT DISTINCT and UNION / INTERSECT /
EXCEPT on such strings (2c). MTR `offload_grouped_spelling` (both modes,
the hint; ANY compared with InnoDB case-insensitively, with
`duckdb_compare_ci.inc`).

### Item 13 as implemented (2026-12-02)

Under `ONLY_FULL_GROUP_BY` (MySQL's default) a column that is neither
grouped nor aggregated is accepted only when MySQL proves it functionally
dependent on the GROUP BY columns (a primary key, an equality): it has one
value per group. DuckDB has no such rule and refused the SQL at prepare
(`Binder Error: column "w_ytd" must appear in the GROUP BY clause`), so
InnoDB answered. Now `Generator::expr()` (`duckdb_offload_blocks.cc`)
prints such a column, in the select list, HAVING or ORDER BY of a grouped
block, as `any_value(col)`: exact, since the group holds one value. A
`_ci` or PAD SPACE string can be dependent through an equality under the
collation and still be spelled differently in a group: it follows the
grouped string rule (`grouped_value()`: one spelling per group, checked in
the query, otherwise InnoDB answers; with `duckdb_grouped_spelling = ANY`,
any spelling). Without `ONLY_FULL_GROUP_BY` MySQL
shows some row's value: refused, `ungrouped_column:<name>`. MTR
`offload_group_dependent` (TPC-C checks 8 and 9 as sysbench-tpcc runs
them, dependence through a primary key and through an equality, select
list / HAVING / ORDER BY, a `_ci` string with one and with two spellings,
the mode without `ONLY_FULL_GROUP_BY`).

## Dependent Tasks

- DWL#6 (query offload: generator, exactness rules, refusal reasons).

## High Level Architecture

Each item is a step in the DWL#6 style: design note, implementation in the
generator (`duckdb_offload_*.cc`), MTR comparison test (OFF against
FORCED), TPC-H unchanged, the tracker updated. Window functions and `_ci`
LIKE need their own design notes (collation-aware ordering and matching in
DuckDB).

## Low Level Design

### Item 2: strings under `_ci` and other non-binary collations (design note, 2026-11-30, for Marco's review)

Order agreed 2026-11-30: item 2 first, then window functions (item 1).

#### What is refused today, and where

All in the generator; each refusal sends the query to InnoDB.

| Construct | Refusal | Where |
|---|---|---|
| `col LIKE 'pattern'` on a non-binary collation | `collation:<col> (<collation>)` | `duckdb_offload_functions.cc: Generator::function()`, `LIKE_FUNC` |
| A string **expression** (not a column, not a constant) compared, grouped, ordered, in IN, MIN / MAX: `UPPER(name) = 'X'`, `GROUP BY SUBSTRING(name, 1, 3)` | `collation:expression (<collation>)` | `duckdb_offload_strings.cc: Generator::weight_expr()`, the single place that gives a weight |
| `SELECT DISTINCT name` / `UNION` (DISTINCT) / `INTERSECT` / `EXCEPT` on a `_ci` column or expression | `collation:...` (`distinct_padded_string` / `set_operation_padded_string` for PAD SPACE binary) | `duckdb_offload_blocks.cc` (DISTINCT list, set operations) |
| `INSTR` / `LOCATE` with a non-binary argument | `collation:...` | `duckdb_offload_functions.cc`, string functions |
| `IN (subquery)` on non-RAW strings | `in_subquery_collation` | `duckdb_offload_blocks.cc` |
| Simple `CASE x WHEN ...` on non-RAW strings | `collation:...` | `duckdb_offload_functions.cc`, `CASE_FUNC` |

Columns compare, group and order exactly already (stored weight columns
`__w_<col>`, DWL-06 A1/A2); constants get their weight computed by the
generator. What is missing is a weight (or a match) computed **at query
time**, inside DuckDB.

#### How MySQL does it (what we must reproduce)

- **LIKE** (`Item_func_like` → the collation's `wildcmp`, e.g.
  `strings/ctype-uca.cc: my_wildcmp_uca_impl()`): **character by
  character**, each pattern character against one string character with
  `my_uca_charcmp()` (equal weights), `_` = one character, `%` = any
  sequence (recursion per `%`), the escape character. It is **not** a
  comparison of whole-string weights: under `utf8mb4_0900_ai_ci`
  `'ß' = 'ss'` is true but `'ß' LIKE 'ss'` is false; `'a' LIKE 'á'` is
  true. Trailing spaces count (no PAD SPACE in LIKE).
- **Comparison, GROUP BY, DISTINCT, ORDER BY**: the collation's
  `strnncollsp` / `strnxfrm`, i.e. the weight string we already store for
  columns.
- **INSTR / LOCATE**: the collation's `instr` (character positions).

So neither DuckDB's LIKE / ILIKE nor `strip_accents()`, nor DuckDB's ICU
collations, can be exact: contractions, expansions (ß), ignorable
characters, the Turkish i and the per-character LIKE rule all differ.

#### Proposal: MySQL's own code as DuckDB functions

The plugin registers DuckDB scalar functions, written in C++ in the
plugin, that call MySQL's collation code (`CHARSET_INFO`) on the values:
exact by construction, since it is the same code InnoDB's queries use.

| DuckDB function (internal) | Calls | Unlocks |
|---|---|---|
| `mysql_like(s VARCHAR, pattern BLOB, escape INTEGER, coll INTEGER) → BOOLEAN` | `cs->coll->wildcmp` | LIKE / NOT LIKE on any collation |
| `mysql_weight(s VARCHAR, coll INTEGER) → BLOB` | `strnxfrm` (`collation_weight_utf8()`, already used by loads) | every place `weight_expr()` serves: comparisons, IN, BETWEEN, GROUP BY, ORDER BY, MIN / MAX, CASE, IN (subquery) on string expressions |
| `mysql_instr(s VARCHAR, sub BLOB, coll INTEGER) → BIGINT` | `cs->coll->instr` | INSTR / LOCATE / POSITION |

- **Registration**: once, when the lake opens, with the C API
  (`duckdb_create_scalar_function`, `duckdb_register_scalar_function`);
  DuckDB puts it in the system catalog, visible to every connection
  (`src/main/capi/v1/scalar_function-c.cpp`). Not persisted in the file.
- **Threads**: DuckDB runs the function in its own worker threads.
  MySQL's collation functions are pure (read-only tables, the collation
  already initialised by the query's column, in the server thread, before
  DuckDB runs). The recursion guard `my_string_stack_guard` checks the
  stack only when `current_thd` is set (`sql/mysqld.cc:
  check_enough_stack_size()`), so in DuckDB's threads there is no check.
  The recursion goes one level deeper per `%` of the pattern (consecutive
  `%%` count once), about 128 bytes per level (MySQL's own estimate, in the
  comment of that function): the generator refuses patterns with more than
  **256** `%` (about 32 KB of stack, against the megabytes of a DuckDB
  worker thread). It is a stack bound, not a performance rule (revised
  2026-12-01; the first draft said 16, far more cautious than needed).
- **Charsets**: the copy stores text as UTF-8. For `utf8mb4`, `utf8mb3`
  and `ascii` the bytes go to MySQL as they are; other charsets (latin1,
  cp1251, ...) are converted from UTF-8 first, as `collation_weight_utf8()`
  does. Constants (pattern, search string) are converted to the
  collation's charset by the generator, once, and passed as BLOB.
- **NULL**: DuckDB's default NULL handling (NULL in, NULL out) is MySQL's
  for all three.
- **Errors**: no exception leaves the function; a conversion error stops
  the query with a marker, which becomes a refusal (InnoDB answers), as
  the grouped-value check does today.
- **Columns keep their stored weights**: `mysql_weight()` is used only for
  expressions; a plain column still uses `__w_<col>` (no cost added to
  what works today).

#### DISTINCT and set operations

`SELECT DISTINCT name` under `_ci` returns one spelling per group of equal
values ('Rome', 'ROME'): MySQL shows the first row it meets. (Since
2026-12-02 `duckdb_grouped_spelling` decides, as for GROUP BY: ANY shows
any spelling; the rule below is STRICT's.) We reuse the
rule GROUP BY already follows (`Generator::grouped_value()`): DISTINCT is
written as GROUP BY the weight, and the value shown is the one of the
smallest primary key on one table, or, in a join, the group's only
spelling, checked in the query itself (more than one spelling: the marker
refusal, InnoDB answers). `UNION` / `INTERSECT` / `EXCEPT` (DISTINCT):
the same check per group (the first row met in a UNION depends on the
order of the blocks; we do not reproduce it, we only accept groups with
one spelling).

#### Steps (each with its MTR test, OFF against FORCED)

| Step | Content | Test |
|---|---|---|
| 2a | Function registration, `mysql_like()`, LIKE / NOT LIKE on every collation (escape, `_`, `%`, contractions, ß, Turkish i, ignorables, trailing spaces, latin1 / cp1251 columns) | `offload_like_ci` |
| 2b | `mysql_weight()` for string expressions: comparisons, IN, GROUP BY, ORDER BY, MIN / MAX, CASE, IN (subquery) | `offload_string_expr_ci` |
| 2c | DISTINCT and set operations on `_ci` strings | `offload_distinct_ci` |
| 2d | INSTR / LOCATE / POSITION (`mysql_instr()`) | in `offload_string_expr_ci` |

All on the edge data of `offload_edge_strings`, under its 8 collations;
TPC-H 22 of 22 unchanged; the offload reason list, the SQL coverage
tracker and HOWTO section 6 updated per step.

#### Cost, to measure in 2a

A function call per row, opaque to DuckDB: no filter pushdown into the
scan and no pruning by statistics for that condition (other conditions of
the WHERE still prune). The work per row is what MySQL does per row, but
on DuckDB's threads in parallel and over columnar data. We measure
`LIKE '%x%'` on a 10-million-row `_ci` column against InnoDB on the
release build; if the cost is high, a later optimisation is a prefilter
DuckDB can push down (for example a necessary condition on the weight
column for `LIKE 'prefix%'`), never replacing the exact check.

Time grows with the shape of the pattern, not with the number of `%`
alone: `'abc%'`, `'%abc%'`, `'%a%b%'` are about linear per row, while a
backtracking pattern (a long string of `a` against `'%a%a%...%c'`, which
fails only at its end) can cost about the length of the string raised to
the number of `%` segments. MySQL pays the same, with the same function
on the same values; DuckDB spreads the rows over its threads, but checks
KILL QUERY only between chunks of rows, not inside one call (MySQL cannot
interrupt one call either). In 2a we also measure such a pattern with 8,
16 and 32 `%` on DuckDB and on InnoDB and report both.

#### Not in item 2

- UPPER / LOWER and REGEXP (item 10): `mysql_*` functions on `cs->cset`
  could do them later the same way.
- FIND_IN_SET, STRCMP, FIELD on `_ci` strings: after 2b they reduce to
  weight comparisons; added if real queries need them.

#### Decisions for Marco

1. MySQL's collation code inside DuckDB's threads, through registered
   functions: the core idea of this note.
2. Patterns with more than 256 `%` refused (a stack bound outside
   MySQL's threads; time is measured, not limited).
3. DISTINCT / UNION on `_ci`: the GROUP BY rule (first row by primary key
   on one table, otherwise only single-spelling groups).
4. The order of the steps 2a to 2d.

All four agreed by Marco on 2026-12-01.

#### Step 2a as implemented (2026-12-01)

- `duckdb_mysql_functions.cc/.h` (new): `mysql_like(s VARCHAR, pattern
  BLOB, escape INTEGER, collation INTEGER) → BOOLEAN`, a DuckDB C API
  scalar function calling the collation's `wildcmp` as
  `Item_func_like::val_int()` does (a wildcard that is the escape
  character is not a wildcard; NULL in, NULL out). Values of character
  sets other than utf8mb4 / utf8mb3 / ascii are converted from the copy's
  UTF-8 first. No exception leaves the function (errors through
  `duckdb_scalar_function_set_error`). Registered by `Lake::open_duckdb()`
  right after the admin connection, in DuckDB's system catalog.
- Generator (`duckdb_offload_functions.cc`, `LIKE_FUNC`): the path is
  chosen by the LIKE's own collation (`compare_collation()`), not the
  column's: binary collations keep DuckDB's LIKE, every other collation
  calls `mysql_like()` with the pattern converted to the collation's
  character set (a BLOB literal; `blob_literal()` now shared from
  `duckdb_offload_strings.cc`), MySQL's escape value (any character, not
  only ASCII) and the collation number. `col COLLATE x LIKE ...` looks
  through the COLLATE (same text, collation x). New refusals:
  `like_pattern_wildcards` (more than 256 `%`, `kMaxLikeWildcards`),
  `like_pattern_charset`, `like_padded_char` (a CHAR column under
  `PAD_CHAR_TO_FULL_LENGTH`).
- Before 2a, a binary column under a non-binary LIKE (`bn LIKE 'É%'
  COLLATE utf8mb4_0900_ai_ci`) was refused (`unsupported_literal`, checked
  on the `duckdb-poc` code): never a wrong result; now it is offloaded.
- MTR: `offload_like_ci` (new, 40 queries against InnoDB: accents and
  case, ß, Turkish i, emoji with modifiers, Å / AA, trailing spaces and
  tabs, latin1 and cp1251 columns, CHAR, ESCAPE including `ESCAPE 'é'`
  and `ESCAPE '_'`, NOT LIKE, NULL, COLLATE on either side, expressions,
  the 256 `%` limit). Four tests expected a LIKE to be refused and now
  compare it with InnoDB instead: `offload_like` (`latin1_general_ci`),
  `offload_enum` (a SET column), `offload_cast` (`CAST(i AS CHAR)`),
  `offload_refusals` (a `_ci` column).
- Cost (`perf/like_ci_setup.sql`, `perf/like_ci_run.sh`,
  `perf/results-2026-12-01-like-ci.txt`; release build, 10 million rows
  under `utf8mb4_0900_ai_ci`, best of 3, results identical):

  | Query | InnoDB | DuckDB |
  |---|---|---|
  | `LIKE '%strasse%'` | 3.51 s | 0.58 s |
  | `LIKE 'straße%'` | 2.14 s | 0.18 s |
  | `LIKE '%muller%sud%'` | 3.32 s | 0.49 s |
  | `LIKE 'caf_ %'` | 2.02 s | 0.18 s |
  | `GROUP BY name LIKE 'i%'` | 3.87 s | 0.19 s |
  | `'%a' x k || '%c'` on 200 rows of 24 `a`, k = 8, 16, 32 | 0.008-0.011 s | 0.010-0.014 s |

  The function call per row (no pushdown) still leaves DuckDB 6 to 20
  times faster here. The backtracking pattern, expected to cost about
  the length of the string raised to the number of `%`, is linear on both
  sides: `wildcmp` returns "not found" as soon as the deepest level cannot
  find the next literal, which ends every level above it. The estimate of
  this note was wrong for that shape; other shapes were not searched. The
  256 limit stays, for the stack.

#### Step 2b as implemented (2026-12-01)

- `mysql_weight(s VARCHAR, collation INTEGER) → BLOB` (in
  `duckdb_mysql_functions.cc`): `collation_weight_utf8()`, the function
  the loads use for archived rows, so an expression's weight is byte for
  byte what a weight column would hold (PAD SPACE: trailing spaces left
  out). Registered with `mysql_like()`.
- `Generator::weight_expr()` (`duckdb_offload_strings.cc`): a string
  expression (not a column, not a constant) is keyed as
  `mysql_weight(<expr>, <collation>)`. Refused
  (`weight_expression_charset`) when the expression's character set
  differs from the comparison's and that is not utf8mb4: a value that
  does not convert would stop the query with an error instead of
  sending it to InnoDB. Every caller of `string_key()` / `order_key()`
  gains it: comparisons, IN, BETWEEN, ORDER BY, joins.
- GROUP BY an expression under a weight collation
  (`duckdb_offload_blocks.cc`): grouped on its weight; the value shown
  goes through `grouped_expression()` (single spelling per group or the
  marker refusal), as PAD SPACE expressions already did (TPC-H Q22).
- MIN / MAX of an expression on one table: `arg_min` / `arg_max` on the
  weight with the table's primary key as tie-break, as for a column.
- Simple CASE on a non-RAW string operand: written as a searched CASE
  comparing the keys under the CASE's collation (`compare_collation()`).
- `x IN (SELECT y ...)` with x and y under the same non-RAW collation:
  `key(x) IN (SELECT key(v) FROM (<subquery>) AS s(v))`
  (`Generator::text_key()` keys the derived column); an IN, not an
  EXISTS, so NULL and NOT IN behave as MySQL's. Different collations stay
  refused (`in_subquery_collation`). Correlated subqueries work.
- The message of `grouped_string_value_in_join` said "by its join order";
  it also applies to grouped expressions on one table now, so it says
  "the first one it meets, which depends on its plan" (the reason name is
  kept for compatibility).
- MTR: `offload_string_expr_ci` (new, 30 queries against InnoDB, on the
  edge data under 6 collations and a table of cities: comparisons with
  constants and columns, a join on an expression, IN, BETWEEN, ORDER BY,
  GROUP BY counts and values, HAVING, COUNT(DISTINCT expression), MIN /
  MAX, simple CASE, IN / NOT IN subqueries with NULL and a correlated one;
  a group with two spellings refused).
  Six cases other tests expected to be refused now compare with InnoDB
  instead: `offload_refusals` (GROUP BY a CASE string under the
  connection's `_ci` collation; IN subqueries with both sides under one
  PAD SPACE or one `_ci` collation) and `offload_date_format` (ORDER BY
  `DATE_FORMAT(d, '%M')` and `'%e'`, a `DATE_FORMAT` result compared with
  a string). Found with a probe that ran every expected refusal of the
  suite's two affected tests under FORCED and read the offload counter.
- Cost (`perf/string_expr_ci_run.sh` on the data of `like_ci_setup.sql`,
  `perf/results-2026-12-01-string-expr-ci.txt`; release build, 10
  million rows, best of 3, results identical):

  | Query | InnoDB | DuckDB |
  |---|---|---|
  | `LEFT(name, 6) = 'STRASS'` | 2.34 s | 0.44 s |
  | `LEFT(name, 4) IN ('cafe', 'naiv')` | 2.76 s | 0.67 s |
  | `GROUP BY LEFT(name, 3)`, counts | 5.49 s | 0.43 s |
  | `ORDER BY SUBSTRING(name, 3), id LIMIT 5` | 3.46 s | 0.56 s |
  | `MIN / MAX(SUBSTRING(name, 1, 6))` | 3.40 s | 0.68 s |
  | baseline `name = '...'` (stored weight column) | 2.19 s | 0.085 s |

  Computing the weight per row costs DuckDB 5 to 8 times the stored
  weight of the baseline; it stays 4 to 13 times faster than InnoDB.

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
