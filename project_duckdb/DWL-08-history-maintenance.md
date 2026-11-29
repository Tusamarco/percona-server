# DWL#8: History maintenance: duckdb_history_delete and duckdb_history_update

Affects: Percona Server 9.7 — Status: done (2026-11-29), part of the POC.
Design agreed 2026-11-28 (replaces the stored-procedure design of
2026-11-27; undo revised 2026-11-29). Phases 1-4 done (2026-11-28/29:
delete, update, dry run, undo per table, local mode, replicated mode).

Copyright (c) 2026-present, Marco Tusa.

Decisions (Marco, 2026-11-27/28):

- Loadable functions registered by the plugin, not stored procedures: they
  exist as soon as the plugin is loaded, in every database, with nothing
  to install. Called with `SELECT`, as MySQL's own administrative functions
  (`asynchronous_connection_failover_add_source()`,
  `group_replication_set_as_primary()`, `audit_log_filter_set_filter()`).
- Names `duckdb_history_delete` and `duckdb_history_update`.
- **Local by default.** Without the replicate flag the change is made only
  in this server's DuckDB copy and is not in the binary log: the DBA runs
  it on each server, one at a time, and can stop or undo after the first.
  With the flag the request is written to a hidden InnoDB table, so it is
  in the binary log and every server with the plugin applies it.
- The hidden table lives in a plugin schema, `__duckdb.history_requests`.
- `force = TRUE` also acts on live rows; the copy then differs from InnoDB
  and needs a reload: the user's choice.
- A statement without WHERE (or with a constant one) is never executed.
- Undo (revised 2026-11-29, replaces the copy-per-request design of
  2026-11-28, which wrote a full copy of every changed row and held it for
  7 days): **off unless the table asks for it**, with the table attribute
  `"history_undo_days": N` (data-centric: the owner of the data decides,
  nobody has to remember a SET). N is capped by the global
  `duckdb_history_undo_max_retention_days`, default **1**. **Never undo
  for live rows** (`force`: InnoDB has them, a reload restores them). A
  delete **marks** the archived rows (`__deleted_by = <request id>`)
  instead of copying them; an update keeps only the **changed columns**
  and the row key. `duckdb_history_undo(<id>)` restores on the server where
  the request ran; each server's binlog applier makes the change final
  when the window ends, when idle (see "Undo and its expiry").
- Dry run: `duckdb_history_count(statement, force)` returns how many rows
  the statement would change, changing nothing (2026-11-28).
- No undo for one session's requests on a table that has it: `SET SESSION
  duckdb_history_undo = OFF` (legal erasure: the data must really go). It
  can only remove protection, never add it (2026-11-29; replaces the
  session retention variable of 2026-11-28). The bypass is visible: the
  request record and the function's result say `undo skipped (session)`,
  and the error log has a line (2026-11-29).
- A refresh after DDL (and an unload) first makes the pending requests on
  that table final, with a warning in the error log and the records showing
  `final (DDL)`: undo marks are never carried through the rebuild of a copy,
  the most delicate path of the plugin (2026-11-29).
- First version: UPDATE sets constants only (`SET flag = 1`), the plugin
  computes the hidden columns of a value (collation weight, ENUM / SET
  index); undo is newest first per table (a request cannot be undone while
  a later request on the same table is in place) (2026-11-28).

## Description

### GENERAL IDEA

Tables with `retain_history` keep in DuckDB the rows that the purge job
removed from InnoDB (archived rows, `__archived_at` set; DWL#5). Nothing
else can change them: InnoDB does not have them, so no DML reaches them.
History needs maintenance: obsolete history removed (retention, legal
erasure), a historical flag corrected. Two functions take a DELETE or
UPDATE statement as text, check and translate it with MySQL's semantics,
and apply it to the DuckDB copy, here only (default) or on every server.

### USER INTERFACE

```sql
-- this server only (default)
SELECT duckdb_history_delete('DELETE FROM shop.orders WHERE created_at < ''2020-01-01''', FALSE);
SELECT duckdb_history_update('UPDATE shop.orders SET obsolete = 1 WHERE created_at < ''2021-01-01''', FALSE);

