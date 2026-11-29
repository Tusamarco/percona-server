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

#include "storage/duckdb/duckdb_history_requests.h"

#include <atomic>
#include <cctype>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "duckdb.h"
#include "lex_string.h"
#include "m_string.h"  // STRING_WITH_LEN
#include "mysql/components/my_service.h"
#include "mysql/components/services/udf_registration.h"
#include "mysql/plugin.h"
#include "mysql/udf_registration_types.h"
#include "mysqld_error.h"
#include "sql/auth/auth_acls.h"    // DELETE_ACL, SELECT_ACL, PROCESS_ACL
#include "sql/auth/auth_common.h"  // check_table_access
#include "sql/auth/sql_security_ctx.h"
#include "sql/binlog.h"  // mysql_bin_log
#include "sql/field.h"
#include "sql/item.h"
#include "sql/set_var.h"  // sql_mode_string_representation
#include "sql/sql_class.h"
#include "sql/sql_lex.h"
#include "sql/sql_locale.h"  // MY_LOCALE
#include "sql/sql_show.h"    // schema_table_store_record
#include "sql/table.h"
#include "sql/tztime.h"  // Time_zone
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_progress.h"  // wait_for_applier
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_session.h"
#include "storage/duckdb/duckdb_types.h"  // quote_ident, quote_literal

namespace duckdb_se {

const char kHistoryAdminPrivilege[] = "DUCKDB_HISTORY_ADMIN";

const char *history_requests_create_sql() {
  return "CREATE TABLE IF NOT EXISTS lake.__mysql.history_requests ("
         "id UBIGINT NOT NULL, mode VARCHAR NOT NULL, kind VARCHAR NOT NULL, "
         "db VARCHAR NOT NULL, tbl VARCHAR NOT NULL, force_live BOOLEAN NOT "
         "NULL, stmt VARCHAR NOT NULL, duckdb_sql VARCHAR NOT NULL, "
         "rows_changed UBIGINT NOT NULL, live_rows_changed UBIGINT NOT NULL, "
         "state VARCHAR NOT NULL, requested_by VARCHAR NOT NULL, "
         "requested_at TIMESTAMP NOT NULL)";
}

namespace {

std::atomic<unsigned long long> g_requests{0};
std::atomic<unsigned long long> g_rows{0};
std::atomic<unsigned long long> g_failures{0};

// ------------------------------------------------------------- statement
// The statement is split only far enough to find its table and its WHERE
// text; the server's parser checks the WHERE itself when it is translated.

struct Token {
  enum Kind { WORD, QUOTED_IDENT, STRING, PUNCT, END } kind{END};
  std::string text;  // identifiers unquoted, punctuation as is
  size_t begin{0};
  size_t end{0};
};

class Lexer {
 public:
  explicit Lexer(const std::string &s) : m_s(s) {}
  // false with *err on an unterminated quote or comment, or "/*!".
  bool next(Token *t, std::string *err) {
    skip_space_and_comments();
    if (m_failed) {
      *err = m_err;
      return false;
    }
    t->begin = m_pos;
    if (m_pos >= m_s.size()) {
      t->kind = Token::END;
      t->end = m_pos;
      return true;
    }
    const char c = m_s[m_pos];
    if (c == '`') return quoted(t, '`', Token::QUOTED_IDENT, err);
    if (c == '\'' || c == '"') return quoted(t, c, Token::STRING, err);
    if (is_word(c)) {
      while (m_pos < m_s.size() && is_word(m_s[m_pos])) m_pos++;
      t->kind = Token::WORD;
      t->text = m_s.substr(t->begin, m_pos - t->begin);
      t->end = m_pos;
      return true;
    }
    t->kind = Token::PUNCT;
    t->text = std::string(1, c);
    t->end = ++m_pos;
    return true;
  }

