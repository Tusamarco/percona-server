/* Copyright (c) 2026-present, Marco Tusa. All rights reserved.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

/*
  History maintenance (DWL#8): loadable functions that change the rows of a
  DuckDB copy that InnoDB does not have (archived rows of retain_history
  tables), with MySQL's semantics.

    SELECT duckdb_history_delete('DELETE FROM db.t WHERE ...', force);
    SELECT duckdb_history_update('UPDATE db.t SET c = 1 WHERE ...', force);
    SELECT duckdb_history_count('DELETE ... | UPDATE ...', force);

  Phase 1: local mode (this server's copy only, not in the binary log),
  force FALSE (archived rows only) or TRUE (live rows too: the copy becomes
  DIVERGED), the dry run, the request log and its INFORMATION_SCHEMA table.
  Phase 2: duckdb_history_update (constant SET values).
  Phase 3: undo, per table ("history_undo_days").
  Phase 4: replicated mode (third argument TRUE): the request is a row of
  __duckdb.history_requests written to the binary log; every server's
  binlog applier, the source's included, applies it to its own copy.
*/

#ifndef STORAGE_DUCKDB_DUCKDB_HISTORY_REQUESTS_H_
#define STORAGE_DUCKDB_DUCKDB_HISTORY_REQUESTS_H_

#include <string>

#include "duckdb.h"
#include "mysql/components/services/registry.h"

class THD;
struct LEX;
struct st_mysql_information_schema;

namespace duckdb_se {

/** The dynamic privilege the functions require (with DELETE on the table). */
extern const char kHistoryAdminPrivilege[];

/** Replicated requests (DWL#8 phase 4): the InnoDB table whose rows carry
    them through the binary log. */
extern const char kRequestsDb[];
extern const char kRequestsTable[];

/** A replicated request, as the binlog applier decodes it. */
struct ReplicatedRequest {
  std::string key;  // the source's request key
  bool update{false};
  std::string db, tbl;
  bool force{false};
  bool undo_wanted{true};
  std::string rowid_sql, sets, columns, stmt, requested_by;
};

/**
  Applies a replicated request to this server's copy, in one DuckDB
  transaction with the applier's position (pos, gtid). A request this copy
  cannot take (not loaded, ...) is recorded as failed, not an error. The
  caller (the applier) holds apply_mutex. true on a DuckDB error.
*/
struct BinlogPos;
bool history_apply_replicated(duckdb_connection con,
                              const ReplicatedRequest &rq,
                              const BinlogPos &pos, const std::string &gtid,
                              std::string *err);

/** The request log, created when the lake opens. */
const char *history_requests_create_sql();

/** Registers / unregisters the functions (plugin init / deinit). */
bool register_history_functions(SERVICE_TYPE(registry) * reg);
void unregister_history_functions(SERVICE_TYPE(registry) * reg);

/**
  True while the calling thread translates a history request: the offload
  hook then hands the generated SQL back instead of running it, and a
  DIVERGED copy is still translated.
*/
bool history_translating();

/**
  Called by the offload optimize hook after the generator ran, when
  history_translating(): records the translation (or the refusal reason)
  for the waiting request. Always true: the statement must not run.
*/
bool history_translate_capture(THD *thd, LEX *lex, const std::string &sql,
                               const std::string &reason);

/** DWL#8 undo settings (ha_duckdb.cc): the global maximum of
    "history_undo_days", and the session switch duckdb_history_undo. */
unsigned history_undo_max_days();
bool history_undo_enabled(THD *thd);
/** duckdb_history_request_wait_timeout (seconds, 0: no limit). */
unsigned long history_request_wait_seconds(THD *thd);

/**
  Makes the pending requests on a table final (marked rows deleted,
  before-images dropped): before a refresh after DDL, a resync / reattach
  or an unload, so the rebuild of a copy never carries marks. `why` goes in
  the records ("DDL", "unload"). true on error.
*/
bool history_finalize_table(const std::string &db, const std::string &table,
                            const char *why, std::string *err);

/** Called by the binlog applier when idle: true when an expiry pass is due
    (about once an hour, and once soon after the lake opens); then
    history_expire_due() ends the undo windows that passed. */
bool history_expire_due_now();
void history_expire_due();

/** After the registry reload, when the lake opens: tables with marked rows. */
bool history_load_marks(duckdb_connection con, std::string *err);

/** The request log's later columns, for lakes created before them. */
const char *const *history_requests_migration_sql();

/** Status counters. */
unsigned long long history_undo_rows_final();
unsigned long long history_requests_done();
unsigned long long history_request_rows();
unsigned long long history_request_failures();

/** INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS. */
extern st_mysql_information_schema i_s_history_requests_descriptor;
int i_s_history_requests_init(void *p);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_HISTORY_REQUESTS_H_
