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
  MySQL's collation code as DuckDB scalar functions (DWL#9 item 2): the
  offload calls them where DuckDB's own string semantics differ from
  MySQL's, so the result is MySQL's by construction.

    mysql_like(s VARCHAR, pattern BLOB, escape INTEGER, collation INTEGER)
      -> BOOLEAN: s LIKE pattern under the collation (its wildcmp). s is
      the copy's UTF-8 text; pattern is already in the collation's
      character set; escape is Item_func_like::escape().
    mysql_weight(s VARCHAR, collation INTEGER) -> BLOB: MySQL's weight of s
      under the collation, the same bytes as a weight column of the copy.
    mysql_locate(haystack VARCHAR, needle VARCHAR, start BIGINT,
      collation INTEGER) -> BIGINT: MySQL's LOCATE / INSTR / POSITION under
      the collation (its strstr), from the start position.

  Registered once when the lake opens: DuckDB keeps them in its system
  catalog, visible to every connection, not stored in the file. They run
  in DuckDB's worker threads, where current_thd is null and MySQL's string
  stack guard does not check: the generator bounds the recursion of LIKE
  (kMaxLikeWildcards).
*/

#ifndef STORAGE_DUCKDB_DUCKDB_MYSQL_FUNCTIONS_H_
#define STORAGE_DUCKDB_DUCKDB_MYSQL_FUNCTIONS_H_

#include <string>

#include "duckdb.h"

namespace duckdb_se {

/** A LIKE pattern with more '%' is refused: each '%' is one recursion
    level of wildcmp (about 128 bytes of stack), with no stack check
    outside MySQL's threads. */
constexpr size_t kMaxLikeWildcards = 256;

/** Registers the functions on the lake's database (through con). true on
    error. */
bool register_mysql_functions(duckdb_connection con, std::string *err);

}  // namespace duckdb_se

#endif  // STORAGE_DUCKDB_DUCKDB_MYSQL_FUNCTIONS_H_