 private:
  static bool is_word(char c) {
    const auto u = static_cast<unsigned char>(c);
    return std::isalnum(u) || c == '_' || c == '$' || u >= 0x80;
  }
  void skip_space_and_comments() {
    while (m_pos < m_s.size()) {
      const char c = m_s[m_pos];
      if (std::isspace(static_cast<unsigned char>(c))) {
        m_pos++;
      } else if (c == '#' ||
                 (c == '-' && m_pos + 1 < m_s.size() && m_s[m_pos + 1] == '-' &&
                  (m_pos + 2 >= m_s.size() ||
                   std::isspace(static_cast<unsigned char>(m_s[m_pos + 2]))))) {
        while (m_pos < m_s.size() && m_s[m_pos] != '\n') m_pos++;
      } else if (c == '/' && m_pos + 1 < m_s.size() && m_s[m_pos + 1] == '*') {
        // Executable comments run their content in MySQL: not accepted.
        if (m_pos + 2 < m_s.size() &&
            (m_s[m_pos + 2] == '!' || m_s[m_pos + 2] == '+')) {
          m_failed = true;
          m_err = "executable comments (/*! */, hints) are not accepted";
          return;
        }
        const size_t close = m_s.find("*/", m_pos + 2);
        if (close == std::string::npos) {
          m_failed = true;
          m_err = "unterminated comment";
          return;
        }
        m_pos = close + 2;
      } else {
        return;
      }
    }
  }
  bool quoted(Token *t, char q, Token::Kind kind, std::string *err) {
    std::string text;
    m_pos++;
    while (m_pos < m_s.size()) {
      const char c = m_s[m_pos];
      if (c == '\\' && q != '`' && m_pos + 1 < m_s.size()) {
        text += m_s.substr(m_pos, 2);
        m_pos += 2;
      } else if (c == q && m_pos + 1 < m_s.size() && m_s[m_pos + 1] == q) {
        text += c;
        m_pos += 2;
      } else if (c == q) {
        m_pos++;
        t->kind = kind;
        t->text = text;
        t->end = m_pos;
        return true;
      } else {
        text += c;
        m_pos++;
      }
    }
    *err = "unterminated quoted text";
    return false;
  }