-- every server with the plugin, through the binary log
SELECT duckdb_history_delete('DELETE FROM shop.orders WHERE created_at < ''2020-01-01''', FALSE, TRUE);
```

| Argument | Meaning |
|---|---|
| 1 `statement` | one DELETE or UPDATE on one table with a DuckDB copy, with a WHERE clause |
| 2 `force` | FALSE: only archived rows (`__archived_at IS NOT NULL`); the live rows, which InnoDB also has, are never touched. TRUE: also the live rows of the copy (see "Force and exactness") |
| 3 `replicate` (optional, default FALSE) | FALSE: this server's copy only, not in the binary log. TRUE: written to `__duckdb.history_requests`, binary-logged, applied by every server's applier |

Result: one string, `request <id>: <n> rows deleted` / `updated` (with
` (replicated)` in replicated mode, and the undo window when there is
one), or an error. Every request, local or replicated, is recorded in
`INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` on the server that applied it,
with the time its undo window ends.

```sql
-- the table keeps one day of undo for history requests
ALTER TABLE shop.orders SECONDARY_ENGINE_ATTRIBUTE = '{"retain_history": true, "history_undo_days": 1}';
SELECT duckdb_history_undo(42);        -- restores request 42 on this server
SELECT duckdb_history_undo_purge(42);  -- makes request 42 final now
SELECT duckdb_history_count('DELETE FROM shop.orders WHERE created_at < ''2020-01-01''', FALSE);  -- rows it would change
```

| Setting | Where | Default | Meaning |
|---|---|---|---|
| `"history_undo_days": N` | table attribute (`SECONDARY_ENGINE_ATTRIBUTE`, with `retain_history`) | absent = no undo | days the requests on this table can be undone; 1 to the global maximum |
| `duckdb_history_undo_max_retention_days` | global, dynamic | 1 | upper limit of every table's N (the DBA's control of disk use); checked at SECONDARY_LOAD and when the attribute changes; lowering it caps the tables above it (warning in the error log) |
| `duckdb_history_undo` | session | ON | OFF: no undo for this session's requests even on a table that has it (legal erasure); it cannot add undo to a table without the attribute |

## Requirements

### Functional Requirements

1. The functions exist while the plugin is loaded (registered at init,
   removed at deinit) and are global (no schema prefix).
2. Refused, nothing changed: not exactly one statement of the function's
   kind; more than one table; no WHERE or a constant WHERE; ORDER BY /
   LIMIT; a table without a loaded copy (STALE, REFRESHING included);
   `force = FALSE` on a table without `retain_history`; SET on the primary
   key or a hidden column; a WHERE or SET the offload translator refuses
   (same rules and reasons as queries); non-constant arguments; inside an
   open transaction (the change is not part of it and cannot roll back
   with it); a missing privilege (FR 9).
3. Replicated mode only: refused with `sql_log_bin = 0` (the request would
   not reach the other servers), with `read_only` / `super_read_only` (a
   replica receives requests from its source), when the binary log is off.
4. Local mode: allowed on replicas and read-only servers (it writes only
   DuckDB, never InnoDB or the binary log). It first waits until the
   applier has applied the binary log up to now, so the change sees every
   row the copy will have, then runs under the applier's mutex, in one
   DuckDB transaction.
5. Replicated mode: the request row is inserted and committed by a
   plugin-owned internal session (its own transaction and GTID); the
   applier meets it at its binary log position, commits its pending batch,
   and runs it in one DuckDB transaction with the applied position (crash
   safe: done once, never twice). The function waits for this server's
   applier at most `duckdb_history_request_wait_timeout` seconds (session,
   default 300, 0 = no limit; the session shows the wait in its stage), then
   returns what this server did; after the timeout it returns `request
   pending (replicated): ...` with the request key: not a failure, the
   request is in the binary log and every server applies it when its
   applier gets there. KILL QUERY also ends the wait, not the request. The
   source applies its own request through its applier, like every replica.
   Local mode waits for the binary log end under the same timeout; there a
   timeout is an error and nothing changed (decided 2026-11-29, replacing
   `duckdb_offload_wait_timeout_ms` of the design, whose 5 s default is
   meant for read freshness).
6. A replicated request whose table is not loaded on a server (or whose
   copy was loaded after the request) is skipped there (`failed: <reason>`
   in that server's I_S table, a warning in its error log); the applier
   goes on. On the source this is the function's error.
7. Undo, only on tables with `"history_undo_days"` and only for archived
   rows, unless the session has `duckdb_history_undo = OFF`: a delete marks
   the rows (`__deleted_by`) in the same DuckDB transaction as the record;
   marked rows are invisible to every query; an update stores the changed
   columns' old values with the row key. `duckdb_history_undo(<id>)`
   restores them on this server (local, never replicated); refused once the
   window ended or the request was purged, or while a later request on the
   same table is in place (newest first). `duckdb_history_undo_purge(<id>)`
   makes a request final at once. Both need `DUCKDB_HISTORY_ADMIN`. Live
   rows changed with `force` are never undoable.
8. End of the window: each server's binlog applier physically deletes the
   marked rows and drops the before-images whose window has passed, when
   idle (FR 7, "Undo and its expiry").
8b. An attribute change that only touches `history_undo_days` is applied
   without a refresh of the copy (registry and hidden column only); a
   change of `retain_history` keeps today's path.
9. Privilege: the dynamic privilege `DUCKDB_HISTORY_ADMIN` and DELETE
   (UPDATE) on the target table, checked in the caller's session.
10. Once per statement: `SELECT duckdb_history_delete(...) FROM t` runs the
   request once and returns the same result on every row.
11. Status: `duckdb_history_requests`, `duckdb_history_request_rows`,
    `duckdb_history_request_failures`, `duckdb_history_undo_rows_final`
    (marked rows deleted and before-images dropped at the end of a window
    or by purge).

### Non-Functional Requirements

1. The applier never writes InnoDB; only a replicated request creates a
   GTID (the user's action, like any DML).
2. Same exactness as the offload: WHERE and SET are evaluated with MySQL's
   semantics (collations, PAD SPACE, DECIMAL, TIMESTAMP zones).
3. No server change; the `udf_registration` and session services exist in
   upstream MySQL 8.0 to 9.7.

## Dependent Tasks

DWL#4 (applier), DWL#5 (history), DWL#6 (translator), DWL#7 (guard).

## High Level Architecture

### Flow

```
SELECT duckdb_history_delete(stmt, force [, replicate])      caller's session
  ├─ checks: arguments constant, no open transaction, privileges,
  │  one table with a loaded copy, WHERE present and not constant
  ├─ translation (plugin thread, internal session with the caller's
  │  sql_mode, time_zone, character sets): SELECT 1 FROM db.t WHERE <cond>
  │  prepared on InnoDB, its WHERE / SET made DuckDB SQL by the offload
  │  translator, + force filter
  ├─ replicate = FALSE (default)
  │    ├─ wait for the applier up to the current binary log end
  │    └─ apply_mutex: BEGIN; undo rows; DELETE / UPDATE; request record; COMMIT
  └─ replicate = TRUE
       ├─ plugin thread: INSERT INTO __duckdb.history_requests (...); COMMIT
       │     → binary log (own GTID) → replicas
       └─ wait for this server's applier
             applier at the row event: commit pending batch;
             BEGIN; undo rows; DELETE / UPDATE; request record;
             applied position; COMMIT
