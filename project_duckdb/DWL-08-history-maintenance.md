# DWL#8: History maintenance: duckdb_history_delete and duckdb_history_update

Affects: Percona Server 9.7 — Status: design agreed (2026-11-28; replaces
the stored-procedure design of 2026-11-27), pending implementation, part of
the POC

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
- Undo: every request keeps the rows it deleted / the old values it
  updated, so the DBA can roll it back on the server where it ran
  (`duckdb_history_undo(<id>)`). The undo copy expires after
  `duckdb_history_undo_retention_days`; each server's binlog applier
  deletes expired undo copies, when idle (see "Undo and its expiry").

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

Result: one string, `request <id>: <n> rows deleted` / `updated`, or an
error. Every request, local or replicated, is recorded in
`INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS` on the server that applied it,
with the time its undo copy expires.

```sql
SELECT duckdb_history_undo(42);        -- restores request 42 on this server
SELECT duckdb_history_undo_purge(42);  -- drops request 42's undo copy now
```

| Variable | Default | Meaning |
|---|---|---|
| `duckdb_history_undo_retention_days` | 7 | days an undo copy is kept (global, dynamic; applies to new requests). 0: no undo copy is written, for legal erasure, where the undo copy would be the data to erase |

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
   applier (`duckdb_offload_wait_timeout_ms`; after the timeout it returns
   `request <id>: pending`).