  const std::string &m_s;
  size_t m_pos{0};
  bool m_failed{false};
  std::string m_err;
};

bool word_is(const Token &t, const char *w) {
  return t.kind == Token::WORD && native_strcasecmp(t.text.c_str(), w) == 0;
}

struct Parsed {
  std::string db;     // as written (empty: the session's database)
  std::string table;  // as written
  std::string where;  // the condition text after WHERE
};

// DELETE FROM [db.]table WHERE <condition>, nothing else.
bool parse_delete(const std::string &stmt, Parsed *p, std::string *err) {
  Lexer lex(stmt);
  Token t;
  auto next = [&]() { return lex.next(&t, err); };
  if (!next()) return true;
  if (!word_is(t, "DELETE")) {
    *err = "the statement must be a DELETE";
    return true;
  }
  if (!next()) return true;
  if (word_is(t, "LOW_PRIORITY") || word_is(t, "QUICK") ||
      word_is(t, "IGNORE")) {
    *err = "DELETE modifiers (LOW_PRIORITY, QUICK, IGNORE) are not accepted";
    return true;
  }
  if (!word_is(t, "FROM")) {
    *err = "only DELETE FROM [db.]table WHERE ... is accepted";
    return true;
  }
  if (!next()) return true;
  auto ident = [&](std::string *out) {
    if (t.kind != Token::WORD && t.kind != Token::QUOTED_IDENT) {
      *err = "a table name is expected after FROM";
      return true;
    }
    *out = t.text;
    return false;
  };
  std::string first;
  if (ident(&first) || !next()) return true;
  if (t.kind == Token::PUNCT && t.text == ".") {
    if (!next() || ident(&p->table) || !next()) return true;
    p->db = first;
  } else {
    p->table = first;
  }
  if (t.kind == Token::END ||
      (t.kind == Token::PUNCT && t.text == ";")) {
    *err = "the statement has no WHERE clause: a statement without WHERE is "
           "never executed";
    return true;
  }
  if (!word_is(t, "WHERE")) {
    *err = "only one table, without alias, USING, JOIN or PARTITION, is "
           "accepted";
    return true;
  }
  const size_t where_begin = t.end;
  size_t where_end = where_begin;
  int depth = 0;
  for (;;) {
    if (!next()) return true;
    if (t.kind == Token::END) break;
    if (t.kind == Token::PUNCT) {
      if (t.text == "(") depth++;
      if (t.text == ")") depth--;
      if (t.text == ";") {
        // A final ";" is fine; another statement after it is not.
        Token rest;
        if (!lex.next(&rest, err)) return true;
        if (rest.kind != Token::END) {
          *err = "only one statement is accepted";
          return true;
        }
        break;
      }
    }
    if (t.kind == Token::WORD) {
      if (depth == 0 && (word_is(t, "ORDER") || word_is(t, "LIMIT"))) {
        *err = "ORDER BY and LIMIT are not accepted";
        return true;
      }
      if (word_is(t, "SELECT")) {
        *err = "subqueries are not accepted in the WHERE clause";
        return true;
      }
    }
    where_end = t.end;
  }
  p->where = stmt.substr(where_begin, where_end - where_begin);
  if (p->where.find_first_not_of(" \t\r\n") == std::string::npos) {
    *err = "the statement has no WHERE condition: a statement without WHERE "
           "is never executed";
    return true;
  }
  return false;
}

std::string mysql_ident(const std::string &name) {
  std::string out = "`";
  for (char c : name) {
    out += c;
    if (c == '`') out += '`';
  }
  return out + "`";
}

std::string sql_text(const std::string &value) {
  std::string out = "'";
  for (char c : value) {
    if (c == '\'' || c == '\\') out += c == '\'' ? '\'' : '\\';
    out += c;
  }
  return out + "'";
}

// ----------------------------------------------------------- translation

struct Translation {
  bool done{false};
  std::string reason;  // refused by the translator
  std::string db, table;
  std::string rowid_sql;  // SELECT t0.rowid FROM lake.db.t AS t0 WHERE ...
};

std::mutex g_tr_mutex;
std::map<std::thread::id, Translation *> g_translations;

struct TranslationScope {
  explicit TranslationScope(Translation *t) {
    std::lock_guard<std::mutex> lk(g_tr_mutex);
    g_translations[std::this_thread::get_id()] = t;
  }
  ~TranslationScope() {
    std::lock_guard<std::mutex> lk(g_tr_mutex);
    g_translations.erase(std::this_thread::get_id());
  }
};

Translation *translation_here() {
  std::lock_guard<std::mutex> lk(g_tr_mutex);
  const auto it = g_translations.find(std::this_thread::get_id());
  return it == g_translations.end() ? nullptr : it->second;
}

// Translates the WHERE of p with the caller's settings and privileges, in an
// internal session on a thread of its own (the caller's thread keeps its
// session; the internal one runs there and is closed before we return).
bool translate(THD *thd, const Parsed &p, Translation *out, std::string *err) {
  std::string db = p.db;
  if (db.empty()) {
    if (thd->db().str == nullptr || thd->db().length == 0) {
      *err = "no database selected: name the table as db.table";
      return true;
    }
    db.assign(thd->db().str, thd->db().length);
  }
  LEX_STRING mode{nullptr, 0};
  sql_mode_string_representation(thd, thd->variables.sql_mode, &mode);
  std::vector<std::string> setup;
  setup.push_back("SET SESSION sql_mode = " +
                  sql_text(mode.str != nullptr ? mode.str : ""));
  if (const String *tz = thd->variables.time_zone->get_name(); tz != nullptr)
    setup.push_back("SET SESSION time_zone = " +
                    sql_text(std::string(tz->ptr(), tz->length())));
  setup.push_back("SET SESSION div_precision_increment = " +
                  std::to_string(thd->variables.div_precincrement));
  setup.push_back("SET SESSION lc_time_names = " +
                  sql_text(thd->variables.lc_time_names->name));
  setup.push_back("SET SESSION character_set_client = " +
                  sql_text(thd->variables.character_set_client->csname));
  setup.push_back(
      "SET SESSION collation_connection = " +
      sql_text(thd->variables.collation_connection->m_coll_name));
  setup.push_back("SET SESSION use_secondary_engine = FORCED");
  setup.push_back("SET SESSION duckdb_history_scope = 'FULL'");
  setup.push_back("SET SESSION duckdb_offload_wait_applied = OFF");
  const std::string query = "SELECT 1 FROM " + mysql_ident(db) + "." +
                            mysql_ident(p.table) + " WHERE " + p.where;

  std::string session_err;
  bool attach_failed = false;
  const Security_context *as = thd->security_context();
  std::thread worker([&] {
    attach_failed = session_thread_attach();
    if (!attach_failed) {
      TranslationScope scope(out);
      unsigned sql_errno = 0;
      run_statements_as(setup, query, as, &session_err, &sql_errno);
    }
    session_thread_end(!attach_failed);
  });
  worker.join();
  if (attach_failed) {
    *err = "cannot start the translation session";
    return true;
  }
  if (!out->done) {
    *err = session_err.empty()
               ? "the WHERE clause is constant or matches no row by itself; "
                 "it is not accepted"
               : session_err;
    return true;
  }
  if (!out->reason.empty()) {
    *err = "the WHERE clause cannot be translated exactly (" + out->reason +
           ")";
    return true;
  }
  return false;
}

// ------------------------------------------------------------- execution

bool binlog_end(BinlogPos *pos) {
  Log_info info;
  if (mysql_bin_log.get_current_log(&info) != 0) return true;
  *pos = BinlogPos{binlog_base_name(info.log_file_name),
                   static_cast<unsigned long long>(info.pos)};
  return false;
}

std::string requester(THD *thd) {
  const Security_context *sctx = thd->security_context();
  return std::string(sctx->priv_user().str, sctx->priv_user().length) + "@" +
         std::string(sctx->priv_host().str, sctx->priv_host().length);
}

bool query_count(duckdb_connection c, const std::string &sql,
                 unsigned long long *n, std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "query failed";
    duckdb_destroy_result(&res);
    return true;
  }
  *n = duckdb_row_count(&res) > 0 ? duckdb_value_uint64(&res, 0, 0) : 0;
  duckdb_destroy_result(&res);
  return false;
}

struct Request {
  std::string stmt;
  bool force{false};
  bool count_only{false};
};

struct Outcome {
  unsigned long long id{0};
  unsigned long long rows{0};
  unsigned long long live_rows{0};
};

// The common part of the functions: checks, translation, the change (or the
// count). true on error with *err for the client.
bool run_request(THD *thd, const Request &rq, Outcome *out,
                 std::string *err) {
  if (thd->in_active_multi_stmt_transaction()) {
    *err = "not accepted inside a transaction: the change would not be part "
           "of it and could not roll back with it";
    return true;
  }
  if (!Lake::instance().is_open()) {
    *err = "the DuckDB repository is not open (duckdb_enable)";
    return true;
  }
  if (!thd->security_context()
           ->has_global_grant(STRING_WITH_LEN(kHistoryAdminPrivilege))
           .first) {
    *err = std::string("the ") + kHistoryAdminPrivilege +
           " privilege is required";
    return true;
  }
  Parsed p;
  if (parse_delete(rq.stmt, &p, err)) return true;
  Translation tr;
  if (translate(thd, p, &tr, err)) return true;

  // The table privilege the statement itself would need, on the table the
  // server resolved.
  Table_ref tl(tr.db.c_str(), tr.db.size(), tr.table.c_str(), tr.table.size(),
               tr.table.c_str(), TL_READ);
  if (check_table_access(thd, rq.count_only ? SELECT_ACL : DELETE_ACL, &tl,
                         false, 1, true)) {
    *err = std::string(rq.count_only ? "SELECT" : "DELETE") +
           " privilege on " + tr.db + "." + tr.table + " is required";
    return true;
  }
  TableState state;
  if (!Registry::instance().snapshot(tr.db, tr.table, &state) ||
      !state.usable()) {
    *err = tr.db + "." + tr.table + " has no loaded DuckDB copy";
    return true;
  }
  if (!rq.force && !state.retain_history) {
    *err = tr.db + "." + tr.table +
           " does not keep history: with force FALSE there is nothing to "
           "change";
    return true;
  }

  // Every change already in the binary log is in the copy first, so the
  // statement sees the rows the copy will have.
  BinlogPos end;
  if (binlog_end(&end)) {
    *err = "cannot read the binary log position";
    return true;
  }
  const WaitResult w = wait_for_applier(thd, end, 0, "the binary log end",
                                        nullptr, nullptr, nullptr);
  if (w == WaitResult::KILLED) {
    *err = "interrupted while waiting for the binlog applier";
    return true;
  }
  if (w != WaitResult::APPLIED) {
    *err = "the binlog applier is not running";
    return true;
  }

  const std::string lake =
      "lake." + quote_ident(tr.db) + "." + quote_ident(tr.table);
  const std::string rows_of = " WHERE rowid IN (" + tr.rowid_sql + ")";
  const std::string archived_only =
      state.retain_history ? " AND \"__archived_at\" IS NOT NULL" : "";
  const std::string live_only =
      state.retain_history ? " AND \"__archived_at\" IS NULL" : "";
  const std::string target = rows_of + (rq.force ? "" : archived_only);

  std::string lake_err;
  std::unique_ptr<Lake::Connection> con =
      Lake::instance().connect(thd, &lake_err);
  if (con == nullptr) {
    *err = lake_err;
    return true;
  }
  if (rq.count_only) {
    if (con->execute(
            [&](duckdb_connection c, std::string *e) {
              return query_count(c, "SELECT count(*) FROM " + lake + target,
                                 &out->rows, e);
            },
            &lake_err)) {
      *err = lake_err;
      return true;
    }
    return false;
  }

  const std::string delete_sql = "DELETE FROM " + lake + target;
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  bool began = false;
  const bool failed = con->execute(
      [&](duckdb_connection c, std::string *e) {
        if (run_sql(c, "BEGIN TRANSACTION", e)) return true;
        began = true;
        if (rq.force &&
            query_count(c, "SELECT count(*) FROM " + lake + rows_of + live_only,
                        &out->live_rows, e))
          return true;
        duckdb_result res;
        if (duckdb_query(c, delete_sql.c_str(), &res) == DuckDBError) {
          const char *m = duckdb_result_error(&res);
          *e = m != nullptr ? m : "DELETE failed";
          duckdb_destroy_result(&res);
          return true;
        }
        out->rows = duckdb_rows_changed(&res);
        duckdb_destroy_result(&res);
        if (query_count(c,
                        "SELECT coalesce(max(id), 0) + 1 FROM "
                        "lake.__mysql.history_requests",
                        &out->id, e))
          return true;
        if (run_sql(c,
                    "INSERT INTO lake.__mysql.history_requests VALUES (" +
                        std::to_string(out->id) + ", 'local', 'DELETE', " +
                        quote_literal(tr.db) + ", " + quote_literal(tr.table) +
                        ", " + (rq.force ? "true" : "false") + ", " +
                        quote_literal(rq.stmt) + ", " +
                        quote_literal(delete_sql) + ", " +
                        std::to_string(out->rows) + ", " +
                        std::to_string(out->live_rows) + ", 'done', " +
                        quote_literal(requester(thd)) +
                        ", current_timestamp::TIMESTAMP)",
                    e))
          return true;
        if (out->live_rows > 0 &&
            run_sql(c,
                    "UPDATE lake.__mysql.tables SET state = 'diverged' WHERE "
                    "db = " +
                        quote_literal(tr.db) +
                        " AND tbl = " + quote_literal(tr.table),
                    e))
          return true;
        return run_sql(c, "COMMIT", e);
      },
      &lake_err);
  if (failed) {
    if (began) {
      std::string ignored;
      con->execute_cleanup(
          [](duckdb_connection c, std::string *e) {
            return run_sql(c, "ROLLBACK", e);
          },
          &ignored);
    }
    *err = lake_err;
    return true;
  }
  if (out->live_rows > 0) {
    Registry::instance().mark_diverged(tr.db, tr.table);
    DUCKDB_LOG_WARNING(
        "history request %llu deleted %llu live rows of %s.%s "
        "(force): the copy differs from InnoDB and is not offloaded until "
        "it is loaded again",
        out->id, out->live_rows, tr.db.c_str(), tr.table.c_str());
  }
  DUCKDB_LOG_INFO("history request %llu by %s: %llu rows deleted from %s.%s",
                  out->id, requester(thd).c_str(), out->rows, tr.db.c_str(),
                  tr.table.c_str());
  return false;
}

// ------------------------------------------------------ loadable functions

// Once per statement: SELECT f(...) FROM t calls the function per row; the
// request runs once and every row gets its result.
struct UdfState {
  bool done{false};
  bool failed{false};
  std::string text;
  long long number{0};
};

bool check_args(const char *name, UDF_INIT *initid, UDF_ARGS *args,
                char *message) {
  if (args->arg_count != 2) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s(statement, force): two arguments", name);
    return true;
  }
  if (args->args[0] == nullptr || args->args[1] == nullptr) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: the arguments must be constants",
             name);
    return true;
  }
  args->arg_type[0] = STRING_RESULT;
  args->arg_type[1] = INT_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;  // never evaluated at prepare time
  try {
    initid->ptr = reinterpret_cast<char *>(new UdfState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", name);
    return true;
  }
  return false;
}