```

The plugin thread runs the internal sessions (as the copy refreshes do
today), so no session is nested in the caller's thread.

### Translation

The statement is parsed by the server's parser in the internal session
(with the caller's `sql_mode`, `time_zone` and character sets);
`SELECT <primary key> FROM db.t WHERE <cond>` is prepared on the InnoDB
table with offload FORCED, FULL scope and a translate-only flag: the
offload hook runs the generator (`conjuncts()`) and hands back the WHERE in
DuckDB SQL instead of executing (collation keys, PAD SPACE, constants), so
anything the offload refuses is refused here with the same reason. SET
values are constants; their hidden columns (weights, ENUM / SET indexes)
are computed in C++ as the applier does. The DuckDB
statement is stored with the request, so in replicated mode every server
runs the SQL made on the source with the source's rules and never parses
MySQL syntax itself. DuckDB's own dialect was refused: `WHERE status =
'Obsolete'` on a `_ci` column would match other rows than MySQL.

### Force filter and exactness

- FALSE: `... WHERE (<cond>) AND __archived_at IS NOT NULL`.
- TRUE: `... WHERE (<cond>)`.

A TRUE request that changed live rows leaves the copy different from
InnoDB: the copy goes to state `DIVERGED`, queries are not offloaded on it
(ON: InnoDB answers; FORCED: error with the reason), the applier keeps
applying, and `ALTER TABLE ... SECONDARY_LOAD` (reload; history kept, as
resync) brings it back. Zero live rows changed: no divergence.

### Undo and its expiry

Each server keeps, expires and restores the undo of the requests it
applied, local or replicated: undo is local data, never replicated
(`duckdb_history_undo` on one server does not undo elsewhere).

- **Opt-in per table.** Only tables with `"history_undo_days": N` have
  undo, N between 1 and `duckdb_history_undo_max_retention_days` (default
  1). The hidden column `__deleted_by UBIGINT` is created when such a table
  is loaded (or when the attribute is added), so tables without undo are
  untouched: no column, no filter, no cost.
- **Delete = mark.** With undo, a delete sets `__deleted_by = <request
  id>` on the archived rows instead of deleting them: one narrow column,
  mostly NULL, cheap to write (no copy of the other columns). Without undo
  (no attribute, `duckdb_history_undo = OFF`, or live rows with `force`)
  the rows are deleted at once.
- **Update = narrow before-image.** `lake.__mysql.undo_<id>` holds the row
  key (primary key, `__archived_at`) and the old values of the changed
  columns only (with their weight and index columns), written in the same
  DuckDB transaction as the change.
- **Marked rows are invisible.** While a table has marked rows (a registry
  flag, set by a delete with undo and cleared when the last mark goes) the
  generator adds `"__deleted_by" IS NULL` to that table (FULL scope; LIVE
  queries never see archived rows anyway). Without marks the SQL is exactly
  as today. The applier never touches archived rows, so it is unaffected.
- **Undo.** `duckdb_history_undo(<id>)`: a delete clears its marks; an
  update writes the old values back by row key. Newest first per table.
- **End of the window: the binlog applier thread of each server.** Its
  loop already wakes up regularly (at least every 60 s for position-only
  commits) and holds `apply_mutex`, which serializes every write to the
  copy, so this cannot conflict with a batch, a request, an undo or a load,
  and no new thread is needed. About once an hour, and only when the
  applier is idle (nothing to apply), it physically deletes the marked rows
  of requests whose window passed and drops their before-images, in small
  DuckDB transactions, so the apply lag is never delayed by it.
- **After the window** the request record stays, marked `final`:
  `duckdb_history_undo(<id>)` refuses with that reason, and what was done,
  when and by whom stays visible.
- **Downtime**: with the plugin off (`duckdb_enable = OFF`) or the server
  down nothing ends; the first idle pass after the restart catches up.
- **Earlier**: `duckdb_history_undo_purge(<id>)` (once the DBA is
  satisfied) makes a request final at once.
- **DDL and unload**: a refresh after DDL, a resync / reattach and an
  unload first make the pending requests on the table final (warning in
  the error log, records `final (DDL)` / `final (unload)`), so the rebuild
  of a copy never carries marks.
- **Session bypass is recorded**: with `duckdb_history_undo = OFF` on a
  table that has undo, the record and the result say `undo skipped
  (session)` and the error log has a line.
- **Attribute changes.** Adding or raising `history_undo_days`: applies to
  new requests (the column is added if missing). Lowering it: pending
  requests keep their window, new ones follow the new value. Removing it:
  pending requests become final at once, with a warning. Today any
  `SECONDARY_ENGINE_ATTRIBUTE` clause makes the applier refresh the whole
  copy (`duckdb_ddl.cc`, `classify()`); a change that only touches
  `history_undo_days` will be applied as metadata (registry, hidden column)
  without a refresh.
- **Visible**: per request the end of its window in
  `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`, per table the attribute in
  `DUCKDB_TABLES`; status `duckdb_history_undo_rows_final`.
- **Space**: during the window the deleted rows still take their space (the
  price of being able to bring them back), but there is no second copy;
  after it, DuckDB reuses the freed space at its next checkpoint (the file
  does not shrink, as with any delete in the copy).
- **Performance (measured 2026-11-29)**: the filter costs nothing outside
  an undo window (it is not in the SQL) and on tables without the
  attribute (no column). During a window, measured in DuckDB v2.0.0 (the
  release build's library, `duckq`) on a 30-million-row on-disk table, 8
  threads, best of 3 x 10 runs, the query with `"__deleted_by" IS NULL`
  against the same query without it:

  | Query | Marks clustered (200k rows in 2 row groups: a real `WHERE created_at < ...` delete) | Marks scattered (1,000 rows over all row groups) |
  |---|---|---|
  | GROUP BY year, flag: sum, count | 109 -> 113 ms (+3%) | 121 -> 150 ms (+24%) |
  | date range: count, sum | 36 -> 40 ms (+11%) | 42 -> 51 ms (+21%) |
  | WHERE flag = 3: count(DISTINCT note) | 43 -> 50 ms (+14%) | 51 -> 67 ms (+32%) |

  The estimate made before (a low single-digit percent) was right only for
  the most clustered case: DuckDB skips the filter in row groups whose
  statistics have no mark, and evaluates it elsewhere. A history delete by
  date or key range marks rows that sit together, so +3% to +14% on FULL
  queries of that table, for at most the window (1 day by default); a
  delete scattered over the whole table costs up to a third more during
  the window. LIVE queries never pay it (they exclude archived rows
  anyway).

### Hidden schema

`__duckdb` (created by the plugin's internal session at the first
replicated request; the DDL replicates). As implemented (2026-11-29):

```sql
CREATE TABLE __duckdb.history_requests (
  id           BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  request_key  VARCHAR(128) NOT NULL,      -- source server_uuid:time:counter
  kind         VARCHAR(8) NOT NULL,        -- DELETE / UPDATE
  db           VARCHAR(64) NOT NULL,
  tbl          VARCHAR(64) NOT NULL,
  force_live   TINYINT NOT NULL,
  with_undo    TINYINT NOT NULL,           -- the source session's duckdb_history_undo
  rowid_sql    LONGTEXT NOT NULL,          -- the rows, in DuckDB SQL (source's translation)
  sets_sql     LONGTEXT NOT NULL,          -- UPDATE: "c" = <DuckDB literal>, ...
  columns_sql  LONGTEXT NOT NULL,          -- UPDATE: the copy columns set
  stmt         LONGTEXT NOT NULL,          -- as the user wrote it
  requested_by VARCHAR(288) NOT NULL,
  requested_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)
) ENGINE = InnoDB DEFAULT CHARSET = utf8mb4;
```

Only the plugin writes it: the guard refuses INSERT and UPDATE by anyone
else (a row added by hand would be applied by every server); DELETE of old
rows is allowed housekeeping, and the applier reads only its insert
events. The plugin's session forces `binlog_format = ROW` and
`binlog_row_image = FULL` for its write, whatever the global defaults.
Local requests never touch it.

## Low Level Design

### Files

| File | Change |
|---|---|
| `duckdb_history_requests.cc/.h` (new) | the functions (init / main / deinit), checks, translation request, local apply, undo, undo purge |
| `duckdb_binlog_reader.cc` | insert events of `__duckdb.history_requests` become requests of their transaction (`request_row()`); at its end the pending batch is committed and each request applied (`apply_requests()`) |
| `duckdb_history_requests.cc` | `history_apply_replicated()`: one DuckDB transaction with the change, the record and the applied position |
| `duckdb_applier.cc` | `write_applied_position()`: the position inside the caller's transaction |
| `duckdb_session.cc` | `run_internal_statements(..., log_bin)`: an internal session that is binary-logged |
| `duckdb_binlog_reader.cc` (loop) | about hourly when idle, the end of the undo windows that passed (`history_expire_due()`) |
| `duckdb_registry.cc` | `lake.__mysql.history_requests` (record), state `DIVERGED`, per table `history_undo_days` and "has marked rows" |
| `duckdb_load.cc` | attribute `history_undo_days` (checked against the global maximum), hidden column `__deleted_by` |
| `duckdb_ddl.cc` | an undo-only attribute change is not a refresh |
| `duckdb_offload_blocks.cc` | `"__deleted_by" IS NULL` while a table has marked rows |
| `ha_duckdb.cc` | function registration, `DUCKDB_HISTORY_ADMIN`, variables, status, I_S table |
| `duckdb_guard.cc` | writes to `__duckdb` by anyone but the plugin |

### Records in the lake

- `lake.__mysql.history_requests`: id (this server's own sequence, local
  and replicated requests alike: ids differ between servers), mode, table,
  kind, force, rows, state (`done`, `failed: ...`, `undone`, `final`),
  time, undo mode, end of the undo window (NULL without undo), and for
  replicated requests the GTID and the source's request key (columns added
  by migration to older lakes).
- `__deleted_by` in a history copy with undo: the request that deleted
  the row, NULL otherwise.
- `lake.__mysql.undo_<id>` (updates with undo only): row key and the old
  values of the changed columns.

### Why undo is needed

A copy's archived rows exist only in DuckDB; once deleted on a server
nothing brings them back there (InnoDB does not have them, and there is no
way to move rows from another server's copy). Local mode lets the DBA stop
after the first server; undo lets them restore that server.

### Size

No limit (DuckDB deletes and updates by predicate are fast); progress is
shown in the stage of the session that waits.

## Implementation plan (agreed 2026-11-28)

One phase at a time, each with MTR tests and Marco's review before the
next:

| Phase | Content | State |
|---|---|---|
| 1 | `duckdb_history_delete`, local mode, `force` FALSE and TRUE (`DIVERGED` state, no offload until a reload), every refusal, `DUCKDB_HISTORY_ADMIN`, the request log, `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`, status counters; `duckdb_history_count` (dry run, same translation) | done 2026-11-28, MTR `history_request_local` |
| 2 | `duckdb_history_update` with constant SET values (weights, ENUM / SET indexes) | done 2026-11-29, MTR `history_request_update` |
| 3 | Undo (revised 2026-11-29): table attribute `history_undo_days`, `duckdb_history_undo_max_retention_days` (default 1), session `duckdb_history_undo`, marks for deletes, narrow before-images for updates, no undo of live rows, `duckdb_history_undo`, `duckdb_history_undo_purge`, end of the window by the applier, undo-only attribute change without refresh, performance check | done 2026-11-29, MTR `history_request_undo` |
| 4 | Replicated mode (third argument) through `__duckdb.history_requests` and the binary log | done 2026-11-29, MTR `history_request_replicated`, `history_request_rpl`, `history_request_wait` |

## Phase 1 as implemented (2026-11-28)

- `duckdb_history_requests.cc`: the two functions (registered at plugin init
  with the `udf_registration` service, unregistered at deinit), a small
  lexer that accepts only `DELETE FROM [db.]t WHERE ...` (no modifiers,
  alias, USING, JOIN, PARTITION, ORDER BY, LIMIT, subquery, executable
  comment or second statement), the request log
  (`lake.__mysql.history_requests`, created when the lake opens) and the
  INFORMATION_SCHEMA table.
- Translation: a thread of its own opens an internal session
  (`run_statements_as()`, `duckdb_session.cc`), sets the caller's
  `sql_mode`, `time_zone`, `div_precision_increment`, `lc_time_names`,
  character sets, `use_secondary_engine = FORCED` and FULL scope, then
  assigns the caller's security context with its active roles and runs
  `SELECT 1 FROM db.t WHERE <cond>`. The optimize hook, seeing a request on
  its thread (`history_translating()`), captures the generator's SQL and
  stops the statement (`history_translate_capture()`); the rows to change
  are `SELECT t0.rowid FROM lake.db.t AS t0 WHERE <translated cond>`, and
  the change is `DELETE FROM lake.db.t WHERE rowid IN (...)` (plus
  `__archived_at IS NOT NULL` with force FALSE). A constant WHERE, a
  subquery, a view or more than one table are refused there. While
  translating, a DIVERGED copy is still accepted and FULL scope needs no
  `DUCKDB_HISTORY_READER` (the function checks `DUCKDB_HISTORY_ADMIN`).
- Privileges are checked twice: `DUCKDB_HISTORY_ADMIN` and DELETE (count:
  SELECT) in the caller's session, and everything the WHERE uses by MySQL
  itself during the translation, as the caller (MTR: a routine without
  EXECUTE and a table without SELECT are refused with MySQL's errors).
- `DIVERGED`: a registry state (`lake.__mysql.tables.state = 'diverged'`)
  set when force deleted live rows; the applier keeps applying, the offload
  refuses `diverged:db.t`, a load (resync) clears it.

## Phase 2 as implemented (2026-11-29)

- The lexer also accepts `UPDATE [db.]t SET col = <value> [, ...] WHERE
  ...` (unqualified columns, each once, no subquery);
  `duckdb_history_count` takes a DELETE or an UPDATE.
- The SET values are the select list of the translation query (`SELECT
  (<v1>), (<v2>) FROM db.t WHERE <cond>`), so MySQL resolves them as it
  would in the UPDATE. The capture refuses a value that is not a constant,
  the primary key, a generated column or an unknown column, stores each
  value in the table's own field (`Item::save_in_field`; anything but
  `TYPE_OK` is refused: out of range, truncated, NULL in NOT NULL), and
  writes a one-row DuckDB chunk with the load's own functions
  (`store_field()`, `collation_weight()`, the ENUM / SET index): the value
  is encoded exactly as a load encodes it.
- The change: in one DuckDB transaction under `apply_mutex`, the chunk is
  appended to a temporary table and `UPDATE lake.db.t AS tgt SET c = v.c,
  "__w_c" = v."__w_c", ... FROM v WHERE tgt.rowid IN (<rows>)` (plus
  `__archived_at IS NOT NULL` with force FALSE); the request is recorded
  with kind `UPDATE`. (Phase 4 replaced the temporary table in the UPDATE
  by DuckDB literals of the same values, for both modes.)
- MTR `history_request_update` compares the updated archived rows with an
  InnoDB table storing the same values (accented `_ci` text and its weight,
  ENUM and its index, CHAR with trailing spaces, DECIMAL, a leap-day DATE,
  a negative TIME, TIMESTAMP under `+02:00` read again under `+00:00`,
  NULLs, a generated column): identical.

## Phase 3 as implemented (2026-11-29)

- Attribute `history_undo_days` (`parse_attributes()`, `duckdb_load.cc`):
  a positive integer, only with `retain_history`; above
  `duckdb_history_undo_max_retention_days` an explicit SECONDARY_LOAD is
  refused, while through DDL (the applier) the value is capped with a
  warning, never a stale copy for a setting. Stored in
  `lake.__mysql.tables.undo_days`, shown in `DUCKDB_TABLES.HISTORY_UNDO_DAYS`.
- The column `__deleted_by UBIGINT` is added after the swap of a load
  (metadata only; the load appends whole chunks of the other columns), and
  the applier appends NULL for it (`kDeletedByColumn`, `duckdb_applier.cc`).
  The structure check of a takeover ignores it.
- Attribute-only DDL: `classify()` (`duckdb_ddl.cc`) reports a
  `SECONDARY_ENGINE_ATTRIBUTE` clause alone as `attribute_only`; the reader
  runs the internal SECONDARY_LOAD with an attribute request, and the load
  applies a `history_undo_days` change as metadata (`apply_undo_attribute()`:
  the column added or dropped, the registry updated); a `retain_history`
  change still rebuilds the copy. It is not counted in
  `duckdb_apply_ddl_refreshes` (MTR: 0 refreshes for two such changes).
- A refresh after DDL, a resync / reattach / adopt and an unload call
  `history_finalize_table()` first (records `final (DDL)`, `final (reload)`,
  `final (unload)`, `final (undo removed)`).
- Delete with undo: `UPDATE ... SET "__deleted_by" = <id>` on the archived
  rows; with force the live rows are deleted at once (no undo; the record
  says `none (live rows)` when only live rows changed). Update with undo:
  `lake.__mysql.undo_<id>` = row key + the changed copy columns, before the
  update. The request record has `undo` (`table`, `skipped (session)`,
  `none`, `none (live rows)`) and `undo_until`.
- Hidden marks: a registry flag per table (`has_marks`, rebuilt from the
  request log when the lake opens); while set, the generator reads the
  table as `(SELECT * FROM lake.db.t WHERE "__deleted_by" IS NULL)`; a
  history request translates without it and adds the condition itself.
- `duckdb_history_undo(id)`: newest first per table (a later request with
  a pending window blocks it); a delete clears its marks, an update writes
  the old values back by key (`__archived_at` and the primary key) and
  drops its before-image. `duckdb_history_undo_purge(id)`: final at once.
- End of the window: the reader, when idle, calls
  `history_expire_due_now()` / `history_expire_due()` about once an hour
  and once soon after the lake opens; each request is made final in its
  own DuckDB transaction under `apply_mutex`. Status
  `duckdb_history_undo_rows_final`. A debug point
  (`duckdb_history_undo_expire_now`) ends every window for MTR.
- `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` adds `UNDO_MODE` and
  `UNDO_UNTIL` (`UNDO` is a reserved word).

## Phase 4 as implemented (2026-11-29)

- One change path for both modes: `ChangeSpec` (table, rows as DuckDB SQL,
  SET as DuckDB literals, force, the session's undo choice, statement,
  requester) and `apply_change()`, which runs inside an open DuckDB
  transaction under `apply_mutex` and checks this server's copy (loaded,
  `retain_history`, undo attribute, marks). Local mode calls it from the
  function; replicated mode from the applier on every server.
- UPDATE values as literals (`literal_sets()`): the chunk the capture
  built (phase 2) goes into a temporary table, and each value is printed as
  DuckDB SQL that gives it back exactly: `from_hex('...')` for BLOB columns
  (weights, binary strings), `CAST('<text>' AS <type>)` for the others,
  NULL as NULL. Local mode uses the same literals (the phase 2 `UPDATE ...
  FROM` the temporary table is gone), so `history_request_update` checks
  them against InnoDB too.
- Replicated write: checks first (binary log on, `sql_log_bin` on, server
  not `read_only` / `super_read_only`), the translation in the caller's
  session as in local mode, then a plugin thread runs an internal session
  with the binary log on (`run_internal_statements(..., log_bin = true)`):
  `CREATE DATABASE / TABLE IF NOT EXISTS`, and the INSERT with every string
  as a hex literal (`_utf8mb4 0x...`, independent of `sql_mode` and
  character sets). The request is its own transaction with its own GTID.
- The reader stores the Table_map of `__duckdb.history_requests` although
  it has no copy, decodes its WRITE_ROWS into `ReplicatedRequest`s, and at
  the end of the transaction commits the pending batch, then for each
  request runs `history_apply_replicated()`: BEGIN, `apply_change()` (or,
  when this copy cannot take it, a `failed: <reason>` record), the applied
  position and GTID, COMMIT. The applier's position moves with it, so a
  restart never applies a request twice (MTR: `duckdb_enable` OFF / ON, no
  new record).
- The source's function then waits for its own applier (at most
  `duckdb_history_request_wait_timeout`) and reads the local record by
  request key: `done` gives the result, anything else an error; a timeout
  gives `request pending (replicated): ... (REQUEST_KEY <key>)`. A debug
  point (`duckdb_hold_history_request`) holds the applier for MTR.
  Counters: the appliers count replicated requests (once per server), the
  function counts local ones.
- Undo stays per server: each server marks or keeps its own before-image
  under its own id; `duckdb_history_undo(<id>)` takes this server's id
  (`INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS.GTID` links the records of
  one request across servers).
- The I_S table adds `GTID` and `REQUEST_KEY` (the source's key, the same
  on every server); `STATE` is up to 512 characters (failure reasons).
- Crash tests are DWL-10 (beta), as agreed: its crash points include a
  history request and its undo. By design the request and the position
  are in one DuckDB transaction, so a crash leaves both or neither, as for
  every batch.

## Test Plan

MTR suite `duckdb`:

1. `history_request_refusals`: every refusal of FR 2 and 3, nothing
   changed.
2. `history_request_local`: purge rows (tagged), delete archived rows
   locally, update a flag on archived rows; FULL shows it, LIVE identical
   to InnoDB; the binary log has no event for it.
3. `history_request_replicated` (one server): replicated delete and update
   (accented `_ci` text, ENUM, DECIMAL, TIMESTAMP in a session time zone, a
   binary string with a quote) applied by the server's own applier; each
   request one GTID; the rows in `__duckdb.history_requests`; undo by local
   id; no double apply after an applier restart; refusals (`sql_log_bin =
   0`, `read_only`, three arguments to the dry run); the guard refuses
   INSERT / UPDATE on `__duckdb` and allows DELETE.
3c. `history_request_wait` (debug build): with the applier held, a
   replicated request returns `pending` and is applied when the applier
   goes on; a local request times out with an error and changes nothing.
3b. `history_request_rpl` (source and replica, each with its own lake): the
   replica applies the source's replicated requests with identical values,
   not its local one; a table the replica has no copy of is recorded
   `failed: ...` there and the applier goes on; undo on the replica leaves
   the source unchanged.
4. `history_request_force`: TRUE on live rows: copy `DIVERGED`, offload
   refused, reload restores it.
5. `history_request_collation`: a WHERE on a `_ci` column with trailing
   spaces matches the rows InnoDB would.
6. `history_request_undo`: on a table with `history_undo_days`: delete
   (rows marked, invisible to FULL queries, the filter only while marks
   exist), undo (rows back); update, undo (old values back); newest first;
   undo refused after `duckdb_history_undo_purge` and after the window (a
   debug point moves the clock); `duckdb_history_undo = OFF` and tables
   without the attribute delete at once; live rows with force never
   undoable; the attribute above the global maximum refused; an undo-only
   attribute change without a refresh; `duckdb_history_undo_rows_final`.
7. Crash between request and commit (debug point) runs it once: in
   DWL-10's crash tests (beta).