6. A replicated request whose table is not loaded on a server is skipped
   there (`failed: <reason>` in that server's I_S table); the applier goes
   on.
7. Undo: the rows a request deletes or the old values it updates are
   kept in the lake, in the same DuckDB transaction as the change, unless
   `duckdb_history_undo_retention_days` is 0. `duckdb_history_undo(<id>)`
   restores them on this server (local, never replicated); refused once
   the undo copy expired or was purged, or when a later request changed
   the same rows. `duckdb_history_undo_purge(<id>)` drops a request's undo
   copy at once. Both need `DUCKDB_HISTORY_ADMIN`.
8. Undo expiry: each server's binlog applier deletes the undo copies whose
   expiry time has passed (FR 7, "Undo and its expiry").
9. Privilege: the dynamic privilege `DUCKDB_HISTORY_ADMIN` and DELETE
   (UPDATE) on the target table, checked in the caller's session.
10. Once per statement: `SELECT duckdb_history_delete(...) FROM t` runs the
   request once and returns the same result on every row.
11. Status: `duckdb_history_requests`, `duckdb_history_request_rows`,
    `duckdb_history_request_failures`, `duckdb_history_undo_rows_purged`.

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

The statement is parsed by the server's parser in the internal session;
`SELECT 1 FROM db.t WHERE <cond>` (and the SET values) are prepared on the
InnoDB table, and the offload translator turns the Items into DuckDB SQL
as for a query (collation keys, PAD SPACE, constants). The DuckDB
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

Each server keeps, expires and restores the undo copies of the requests it
applied, local or replicated: undo copies are local data, never
replicated (`duckdb_history_undo` on one server does not undo elsewhere).

- **Kept**: in `lake.__mysql.history_undo`, written in the same DuckDB
  transaction as the change, with the request id. The request record gets
  its expiry time: request time + `duckdb_history_undo_retention_days`
  (fixed when the request runs: a later change of the variable applies to
  new requests).
- **Who deletes expired copies: the binlog applier thread of each
  server.** Its loop already wakes up regularly (at least every 60 s for
  position-only commits) and holds `apply_mutex`, which serializes every
  write to the copy, so the purge cannot conflict with a batch, a local
  request, an undo or a load, and no new thread is needed. About once an
  hour, and only when the applier is idle (nothing to apply), it deletes
  the expired undo rows in small DuckDB transactions, so the apply lag is
  never delayed by cleanup.
- **After expiry** the request record stays, marked `undo expired`:
  `duckdb_history_undo(<id>)` refuses with that reason, and what was done,
  when and by whom stays visible.
- **Downtime**: with the plugin off (`duckdb_enable = OFF`) or the server
  down nothing expires; the first idle pass after the restart catches up.
- **Earlier removal**: `duckdb_history_undo_purge(<id>)` (once the DBA is
  satisfied), or retention 0 (no undo copy at all).
- **Visible**: the expiry time per request in
  `INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS`; status
  `duckdb_history_undo_rows_purged`.
- **Space**: rows deleted (by a request or by the expiry) free space
  inside `repository.duckdb`, which DuckDB reuses after its next
  checkpoint; the file does not shrink, as with any delete in the copy.

### Hidden schema

`__duckdb` (created by the plugin's internal session at the first
replicated request; the DDL replicates):

```sql
CREATE TABLE __duckdb.history_requests (
  id           BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  kind         ENUM('DELETE','UPDATE') NOT NULL,
  stmt         LONGTEXT NOT NULL,          -- as the user wrote it
  duckdb_sql   LONGTEXT NOT NULL,          -- translated on the source
  force_live   BOOLEAN NOT NULL,
  requested_by VARCHAR(288) NOT NULL,
  requested_at TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)
) ENGINE = InnoDB;
```

Only the plugin writes it (the guard refuses other writes); the applier
reads only its insert events. Local requests never touch it.

## Low Level Design

### Files

| File | Change |
|---|---|
| `duckdb_history_requests.cc/.h` (new) | the functions (init / main / deinit), checks, translation request, local apply, undo, undo purge |
| `duckdb_binlog_reader.cc` | insert events of `__duckdb.history_requests` become requests in the batch stream |
| `duckdb_applier.cc` | applies a request: batch commit, undo rows, statement, record, position |
| `duckdb_binlog_reader.cc` (loop) | the hourly purge of expired undo copies when idle |
| `duckdb_registry.cc` | `lake.__mysql.history_requests` (record), `lake.__mysql.history_undo`, state `DIVERGED` |
| `ha_duckdb.cc` | function registration, `DUCKDB_HISTORY_ADMIN`, variables, status, I_S table |
| `duckdb_guard.cc` | writes to `__duckdb` by anyone but the plugin |

### Records in the lake

- `lake.__mysql.history_requests`: id (local ids and replicated ids in
  separate ranges), GTID (replicated), mode, table, kind, force, rows,
  state (`done`, `failed: ...`, `undone`, `undo expired`), time, undo
  expiry time.
- `lake.__mysql.history_undo`: request id, the deleted rows (or the old
  values of the updated columns, by primary key and `__archived_at`).

### Open points (for Marco)

1. **Why undo is needed** (decided 2026-11-28, kept as the reason): a
   copy's archived rows exist only in DuckDB; once deleted on a server
   nothing brings them back there (InnoDB does not have them, and there is
   no way to move rows from another server's copy). Local mode lets the
   DBA stop after the first server; undo lets them restore that server.
   Retention 0 per request (for legal erasure) is the global variable set
   to 0 for the session that runs it, or a fourth argument: to decide at
   implementation.
2. **Dry run.** `SELECT duckdb_history_count('DELETE ...', FALSE)`: how
   many rows the statement would change, nothing changed (proposal: yes,
   cheap and safer).
3. **Size.** No limit (DuckDB deletes and updates by predicate are fast);
   progress shown in the stage of the session that waits.

## Test Plan

MTR suite `duckdb`:

1. `history_request_refusals`: every refusal of FR 2 and 3, nothing
   changed.
2. `history_request_local`: purge rows (tagged), delete archived rows
   locally, update a flag on archived rows; FULL shows it, LIVE identical
   to InnoDB; the binary log has no event for it.
3. `history_request_replicated`: the request row in the binary log; the
   applier applies it in order between two changes of the same batch.
4. `history_request_force`: TRUE on live rows: copy `DIVERGED`, offload
   refused, reload restores it.
5. `history_request_collation`: a WHERE on a `_ci` column with trailing
   spaces matches the rows InnoDB would.
6. `history_request_undo`: delete, undo, rows back; update, undo, old
   values back; undo refused after `duckdb_history_undo_purge` and after
   expiry (a debug point moves the clock); retention 0 writes no undo
   copy; the applier's purge counted in `duckdb_history_undo_rows_purged`.
7. Manual: a replica applies a replicated request and ignores a local one
   made on the source; crash between request and commit (debug point)
   runs it once.