void free_state(UDF_INIT *initid) {
  delete reinterpret_cast<UdfState *>(initid->ptr);
  initid->ptr = nullptr;
}

// Runs the request once; errors go to the client as ER_UDF_ERROR.
UdfState *run_once(const char *name, UDF_INIT *initid, UDF_ARGS *args,
                   bool count_only) {
  auto *st = reinterpret_cast<UdfState *>(initid->ptr);
  if (st->done) return st;
  st->done = true;
  THD *thd = current_thd;
  Request rq;
  rq.stmt.assign(args->args[0], args->lengths[0]);
  rq.force = *reinterpret_cast<long long *>(args->args[1]) != 0;
  rq.count_only = count_only;
  Outcome out;
  std::string err;
  bool failed = true;
  try {
    failed = run_request(thd, rq, &out, &err);
  } catch (const std::exception &e) {
    err = std::string("internal error: ") + e.what();
  } catch (...) {
    err = "internal error";
  }
  if (failed) {
    st->failed = true;
    if (!count_only) g_failures++;
    if (!thd->is_error()) my_error(ER_UDF_ERROR, MYF(0), name, err.c_str());
    return st;
  }
  if (count_only) {
    st->number = static_cast<long long>(out.rows);
  } else {
    g_requests++;
    g_rows += out.rows;
    st->text = "request " + std::to_string(out.id) + ": " +
               std::to_string(out.rows) + " rows deleted";
    if (out.live_rows > 0)
      st->text += " (" + std::to_string(out.live_rows) +
                  " live rows: the copy is DIVERGED until it is loaded again)";
  }
  return st;
}

