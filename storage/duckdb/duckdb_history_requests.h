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
*/

#ifndef STORAGE_DUCKDB_DUCKDB_HISTORY_REQUESTS_H_
#define STORAGE_DUCKDB_DUCKDB_HISTORY_REQUESTS_H_

#include <string>

#include "mysql/components/services/registry.h"

class THD;
struct LEX;
struct st_mysql_information_schema;

namespace duckdb_se {

/** The dynamic privilege the functions require (with DELETE on the table). */
extern const char kHistoryAdminPrivilege[];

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

/** Status counters. */
unsigned long long history_requests_done();
unsigned long long history_request_rows();
unsigned long long history_request_failures();

/** INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS. */
extern st_mysql_information_schema i_s_history_requests_descriptor;
int i_s_history_requests_init(void *p);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_HISTORY_REQUESTS_H_