bool delete_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  if (check_args("duckdb_history_delete", initid, args, message)) return true;
  initid->max_length = 512;
  return false;
}

char *delete_main(UDF_INIT *initid, UDF_ARGS *args, char *result,
                  unsigned long *length, unsigned char *is_null,
                  unsigned char *error) {
  UdfState *st = run_once("duckdb_history_delete", initid, args, false);
  if (st->failed) {
    *error = 1;
    *is_null = 1;
    return nullptr;
  }
  const size_t n = std::min<size_t>(st->text.size(), 255);
  memcpy(result, st->text.data(), n);
  *length = n;
  if (st->text.size() > 255) {
    *length = st->text.size();
    return const_cast<char *>(st->text.c_str());
  }
  return result;
}

bool count_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  return check_args("duckdb_history_count", initid, args, message);
}

long long count_main(UDF_INIT *initid, UDF_ARGS *args, unsigned char *is_null,
                     unsigned char *error) {
  UdfState *st = run_once("duckdb_history_count", initid, args, true);
  if (st->failed) {
    *error = 1;
    *is_null = 1;
    return 0;
  }
  return st->number;
}

using UdfRegistrator = my_service<SERVICE_TYPE(udf_registration)>;

struct FunctionDef {
  const char *name;
  Item_result type;
  Udf_func_any main;
  Udf_func_init init;
};

const FunctionDef kFunctions[] = {
    {"duckdb_history_delete", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(delete_main), delete_init},
    {"duckdb_history_count", INT_RESULT,
     reinterpret_cast<Udf_func_any>(count_main), count_init},
};

// ------------------------------------------- INFORMATION_SCHEMA table

enum Column {
  ID,
  MODE,
  KIND,
  TABLE_SCHEMA,
  TABLE_NAME,
  FORCE_LIVE,
  ROWS_CHANGED,
  LIVE_ROWS_CHANGED,
  STATE,
  REQUESTED_BY,
  REQUESTED_AT,
  STATEMENT
};

ST_FIELD_INFO fields[] = {
    {"ID", 21, MYSQL_TYPE_LONGLONG, 0, MY_I_S_UNSIGNED, nullptr, 0},
    {"MODE", 16, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"KIND", 16, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"TABLE_SCHEMA", NAME_CHAR_LEN, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"TABLE_NAME", NAME_CHAR_LEN, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"FORCE_LIVE", 3, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"ROWS_CHANGED", 21, MYSQL_TYPE_LONGLONG, 0, MY_I_S_UNSIGNED, nullptr, 0},
    {"LIVE_ROWS_CHANGED", 21, MYSQL_TYPE_LONGLONG, 0, MY_I_S_UNSIGNED, nullptr,
     0},
    {"STATE", 64, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"REQUESTED_BY", 288, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"REQUESTED_AT", 0, MYSQL_TYPE_DATETIME, 0, 0, nullptr, 0},
    {"STATEMENT", 65535, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {nullptr, 0, MYSQL_TYPE_NULL, 0, 0, nullptr, 0}};

struct RequestRow {
  unsigned long long id{0}, rows{0}, live_rows{0};
  std::string mode, kind, db, tbl, state, by, at, stmt;
  bool force{false};
};

int fill(THD *thd, Table_ref *tables, Item *) {
  if (!thd->security_context()->check_access(PROCESS_ACL)) return 0;
  if (!Lake::instance().is_open()) return 0;
  try {
    std::string err;
    std::unique_ptr<Lake::Connection> con = Lake::instance().connect(thd, &err);
    if (con == nullptr) return 0;
    std::vector<RequestRow> rows;
    if (con->execute(
            [&](duckdb_connection c, std::string *e) {
              duckdb_result res;
              if (duckdb_query(c,
                               "SELECT id, mode, kind, db, tbl, force_live, "
                               "rows_changed, live_rows_changed, state, "
                               "requested_by, strftime(requested_at, "
                               "'%Y-%m-%d %H:%M:%S'), stmt FROM "
                               "lake.__mysql.history_requests ORDER BY id",
                               &res) == DuckDBError) {
                const char *m = duckdb_result_error(&res);
                *e = m != nullptr ? m : "query failed";
                duckdb_destroy_result(&res);
                return true;
              }
              auto text = [&](idx_t col, idx_t r) {
                char *v = duckdb_value_varchar(&res, col, r);
                std::string s = v != nullptr ? v : "";
                duckdb_free(v);
                return s;
              };
              for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
                RequestRow row;
                row.id = duckdb_value_uint64(&res, 0, r);
                row.mode = text(1, r);
                row.kind = text(2, r);
                row.db = text(3, r);
                row.tbl = text(4, r);
                row.force = duckdb_value_boolean(&res, 5, r);
                row.rows = duckdb_value_uint64(&res, 6, r);
                row.live_rows = duckdb_value_uint64(&res, 7, r);
                row.state = text(8, r);
                row.by = text(9, r);
                row.at = text(10, r);
                row.stmt = text(11, r);
                rows.push_back(std::move(row));
              }
              duckdb_destroy_result(&res);
              return false;
            },
            &err))
      return 0;
    TABLE *table = tables->table;
    auto store = [&](Column c, const std::string &s) {
      table->field[c]->set_notnull();
      table->field[c]->store(s.data(), s.size(), system_charset_info);
    };
    auto store_n = [&](Column c, unsigned long long n) {
      table->field[c]->set_notnull();
      table->field[c]->store(static_cast<longlong>(n), true);
    };
    for (const RequestRow &r : rows) {
      store_n(ID, r.id);
      store(MODE, r.mode);
      store(KIND, r.kind);
      store(TABLE_SCHEMA, r.db);
      store(TABLE_NAME, r.tbl);
      store(FORCE_LIVE, r.force ? "YES" : "NO");
      store_n(ROWS_CHANGED, r.rows);
      store_n(LIVE_ROWS_CHANGED, r.live_rows);
      store(STATE, r.state);
      store(REQUESTED_BY, r.by);
      store(REQUESTED_AT, r.at);
      store(STATEMENT, r.stmt);
      if (schema_table_store_record(thd, table)) return 1;
    }
    return 0;
  } catch (...) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS: internal error");
    return 1;
  }
}

}  // namespace

bool history_translating() { return translation_here() != nullptr; }

bool history_translate_capture(THD *, LEX *lex, const std::string &sql,
                               const std::string &reason) {
  Translation *tr = translation_here();
  if (tr == nullptr) return false;
  tr->done = true;
  if (!reason.empty()) {
    tr->reason = reason;
    return true;
  }
  Query_expression *unit = lex->unit;
  Query_block *qb = unit->first_query_block();
  if (!unit->is_simple() || qb->first_inner_query_expression() != nullptr) {
    tr->reason = "subquery";
    return true;
  }
  if (qb->leaf_table_count != 1 || qb->leaf_tables == nullptr ||
      qb->leaf_tables->table == nullptr ||
      qb->leaf_tables->is_view_or_derived()) {
    tr->reason = "not_one_base_table";
    return true;
  }
  Item *where = qb->where_cond();
  if (where == nullptr || where->const_item()) {
    tr->reason = "constant_where";
    return true;
  }
  const TABLE *t = qb->leaf_tables->table;
  tr->db = t->s->db.str;
  tr->table = t->s->table_name.str;
  // The generator printed SELECT <1> FROM lake.db.t AS t0 WHERE <cond>: the
  // rows are the same with the copy's rowid as the select list.
  const std::string needle = " FROM lake." + quote_ident(tr->db) + "." +
                             quote_ident(tr->table) + " AS t0";
  const size_t at = sql.find(needle);
  if (at == std::string::npos || sql.find(needle, at + 1) != std::string::npos) {
    tr->reason = "unexpected_translation";
    return true;
  }
  tr->rowid_sql = "SELECT t0.rowid" + sql.substr(at);
  return true;
}

unsigned long long history_requests_done() { return g_requests.load(); }
unsigned long long history_request_rows() { return g_rows.load(); }
unsigned long long history_request_failures() { return g_failures.load(); }

bool register_history_functions(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return true;
  for (const FunctionDef &f : kFunctions) {
    if (udf->udf_register(f.name, f.type, f.main, f.init, free_state)) {
      DUCKDB_LOG_ERROR("cannot register the function %s", f.name);
      return true;
    }
  }
  return false;
}

void unregister_history_functions(SERVICE_TYPE(registry) * reg) {
  UdfRegistrator udf("udf_registration", reg);
  if (!udf.is_valid()) return;
  for (const FunctionDef &f : kFunctions) {
    int was_present = 0;
    udf->udf_unregister(f.name, &was_present);
  }
}

st_mysql_information_schema i_s_history_requests_descriptor = {
    MYSQL_INFORMATION_SCHEMA_INTERFACE_VERSION};

int i_s_history_requests_init(void *p) {
  auto *schema = static_cast<ST_SCHEMA_TABLE *>(p);
  schema->fields_info = fields;
  schema->fill_table = fill;
  return 0;
}

}  // namespace duckdb_se
