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
#include <chrono>
#include <cctype>
#include <exception>
#include <map>
#include <set>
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
#include "sql/mysqld.h"  // server_uuid, opt_bin_log, read_only
#include "sql/set_var.h"  // sql_mode_string_representation
#include "sql/sql_class.h"
#include "sql/sql_lex.h"
#include "sql/sql_locale.h"  // MY_LOCALE
#include "sql/sql_show.h"    // schema_table_store_record
#include "sql/table.h"
#include "sql/tztime.h"  // Time_zone
#include "storage/duckdb/duckdb_applier.h"    // write_applied_position
#include "storage/duckdb/duckdb_collation.h"  // needs_weight, kWeightPrefix
#include "storage/duckdb/duckdb_lake.h"
#include "storage/duckdb/duckdb_log.h"
#include "storage/duckdb/duckdb_progress.h"  // wait_for_applier
#include "storage/duckdb/duckdb_registry.h"
#include "storage/duckdb/duckdb_session.h"
#include "storage/duckdb/duckdb_types.h"  // quote_ident, quote_literal

namespace duckdb_se {

const char kHistoryAdminPrivilege[] = "DUCKDB_HISTORY_ADMIN";
const char kRequestsDb[] = "__duckdb";
const char kRequestsTable[] = "history_requests";

const char *history_requests_create_sql() {
  return "CREATE TABLE IF NOT EXISTS lake.__mysql.history_requests ("
         "id UBIGINT NOT NULL, mode VARCHAR NOT NULL, kind VARCHAR NOT NULL, "
         "db VARCHAR NOT NULL, tbl VARCHAR NOT NULL, force_live BOOLEAN NOT "
         "NULL, stmt VARCHAR NOT NULL, duckdb_sql VARCHAR NOT NULL, "
         "rows_changed UBIGINT NOT NULL, live_rows_changed UBIGINT NOT NULL, "
         "state VARCHAR NOT NULL, requested_by VARCHAR NOT NULL, "
         "requested_at TIMESTAMP NOT NULL, undo VARCHAR, undo_until "
         "TIMESTAMP, gtid VARCHAR, source_key VARCHAR)";
}

const char *const *history_requests_migration_sql() {
  // Undo (DWL#8 phase 3, 2026-11-29).
  static const char *const statements[] = {
      "ALTER TABLE lake.__mysql.history_requests ADD COLUMN IF NOT EXISTS "
      "undo VARCHAR",
      "ALTER TABLE lake.__mysql.history_requests ADD COLUMN IF NOT EXISTS "
      "undo_until TIMESTAMP",
      // Replicated mode (DWL#8 phase 4).
      "ALTER TABLE lake.__mysql.history_requests ADD COLUMN IF NOT EXISTS "
      "gtid VARCHAR",
      "ALTER TABLE lake.__mysql.history_requests ADD COLUMN IF NOT EXISTS "
      "source_key VARCHAR",
      nullptr};
  return statements;
}

namespace {

std::atomic<unsigned long long> g_requests{0};
std::atomic<unsigned long long> g_rows{0};
std::atomic<unsigned long long> g_failures{0};
std::atomic<unsigned long long> g_rows_final{0};
// Last expiry pass (steady clock, seconds); 0: none yet.
std::atomic<long long> g_last_expiry{0};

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
  bool update{false};  // UPDATE (else DELETE)
  std::string db;      // as written (empty: the session's database)
  std::string table;   // as written
  // UPDATE: (column, value expression text), in order.
  std::vector<std::pair<std::string, std::string>> sets;
  std::string where;  // the condition text after WHERE
};

//   DELETE FROM [db.]table WHERE <condition>
//   UPDATE [db.]table SET col = <value> [, col = <value>]... WHERE <condition>
// and nothing else.
bool parse_statement(const std::string &stmt, Parsed *p, std::string *err) {
  Lexer lex(stmt);
  Token t;
  auto next = [&]() { return lex.next(&t, err); };
  if (!next()) return true;
  if (word_is(t, "UPDATE")) {
    p->update = true;
  } else if (!word_is(t, "DELETE")) {
    *err = "the statement must be a DELETE or an UPDATE";
    return true;
  }
  if (!next()) return true;
  if (word_is(t, "LOW_PRIORITY") || word_is(t, "QUICK") ||
      word_is(t, "IGNORE")) {
    *err = "modifiers (LOW_PRIORITY, QUICK, IGNORE) are not accepted";
    return true;
  }
  if (!p->update) {
    if (!word_is(t, "FROM")) {
      *err = "only DELETE FROM [db.]table WHERE ... is accepted";
      return true;
    }
    if (!next()) return true;
  }
  auto ident = [&](std::string *out, const char *what) {
    if (t.kind != Token::WORD && t.kind != Token::QUOTED_IDENT) {
      *err = std::string(what) + " is expected";
      return true;
    }
    *out = t.text;
    return false;
  };
  std::string first;
  if (ident(&first, "a table name") || !next()) return true;
  if (t.kind == Token::PUNCT && t.text == ".") {
    if (!next() || ident(&p->table, "a table name") || !next()) return true;
    p->db = first;
  } else {
    p->table = first;
  }
  auto no_where = [&]() {
    *err = "the statement has no WHERE clause: a statement without WHERE is "
           "never executed";
    return true;
  };
  auto one_table = [&]() {
    *err = "only one table, without alias, USING, JOIN or PARTITION, is "
           "accepted";
    return true;
  };
  if (p->update) {
    if (!word_is(t, "SET")) return one_table();
    // col = <value>, ... up to WHERE at depth 0.
    for (;;) {
      if (!next()) return true;
      std::string col;
      if (ident(&col, "a column name") || !next()) return true;
      if (t.kind == Token::PUNCT && t.text == ".") {
        *err = "SET columns are named without table or database";
        return true;
      }
      if (!(t.kind == Token::PUNCT && t.text == "=")) {
        *err = "SET col = value is expected";
        return true;
      }
      size_t begin = t.end, end = t.end;
      int depth = 0;
      bool more = false;
      for (;;) {
        if (!next()) return true;
        if (t.kind == Token::END ||
            (t.kind == Token::PUNCT && t.text == ";"))
          return no_where();
        if (t.kind == Token::PUNCT && t.text == "(") depth++;
        if (t.kind == Token::PUNCT && t.text == ")") depth--;
        if (depth == 0 && t.kind == Token::PUNCT && t.text == ",") {
          more = true;
          break;
        }
        if (depth == 0 && word_is(t, "WHERE")) break;
        if (word_is(t, "SELECT")) {
          *err = "subqueries are not accepted";
          return true;
        }
        end = t.end;
      }
      const std::string value = stmt.substr(begin, end - begin);
      if (value.find_first_not_of(" \t\r\n") == std::string::npos) {
        *err = "SET " + col + " has no value";
        return true;
      }
      for (const auto &s : p->sets)
        if (native_strcasecmp(s.first.c_str(), col.c_str()) == 0) {
          *err = "column " + col + " is set twice";
          return true;
        }
      p->sets.emplace_back(col, value);
      if (!more) break;
    }
  } else {
    if (t.kind == Token::END || (t.kind == Token::PUNCT && t.text == ";"))
      return no_where();
    if (!word_is(t, "WHERE")) return one_table();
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
  if (p->where.find_first_not_of(" \t\r\n") == std::string::npos)
    return no_where();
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
  // In: the SET columns of an UPDATE, in the order of the select list.
  std::vector<std::string> set_columns;
  // Out:
  bool done{false};
  std::string reason;  // refused by the translator, or by the capture
  std::string db, table;
  std::string rowid_sql;  // SELECT t0.rowid FROM lake.db.t AS t0 WHERE ...
  // UPDATE: the copy's columns to set (values, weights, ENUM / SET indexes)
  // and one row with their values, stored as a load stores them.
  std::vector<std::string> copy_columns;
  std::vector<std::string> copy_names;  // the same, not quoted
  duckdb_data_chunk values{nullptr};
  ~Translation() {
    if (values != nullptr) duckdb_destroy_data_chunk(&values);
  }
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
  // UPDATE: the SET values are the select list, so MySQL resolves them and
  // the capture stores them in the table's own fields.
  std::string list = "1";
  if (p.update) {
    list.clear();
    for (const auto &s : p.sets) {
      if (!list.empty()) list += ", ";
      list += "(" + s.second + ")";
      out->set_columns.push_back(s.first);
    }
  }
  const std::string query = "SELECT " + list + " FROM " + mysql_ident(db) +
                            "." + mysql_ident(p.table) + " WHERE " + p.where;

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
    *err = out->reason.find(' ') != std::string::npos
               ? out->reason
               : "the statement cannot be translated exactly (" +
                     out->reason + ")";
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

// Which statement a function takes.
enum class Takes { DELETE_ONLY, UPDATE_ONLY, EITHER };

struct Request {
  std::string stmt;
  bool force{false};
  bool count_only{false};
  bool replicate{false};
  Takes takes{Takes::DELETE_ONLY};
};

struct Outcome {
  unsigned long long id{0};
  unsigned long long rows{0};
  unsigned long long live_rows{0};
  unsigned long long marked{0};  // archived rows marked (undoable delete)
  bool update{false};
  bool replicated{false};
  bool pending{false};    // replicated, not applied here within the timeout
  std::string key;        // replicated: the request key
  std::string undo;      // "table", "skipped (session)", "none", ...
  unsigned undo_days{0};  // the window opened, 0 if none
};

// An update's before-image (DWL#8 undo).
std::string undo_table(unsigned long long id) {
  return "lake.__mysql." + quote_ident("undo_" + std::to_string(id));
}

// Registry lists are \x1f separated.
std::vector<std::string> split_names(const std::string &list) {
  std::vector<std::string> out;
  std::string cur;
  for (char ch : list) {
    if (ch == '\x1f') {
      if (!cur.empty()) out.push_back(cur);
      cur.clear();
    } else {
      cur += ch;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

// What a history request changes, the same on every server: translated
// where it is called (with the caller's settings and privileges), applied
// there (local mode) or by every server's binlog applier (replicated mode).
struct ChangeSpec {
  bool update{false};
  std::string db, tbl;
  std::string rowid_sql;  // SELECT t0.rowid FROM lake.db.t AS t0 WHERE ...
  std::string sets;       // UPDATE: "c" = <literal>, ...
  std::string columns;    // UPDATE: the copy columns set, quoted, comma list
  bool force{false};
  bool undo_wanted{true};  // the calling session's duckdb_history_undo
  std::string stmt, requested_by;
  std::string mode{"local"};
  std::string gtid, source_key;
};

bool changed_rows(duckdb_connection c, const std::string &sql,
                  unsigned long long *n, std::string *err) {
  duckdb_result res;
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "the change failed";
    duckdb_destroy_result(&res);
    return true;
  }
  *n = duckdb_rows_changed(&res);
  duckdb_destroy_result(&res);
  return false;
}

std::string sql_or_null(const std::string &v) {
  return v.empty() ? std::string("NULL") : quote_literal(v);
}

// Records a request in the log. change_sql empty: not applied (state says
// why).
bool record_request(duckdb_connection c, const ChangeSpec &spec,
                    const Outcome &out, const std::string &change_sql,
                    const std::string &state, const std::string &undo_until,
                    std::string *err) {
  return run_sql(
      c,
      "INSERT INTO lake.__mysql.history_requests (id, mode, kind, db, tbl, "
      "force_live, stmt, duckdb_sql, rows_changed, live_rows_changed, state, "
      "requested_by, requested_at, undo, undo_until, gtid, source_key) "
      "VALUES (" +
          std::to_string(out.id) + ", " + quote_literal(spec.mode) + ", " +
          (spec.update ? "'UPDATE', " : "'DELETE', ") +
          quote_literal(spec.db) + ", " + quote_literal(spec.tbl) + ", " +
          (spec.force ? "true" : "false") + ", " + quote_literal(spec.stmt) +
          ", " + quote_literal(change_sql) + ", " + std::to_string(out.rows) +
          ", " + std::to_string(out.live_rows) + ", " + quote_literal(state) +
          ", " + quote_literal(spec.requested_by) +
          ", current_timestamp::TIMESTAMP, " + sql_or_null(out.undo) + ", " +
          (undo_until.empty() ? std::string("NULL") : undo_until) + ", " +
          sql_or_null(spec.gtid) + ", " + sql_or_null(spec.source_key) + ")",
      err);
}

bool next_request_id(duckdb_connection c, unsigned long long *id,
                     std::string *err) {
  return query_count(c,
                     "SELECT coalesce(max(id), 0) + 1 FROM "
                     "lake.__mysql.history_requests",
                     id, err);
}

// Applies spec inside the caller's open DuckDB transaction (the caller holds
// apply_mutex) and records it in the request log. What this server's copy
// does not allow goes to *refusal, nothing changed; DuckDB errors to *err.
bool apply_change(duckdb_connection c, const ChangeSpec &spec, Outcome *out,
                  std::string *refusal, std::string *err) {
  TableState state;
  if (!Registry::instance().snapshot(spec.db, spec.tbl, &state) ||
      !state.usable()) {
    *refusal = spec.db + "." + spec.tbl + " has no loaded DuckDB copy";
    return false;
  }
  if (!spec.force && !state.retain_history) {
    *refusal = spec.db + "." + spec.tbl +
               " does not keep history: with force FALSE there is nothing "
               "to change";
    return false;
  }
  out->update = spec.update;
  const std::string lake =
      "lake." + quote_ident(spec.db) + "." + quote_ident(spec.tbl);
  // Rows already marked by a pending undoable delete are gone for requests
  // too (the translation leaves that filter to the server applying it).
  const std::string unmarked =
      state.has_marks ? " AND \"__deleted_by\" IS NULL" : "";
  const std::string rows_of =
      " WHERE rowid IN (" + spec.rowid_sql + ")" + unmarked;
  const std::string archived_only =
      state.retain_history ? " AND \"__archived_at\" IS NOT NULL" : "";
  const std::string live_only =
      state.retain_history ? " AND \"__archived_at\" IS NULL" : "";
  // Undo (DWL#8): only on a table with "history_undo_days", only for
  // archived rows, unless the calling session switched it off.
  const bool table_undo = state.undo_days > 0 && state.retain_history;
  const bool undo = table_undo && spec.undo_wanted;
  out->undo = undo ? "table" : table_undo ? "skipped (session)" : "none";
  const unsigned days = std::min(state.undo_days, history_undo_max_days());
  std::string key_columns;
  for (const std::string &k : split_names(state.pk_columns))
    key_columns += (key_columns.empty() ? "" : ", ") + quote_ident(k);
  if (undo && spec.update && key_columns.empty()) {
    *refusal = spec.db + "." + spec.tbl +
               " has no primary key recorded in its copy: undo of an UPDATE "
               "is not possible; load it again";
    return false;
  }
  if (next_request_id(c, &out->id, err)) return true;
  const std::string id = std::to_string(out->id);
  if (spec.force &&
      query_count(c, "SELECT count(*) FROM " + lake + rows_of + live_only,
                  &out->live_rows, err))
    return true;
  std::string change_sql;
  if (spec.update) {
    // Undo: the row key and the old values of the changed columns of the
    // archived rows (live rows are never undoable).
    if (undo &&
        run_sql(c,
                "CREATE TABLE " + undo_table(out->id) + " AS SELECT " +
                    key_columns + ", \"__archived_at\", " + spec.columns +
                    " FROM " + lake + rows_of + archived_only,
                err))
      return true;
    change_sql = "UPDATE " + lake + " AS tgt SET " + spec.sets +
                 " WHERE tgt.rowid IN (" + spec.rowid_sql + ")" +
                 (state.has_marks ? " AND tgt.\"__deleted_by\" IS NULL" : "") +
                 (spec.force || !state.retain_history
                      ? ""
                      : " AND tgt.\"__archived_at\" IS NOT NULL");
    if (changed_rows(c, change_sql, &out->rows, err)) return true;
  } else if (undo) {
    // Undoable delete: archived rows are marked, not deleted; live rows
    // (force) are deleted at once.
    unsigned long long marked = 0, live = 0;
    change_sql = "UPDATE " + lake + " SET \"__deleted_by\" = " + id + rows_of +
                 archived_only;
    if (changed_rows(c, change_sql, &marked, err)) return true;
    if (spec.force) {
      const std::string live_sql = "DELETE FROM " + lake + rows_of + live_only;
      if (changed_rows(c, live_sql, &live, err)) return true;
      change_sql += "; " + live_sql;
    }
    out->rows = marked + live;
    out->marked = marked;
  } else {
    change_sql =
        "DELETE FROM " + lake + rows_of + (spec.force ? "" : archived_only);
    if (changed_rows(c, change_sql, &out->rows, err)) return true;
  }
  const bool window = undo && (spec.update || out->marked > 0);
  // Undo on, but only live rows changed (force): nothing to undo.
  if (undo && !window) out->undo = "none (live rows)";
  if (record_request(c, spec, *out, change_sql, "done",
                     window ? "current_timestamp::TIMESTAMP + INTERVAL " +
                                  std::to_string(days) + " DAY"
                            : std::string(),
                     err))
    return true;
  if (out->live_rows > 0 &&
      run_sql(c,
              "UPDATE lake.__mysql.tables SET state = 'diverged' WHERE db = " +
                  quote_literal(spec.db) +
                  " AND tbl = " + quote_literal(spec.tbl),
              err))
    return true;
  if (window) out->undo_days = days;
  return false;
}

// After the commit of apply_change(): the registry, the counters' log.
void after_change(const ChangeSpec &spec, const Outcome &out) {
  if (out.marked > 0) Registry::instance().set_marks(spec.db, spec.tbl, true);
  if (out.live_rows > 0) {
    Registry::instance().mark_diverged(spec.db, spec.tbl);
    DUCKDB_LOG_WARNING(
        "history request %llu %s %llu live rows of %s.%s "
        "(force): the copy differs from InnoDB and is not offloaded until "
        "it is loaded again",
        out.id, spec.update ? "updated" : "deleted", out.live_rows,
        spec.db.c_str(), spec.tbl.c_str());
  }
  if (out.undo == "skipped (session)")
    DUCKDB_LOG_WARNING(
        "history request on %s.%s by %s without undo: the session had "
        "duckdb_history_undo = OFF (request %llu)",
        spec.db.c_str(), spec.tbl.c_str(), spec.requested_by.c_str(), out.id);
  DUCKDB_LOG_INFO(
      "history request %llu (%s) by %s: %llu rows %s in %s.%s (undo: %s)",
      out.id, spec.mode.c_str(), spec.requested_by.c_str(), out.rows,
      spec.update ? "updated" : "deleted", spec.db.c_str(), spec.tbl.c_str(),
      out.undo.c_str());
}

// UPDATE values as DuckDB literals (DWL#8): the chunk the capture filled is
// appended to a temporary table and each value printed as SQL that gives it
// back exactly (BLOB in hex, the others cast from their text), so the same
// statement runs on any server.
bool literal_sets(duckdb_connection c, const Translation &tr,
                  std::string *sets, std::string *columns, std::string *err) {
  const std::string lake =
      "lake." + quote_ident(tr.db) + "." + quote_ident(tr.table);
  std::string cols;
  for (const std::string &q : tr.copy_columns)
    cols += (cols.empty() ? "" : ", ") + q;
  if (run_sql(c,
              "CREATE OR REPLACE TEMP TABLE __duckdb_history_values AS "
              "SELECT " +
                  cols + " FROM " + lake + " LIMIT 0",
              err))
    return true;
  duckdb_appender app = nullptr;
  if (duckdb_appender_create_ext(c, "temp", "main", "__duckdb_history_values",
                                 &app) == DuckDBError) {
    const char *m = duckdb_appender_error(app);
    *err = m != nullptr ? m : "cannot append the new values";
    duckdb_appender_destroy(&app);
    return true;
  }
  const bool append_failed =
      duckdb_append_data_chunk(app, tr.values) == DuckDBError ||
      duckdb_appender_close(app) == DuckDBError;
  if (append_failed) {
    const char *m = duckdb_appender_error(app);
    *err = m != nullptr ? m : "cannot append the new values";
  }
  duckdb_appender_destroy(&app);
  if (append_failed) return true;
  // The types of the copy's columns, as DuckDB names them.
  std::map<std::string, std::string> type_of;
  {
    duckdb_result res;
    const std::string q =
        "SELECT column_name, data_type FROM duckdb_columns() WHERE "
        "database_name = 'lake' AND schema_name = " +
        quote_literal(tr.db) + " AND table_name = " + quote_literal(tr.table);
    if (duckdb_query(c, q.c_str(), &res) == DuckDBError) {
      const char *m = duckdb_result_error(&res);
      *err = m != nullptr ? m : "cannot read the column types";
      duckdb_destroy_result(&res);
      return true;
    }
    for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
      char *n = duckdb_value_varchar(&res, 0, r);
      char *t = duckdb_value_varchar(&res, 1, r);
      type_of[n != nullptr ? n : ""] = t != nullptr ? t : "";
      duckdb_free(n);
      duckdb_free(t);
    }
    duckdb_destroy_result(&res);
  }
  std::string select;
  for (size_t i = 0; i < tr.copy_names.size(); i++) {
    const std::string &type = type_of[tr.copy_names[i]];
    if (type.empty()) {
      *err = "cannot find the type of " + tr.copy_names[i];
      return true;
    }
    const std::string v = "v." + tr.copy_columns[i];
    // SQL text that gives the value back: from_hex('..') for BLOB,
    // CAST('<text>' AS <type>) for the others (quotes doubled).
    const std::string lit =
        type == "BLOB"
            ? "concat('from_hex(', chr(39), hex(" + v + "), chr(39), ')')"
            : "concat('CAST(', chr(39), replace(CAST(" + v +
                  " AS VARCHAR), chr(39), chr(39) || chr(39)), chr(39), ' AS " +
                  type + ")')";
    select += (select.empty() ? "" : ", ") +
              ("CASE WHEN " + v + " IS NULL THEN 'NULL' ELSE " + lit + " END");
  }
  duckdb_result res;
  const std::string q =
      "SELECT " + select + " FROM __duckdb_history_values AS v";
  if (duckdb_query(c, q.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "cannot print the new values";
    duckdb_destroy_result(&res);
    return true;
  }
  sets->clear();
  for (size_t i = 0; i < tr.copy_columns.size(); i++) {
    char *lit = duckdb_value_varchar(&res, i, 0);
    *sets += (sets->empty() ? "" : ", ") + tr.copy_columns[i] + " = " +
             (lit != nullptr ? lit : "NULL");
    duckdb_free(lit);
  }
  duckdb_destroy_result(&res);
  *columns = cols;
  std::string ignored;
  run_sql(c, "DROP TABLE IF EXISTS temp.main.__duckdb_history_values",
          &ignored);
  return false;
}

// A MySQL string literal that survives any sql_mode and charset: hex with
// an introducer.
std::string mysql_hex_string(const std::string &v) {
  static const char digits[] = "0123456789ABCDEF";
  if (v.empty()) return "''";
  std::string out = "_utf8mb4 0x";
  for (unsigned char ch : v) {
    out += digits[ch >> 4];
    out += digits[ch & 15];
  }
  return out;
}

std::atomic<unsigned long long> g_request_seq{0};

// Replicated mode: the request row goes to __duckdb.history_requests through
// a plugin session with the binary log on (its own transaction and GTID), on
// a thread of its own; every server's applier, this one included, applies
// it in binary log order.
bool write_replicated(const ChangeSpec &spec, std::string *err) {
  const std::string table =
      std::string("`") + kRequestsDb + "`.`" + kRequestsTable + "`";
  const std::vector<std::string> stmts = {
      std::string("CREATE DATABASE IF NOT EXISTS `") + kRequestsDb + "`",
      "CREATE TABLE IF NOT EXISTS " + table +
          " (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, request_key "
          "VARCHAR(128) NOT NULL, kind VARCHAR(8) NOT NULL, db VARCHAR(64) "
          "NOT NULL, tbl VARCHAR(64) NOT NULL, force_live TINYINT NOT NULL, "
          "with_undo TINYINT NOT NULL, rowid_sql LONGTEXT NOT NULL, sets_sql "
          "LONGTEXT NOT NULL, columns_sql LONGTEXT NOT NULL, stmt LONGTEXT "
          "NOT NULL, requested_by VARCHAR(288) NOT NULL, requested_at "
          "TIMESTAMP(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)) ENGINE = "
          "InnoDB DEFAULT CHARSET = utf8mb4",
      "INSERT INTO " + table +
          " (request_key, kind, db, tbl, force_live, with_undo, rowid_sql, "
          "sets_sql, columns_sql, stmt, requested_by) VALUES (" +
          mysql_hex_string(spec.source_key) + ", " +
          mysql_hex_string(spec.update ? "UPDATE" : "DELETE") + ", " +
          mysql_hex_string(spec.db) + ", " + mysql_hex_string(spec.tbl) +
          ", " + (spec.force ? "1" : "0") + ", " +
          (spec.undo_wanted ? "1" : "0") + ", " +
          mysql_hex_string(spec.rowid_sql) + ", " +
          mysql_hex_string(spec.sets) + ", " + mysql_hex_string(spec.columns) +
          ", " + mysql_hex_string(spec.stmt) + ", " +
          mysql_hex_string(spec.requested_by) + ")"};
  std::string session_err;
  bool attach_failed = false, failed = false;
  std::thread worker([&] {
    attach_failed = session_thread_attach();
    if (!attach_failed) {
      unsigned sql_errno = 0;
      failed = run_internal_statements(stmts, &session_err, &sql_errno, true);
    }
    session_thread_end(!attach_failed);
  });
  worker.join();
  if (attach_failed) {
    *err = "cannot start the session that writes the request";
    return true;
  }
  if (failed) {
    *err = "cannot write the replicated request: " + session_err;
    return true;
  }
  return false;
}

// Replicated mode, after the write: this server's applier applied it too;
// what happened here.
bool read_replicated_outcome(duckdb_connection c, const std::string &key,
                             Outcome *out, std::string *state,
                             std::string *err) {
  duckdb_result res;
  const std::string q =
      "SELECT id, rows_changed, live_rows_changed, state, coalesce(undo, "
      "''), coalesce(datediff('day', requested_at, undo_until), 0) FROM "
      "lake.__mysql.history_requests WHERE source_key = " +
      quote_literal(key);
  if (duckdb_query(c, q.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "cannot read the request";
    duckdb_destroy_result(&res);
    return true;
  }
  if (duckdb_row_count(&res) == 0) {
    duckdb_destroy_result(&res);
    *err = "the replicated request is in the binary log but not applied "
           "here yet";
    return true;
  }
  out->id = duckdb_value_uint64(&res, 0, 0);
  out->rows = duckdb_value_uint64(&res, 1, 0);
  out->live_rows = duckdb_value_uint64(&res, 2, 0);
  char *st = duckdb_value_varchar(&res, 3, 0);
  *state = st != nullptr ? st : "";
  duckdb_free(st);
  char *u = duckdb_value_varchar(&res, 4, 0);
  out->undo = u != nullptr ? u : "";
  duckdb_free(u);
  out->undo_days = static_cast<unsigned>(duckdb_value_int64(&res, 5, 0));
  duckdb_destroy_result(&res);
  return false;
}

// Waits until the applier reached the binary log end, at most
// duckdb_history_request_wait_timeout. true on error; *timed_out tells a
// timeout from the other errors.
bool wait_binlog_end(THD *thd, const char *what, bool *timed_out,
                     std::string *err) {
  *timed_out = false;
  BinlogPos end;
  if (binlog_end(&end)) {
    *err = "cannot read the binary log position";
    return true;
  }
  const unsigned long seconds = history_request_wait_seconds(thd);
  const WaitResult w = wait_for_applier(
      thd, end, static_cast<unsigned long long>(seconds) * 1000, what,
      nullptr, nullptr, nullptr);
  if (w == WaitResult::KILLED) {
    *err = "interrupted while waiting for the binlog applier";
    return true;
  }
  if (w == WaitResult::TIMEOUT) {
    *timed_out = true;
    *err = "the binlog applier did not reach the binary log end within "
           "duckdb_history_request_wait_timeout (" +
           std::to_string(seconds) + " s)";
    return true;
  }
  if (w != WaitResult::APPLIED) {
    *err = "the binlog applier is not running";
    return true;
  }
  return false;
}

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
  if (rq.replicate) {
    // The request must reach the binary log: written on a server that
    // accepts writes, by a session that logs. (A replica receives the
    // requests of its source.)
    if (!opt_bin_log) {
      *err = "replicated mode needs the binary log (log_bin)";
      return true;
    }
    if ((thd->variables.option_bits & OPTION_BIN_LOG) == 0) {
      *err = "replicated mode with sql_log_bin = 0: the request would not "
             "reach the other servers";
      return true;
    }
    if (read_only || super_read_only) {
      *err = "replicated mode on a read-only server: run it on the source";
      return true;
    }
  }
  Parsed p;
  if (parse_statement(rq.stmt, &p, err)) return true;
  if (rq.takes == Takes::DELETE_ONLY && p.update) {
    *err = "the statement must be a DELETE (duckdb_history_update takes an "
           "UPDATE)";
    return true;
  }
  if (rq.takes == Takes::UPDATE_ONLY && !p.update) {
    *err = "the statement must be an UPDATE (duckdb_history_delete takes a "
           "DELETE)";
    return true;
  }
  out->update = p.update;
  Translation tr;
  if (translate(thd, p, &tr, err)) return true;

  // The table privilege the statement itself would need, on the table the
  // server resolved.
  Table_ref tl(tr.db.c_str(), tr.db.size(), tr.table.c_str(), tr.table.size(),
               tr.table.c_str(), TL_READ);
  const Access_bitmask need = rq.count_only ? SELECT_ACL
                              : p.update    ? UPDATE_ACL
                                            : DELETE_ACL;
  if (check_table_access(thd, need, &tl, false, 1, true)) {
    *err = std::string(rq.count_only ? "SELECT"
                       : p.update    ? "UPDATE"
                                     : "DELETE") +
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
  // statement sees the rows the copy will have. (A replicated request is
  // applied in binary log order anyway; the count and local mode wait.)
  if (!rq.replicate) {
    bool timed_out = false;
    if (wait_binlog_end(thd, "the binary log end", &timed_out, err)) {
      if (timed_out) *err += ": nothing changed, try again";
      return true;
    }
  }

  std::string lake_err;
  std::unique_ptr<Lake::Connection> con =
      Lake::instance().connect(thd, &lake_err);
  if (con == nullptr) {
    *err = lake_err;
    return true;
  }
  if (rq.count_only) {
    const std::string lake =
        "lake." + quote_ident(tr.db) + "." + quote_ident(tr.table);
    const std::string target =
        " WHERE rowid IN (" + tr.rowid_sql + ")" +
        (state.has_marks ? " AND \"__deleted_by\" IS NULL" : "") +
        (rq.force || !state.retain_history
             ? ""
             : " AND \"__archived_at\" IS NOT NULL");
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

  ChangeSpec spec;
  spec.update = p.update;
  spec.db = tr.db;
  spec.tbl = tr.table;
  spec.rowid_sql = tr.rowid_sql;
  spec.force = rq.force;
  spec.undo_wanted = history_undo_enabled(thd);
  spec.stmt = rq.stmt;
  spec.requested_by = requester(thd);
  if (p.update &&
      con->execute(
          [&](duckdb_connection c, std::string *e) {
            return literal_sets(c, tr, &spec.sets, &spec.columns, e);
          },
          &lake_err)) {
    *err = lake_err;
    return true;
  }

  if (rq.replicate) {
    spec.mode = "replicated";
    spec.source_key =
        std::string(server_uuid) + ":" +
        std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count()) +
        ":" + std::to_string(++g_request_seq);
    if (write_replicated(spec, err)) return true;
    out->replicated = true;  // in the binary log: the appliers count it
    // This server applies it too, through its applier: wait for it, then
    // read what happened here.
    out->key = spec.source_key;
    bool timed_out = false;
    if (wait_binlog_end(thd, "the replicated history request", &timed_out,
                        err)) {
      if (timed_out) {
        // Not a failure: the request is in the binary log and every server
        // applies it when its applier gets there.
        out->pending = true;
        err->clear();
        return false;
      }
      *err += " (the request is in the binary log: every server applies it "
              "when its applier runs)";
      return true;
    }
    std::string state_text;
    if (con->execute(
            [&](duckdb_connection c, std::string *e) {
              return read_replicated_outcome(c, spec.source_key, out,
                                             &state_text, e);
            },
            &lake_err)) {
      *err = lake_err;
      return true;
    }
    if (state_text != "done") {
      *err = "the replicated request was not applied on this server (" +
             state_text + "); the other servers apply it with their copy";
      return true;
    }
    return false;
  }

  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  std::string refusal;
  bool began = false;
  const bool failed = con->execute(
      [&](duckdb_connection c, std::string *e) {
        if (run_sql(c, "BEGIN TRANSACTION", e)) return true;
        began = true;
        if (apply_change(c, spec, out, &refusal, e)) return true;
        if (!refusal.empty()) {
          began = false;
          return run_sql(c, "ROLLBACK", e);
        }
        if (run_sql(c, "COMMIT", e)) return true;
        began = false;
        return false;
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
  if (!refusal.empty()) {
    *err = refusal;
    return true;
  }
  after_change(spec, *out);
  return false;
}

}  // namespace

// A replicated request, applied by this server's binlog applier (which holds
// apply_mutex) with its position, in one DuckDB transaction.
bool history_apply_replicated(duckdb_connection c, const ReplicatedRequest &rq,
                              const BinlogPos &pos, const std::string &gtid,
                              std::string *err) {
  ChangeSpec spec;
  spec.update = rq.update;
  spec.db = rq.db;
  spec.tbl = rq.tbl;
  spec.rowid_sql = rq.rowid_sql;
  spec.sets = rq.sets;
  spec.columns = rq.columns;
  spec.force = rq.force;
  spec.undo_wanted = rq.undo_wanted;
  spec.stmt = rq.stmt;
  spec.requested_by = rq.requested_by;
  spec.mode = "replicated";
  spec.gtid = gtid;
  spec.source_key = rq.key;
  Outcome out;
  std::string refusal, change_err;
  // A copy loaded after the request was made from InnoDB later: like the
  // row changes before its load position, the request is not for it.
  TableState state;
  if (Registry::instance().snapshot(rq.db, rq.tbl, &state) &&
      !state.load_position.empty() && !(state.load_position < pos))
    refusal = "the copy was loaded after the request";
  if (run_sql(c, "BEGIN TRANSACTION", err)) return true;
  bool failed = refusal.empty() &&
                apply_change(c, spec, &out, &refusal, &change_err);
  if (failed || !refusal.empty()) {
    // Not applied here: recorded, so the source's caller (when this is the
    // source) and the administrator see why; the applier goes on.
    std::string ignored;
    run_sql(c, "ROLLBACK", &ignored);
    const std::string why = failed ? change_err : refusal;
    if (run_sql(c, "BEGIN TRANSACTION", err)) return true;
    Outcome none;
    none.undo.clear();
    if (next_request_id(c, &none.id, err) ||
        record_request(c, spec, none, "", "failed: " + why, "", err)) {
      run_sql(c, "ROLLBACK", &ignored);
      return true;
    }
    if (write_applied_position(c, pos, gtid, err)) {
      run_sql(c, "ROLLBACK", &ignored);
      return true;
    }
    if (run_sql(c, "COMMIT", err)) return true;
    g_failures++;
    DUCKDB_LOG_WARNING("replicated history request %s (%s.%s) not applied "
                       "here: %s",
                       rq.key.c_str(), rq.db.c_str(), rq.tbl.c_str(),
                       why.c_str());
    return false;
  }
  std::string ignored;
  if (write_applied_position(c, pos, gtid, err)) {
    run_sql(c, "ROLLBACK", &ignored);
    return true;
  }
  if (run_sql(c, "COMMIT", err)) {
    run_sql(c, "ROLLBACK", &ignored);
    return true;
  }
  g_requests++;
  g_rows += out.rows;
  after_change(spec, out);
  return false;
}

namespace {

// ------------------------------------------------------- end of an undo

struct PendingRequest {
  unsigned long long id{0};
  std::string kind, db, tbl;
};

bool pending_requests(duckdb_connection c, const std::string &where,
                      std::vector<PendingRequest> *out, std::string *err) {
  duckdb_result res;
  const std::string sql =
      "SELECT id, kind, db, tbl FROM lake.__mysql.history_requests WHERE "
      "state = 'done' AND undo_until IS NOT NULL" +
      where + " ORDER BY id DESC";
  if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "cannot read the history requests";
    duckdb_destroy_result(&res);
    return true;
  }
  for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
    PendingRequest p;
    p.id = duckdb_value_uint64(&res, 0, r);
    char *v = duckdb_value_varchar(&res, 1, r);
    p.kind = v != nullptr ? v : "";
    duckdb_free(v);
    v = duckdb_value_varchar(&res, 2, r);
    p.db = v != nullptr ? v : "";
    duckdb_free(v);
    v = duckdb_value_varchar(&res, 3, r);
    p.tbl = v != nullptr ? v : "";
    duckdb_free(v);
    out->push_back(std::move(p));
  }
  duckdb_destroy_result(&res);
  return false;
}

bool lake_table_exists(duckdb_connection c, const std::string &db,
                       const std::string &tbl, bool *exists,
                       std::string *err) {
  unsigned long long n = 0;
  if (query_count(c,
                  "SELECT count(*) FROM duckdb_tables() WHERE database_name = "
                  "'lake' AND schema_name = " +
                      quote_literal(db) + " AND table_name = " +
                      quote_literal(tbl),
                  &n, err))
    return true;
  *exists = n > 0;
  return false;
}

// Whether the table still has rows marked by a pending undoable delete.
bool still_marked(duckdb_connection c, const std::string &db,
                  const std::string &tbl, bool *marked, std::string *err) {
  unsigned long long n = 0;
  if (query_count(c,
                  "SELECT count(*) FROM lake.__mysql.history_requests WHERE "
                  "state = 'done' AND undo_until IS NOT NULL AND kind = "
                  "'DELETE' AND db = " +
                      quote_literal(db) + " AND tbl = " + quote_literal(tbl),
                  &n, err))
    return true;
  *marked = n > 0;
  return false;
}

// Makes one request final in its own DuckDB transaction (caller holds
// apply_mutex): its marked rows deleted or its before-image dropped.
bool finalize_request(duckdb_connection c, const PendingRequest &rq,
                      const std::string &state, unsigned long long *rows,
                      std::string *err) {
  if (run_sql(c, "BEGIN TRANSACTION", err)) return true;
  auto fail = [&]() {
    std::string ignored;
    run_sql(c, "ROLLBACK", &ignored);
    return true;
  };
  bool exists = false;
  if (lake_table_exists(c, rq.db, rq.tbl, &exists, err)) return fail();
  if (rq.kind == "DELETE" && exists) {
    duckdb_result res;
    const std::string sql = "DELETE FROM lake." + quote_ident(rq.db) + "." +
                            quote_ident(rq.tbl) +
                            " WHERE \"__deleted_by\" = " +
                            std::to_string(rq.id);
    if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
      const char *m = duckdb_result_error(&res);
      *err = m != nullptr ? m : "cannot delete the marked rows";
      duckdb_destroy_result(&res);
      return fail();
    }
    *rows += duckdb_rows_changed(&res);
    duckdb_destroy_result(&res);
  }
  if (rq.kind == "UPDATE") {
    unsigned long long n = 0;
    if (query_count(c, "SELECT count(*) FROM " + undo_table(rq.id), &n, err))
      n = 0;  // already dropped
    *rows += n;
    if (run_sql(c, "DROP TABLE IF EXISTS " + undo_table(rq.id), err))
      return fail();
  }
  if (run_sql(c,
              "UPDATE lake.__mysql.history_requests SET state = " +
                  quote_literal(state) +
                  " WHERE id = " + std::to_string(rq.id),
              err))
    return fail();
  return run_sql(c, "COMMIT", err) ? fail() : false;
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
                char *message, bool takes_replicate = false) {
  if (takes_replicate ? args->arg_count != 2 && args->arg_count != 3
                      : args->arg_count != 2) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             takes_replicate ? "%s(statement, force [, replicate]): two or "
                               "three arguments"
                             : "%s(statement, force): two arguments",
             name);
    return true;
  }
  for (unsigned i = 0; i < args->arg_count; i++) {
    if (args->args[i] == nullptr) {
      snprintf(message, MYSQL_ERRMSG_SIZE,
               "%s: the arguments must be constants", name);
      return true;
    }
  }
  args->arg_type[0] = STRING_RESULT;
  args->arg_type[1] = INT_RESULT;
  if (args->arg_count == 3) args->arg_type[2] = INT_RESULT;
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
                   bool count_only, Takes takes) {
  auto *st = reinterpret_cast<UdfState *>(initid->ptr);
  if (st->done) return st;
  st->done = true;
  THD *thd = current_thd;
  Request rq;
  rq.stmt.assign(args->args[0], args->lengths[0]);
  rq.force = *reinterpret_cast<long long *>(args->args[1]) != 0;
  rq.replicate = args->arg_count == 3 &&
                 *reinterpret_cast<long long *>(args->args[2]) != 0;
  rq.count_only = count_only;
  rq.takes = takes;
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
    // Once in the binary log, the appliers count it (this one included).
    if (!count_only && !out.replicated) g_failures++;
    if (!thd->is_error()) my_error(ER_UDF_ERROR, MYF(0), name, err.c_str());
    return st;
  }
  if (count_only) {
    st->number = static_cast<long long>(out.rows);
  } else {
    if (!out.replicated) {
      g_requests++;
      g_rows += out.rows;
    }
    if (out.pending) {
      st->text = "request pending (replicated): in the binary log, applied "
                 "by each server when its applier reaches it; see "
                 "INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS (REQUEST_KEY " +
                 out.key + ")";
      return st;
    }
    st->text = "request " + std::to_string(out.id) + ": " +
               std::to_string(out.rows) +
               (out.update ? " rows updated" : " rows deleted") +
               (out.replicated ? " (replicated)" : "");
    if (out.undo_days > 0)
      st->text += "; undo possible for " + std::to_string(out.undo_days) +
                  " day(s): SELECT duckdb_history_undo(" +
                  std::to_string(out.id) + ")";
    else if (out.undo == "skipped (session)")
      st->text += "; undo skipped (session: duckdb_history_undo = OFF)";
    if (out.live_rows > 0)
      st->text += " (" + std::to_string(out.live_rows) +
                  " live rows: the copy is DIVERGED until it is loaded again)";
  }
  return st;
}

bool delete_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  if (check_args("duckdb_history_delete", initid, args, message, true))
    return true;
  initid->max_length = 512;
  return false;
}

// The text result of delete / update.
char *text_result(UdfState *st, char *result, unsigned long *length,
                  unsigned char *is_null, unsigned char *error) {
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

char *delete_main(UDF_INIT *initid, UDF_ARGS *args, char *result,
                  unsigned long *length, unsigned char *is_null,
                  unsigned char *error) {
  return text_result(run_once("duckdb_history_delete", initid, args, false,
                              Takes::DELETE_ONLY),
                     result, length, is_null, error);
}

bool update_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  if (check_args("duckdb_history_update", initid, args, message, true))
    return true;
  initid->max_length = 512;
  return false;
}

char *update_main(UDF_INIT *initid, UDF_ARGS *args, char *result,
                  unsigned long *length, unsigned char *is_null,
                  unsigned char *error) {
  return text_result(run_once("duckdb_history_update", initid, args, false,
                              Takes::UPDATE_ONLY),
                     result, length, is_null, error);
}

// duckdb_history_undo(id) / duckdb_history_undo_purge(id) (DWL#8): undo a
// pending request on this server, or make it final now.
bool run_undo(THD *thd, unsigned long long id, bool purge, std::string *text,
              std::string *err) {
  if (thd->in_active_multi_stmt_transaction()) {
    *err = "not accepted inside a transaction";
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
  std::string lake_err;
  std::unique_ptr<Lake::Connection> con =
      Lake::instance().connect(thd, &lake_err);
  if (con == nullptr) {
    *err = lake_err;
    return true;
  }
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  PendingRequest rq;
  unsigned long long rows = 0;
  bool marked = false;
  std::string user_err;  // a refusal, not a DuckDB error
  const bool failed = con->execute(
      [&](duckdb_connection c, std::string *e) {
        duckdb_result res;
        const std::string sql =
            "SELECT kind, db, tbl, state, undo_until IS NOT NULL, "
            "coalesce(undo_until > current_timestamp::TIMESTAMP, false) FROM "
            "lake.__mysql.history_requests WHERE id = " +
            std::to_string(id);
        if (duckdb_query(c, sql.c_str(), &res) == DuckDBError) {
          const char *m = duckdb_result_error(&res);
          *e = m != nullptr ? m : "cannot read the history requests";
          duckdb_destroy_result(&res);
          return true;
        }
        if (duckdb_row_count(&res) == 0) {
          duckdb_destroy_result(&res);
          user_err = "there is no history request " + std::to_string(id) +
                     " on this server";
          return false;
        }
        auto text_at = [&](idx_t col) {
          char *v = duckdb_value_varchar(&res, col, 0);
          std::string out = v != nullptr ? v : "";
          duckdb_free(v);
          return out;
        };
        rq.id = id;
        rq.kind = text_at(0);
        rq.db = text_at(1);
        rq.tbl = text_at(2);
        const std::string state = text_at(3);
        const bool has_undo = duckdb_value_boolean(&res, 4, 0);
        const bool open = duckdb_value_boolean(&res, 5, 0);
        duckdb_destroy_result(&res);
        const std::string name = "request " + std::to_string(id);
        if (state != "done") {
          user_err = name + " is " + state;
          return false;
        }
        if (!has_undo) {
          user_err = name +
                     " has no undo (its table has no history_undo_days, the "
                     "session had duckdb_history_undo = OFF, or it changed "
                     "live rows only)";
          return false;
        }
        if (purge) return finalize_request(c, rq, "final (purge)", &rows, e);
        if (!open) {
          user_err = "the undo window of " + name +
                     " has ended; it becomes final at the next pass";
          return false;
        }
        unsigned long long newer = 0;
        if (query_count(c,
                        "SELECT coalesce(max(id), 0) FROM "
                        "lake.__mysql.history_requests WHERE state = 'done' "
                        "AND undo_until IS NOT NULL AND db = " +
                            quote_literal(rq.db) +
                            " AND tbl = " + quote_literal(rq.tbl) +
                            " AND id > " + std::to_string(id),
                        &newer, e))
          return true;
        if (newer != 0) {
          user_err = "undo request " + std::to_string(newer) +
                     " first: requests on a table are undone newest first";
          return false;
        }
        const std::string lake =
            "lake." + quote_ident(rq.db) + "." + quote_ident(rq.tbl);
        if (run_sql(c, "BEGIN TRANSACTION", e)) return true;
        auto fail = [&]() {
          std::string ignored;
          run_sql(c, "ROLLBACK", &ignored);
          return true;
        };
        std::string restore;
        if (rq.kind == "DELETE") {
          restore = "UPDATE " + lake +
                    " SET \"__deleted_by\" = NULL WHERE \"__deleted_by\" = " +
                    std::to_string(id);
        } else {
          // The before-image: row key, then the changed columns.
          TableState st;
          if (!Registry::instance().snapshot(rq.db, rq.tbl, &st)) {
            user_err = rq.db + "." + rq.tbl + " has no DuckDB copy any more";
            return fail() && false;
          }
          std::set<std::string> keys{"__archived_at"};
          std::string on = "tgt.\"__archived_at\" = u.\"__archived_at\"";
          for (const std::string &k : split_names(st.pk_columns)) {
            keys.insert(k);
            on += " AND tgt." + quote_ident(k) + " = u." + quote_ident(k);
          }
          duckdb_result cols;
          const std::string cq =
              "SELECT column_name FROM duckdb_columns() WHERE database_name = "
              "'lake' AND schema_name = '__mysql' AND table_name = " +
              quote_literal("undo_" + std::to_string(id)) +
              " ORDER BY column_index";
          if (duckdb_query(c, cq.c_str(), &cols) == DuckDBError) {
            const char *m = duckdb_result_error(&cols);
            *e = m != nullptr ? m : "cannot read the before-image";
            duckdb_destroy_result(&cols);
            return fail();
          }
          std::string sets;
          for (idx_t r = 0; r < duckdb_row_count(&cols); r++) {
            char *v = duckdb_value_varchar(&cols, 0, r);
            const std::string col = v != nullptr ? v : "";
            duckdb_free(v);
            if (keys.count(col) > 0) continue;
            sets += (sets.empty() ? "" : ", ") + quote_ident(col) + " = u." +
                    quote_ident(col);
          }
          duckdb_destroy_result(&cols);
          if (sets.empty()) {
            *e = "the before-image of " + name + " is missing";
            return fail();
          }
          restore = "UPDATE " + lake + " AS tgt SET " + sets + " FROM " +
                    undo_table(id) + " AS u WHERE " + on;
        }
        duckdb_result changed;
        if (duckdb_query(c, restore.c_str(), &changed) == DuckDBError) {
          const char *m = duckdb_result_error(&changed);
          *e = m != nullptr ? m : "the undo failed";
          duckdb_destroy_result(&changed);
          return fail();
        }
        rows = duckdb_rows_changed(&changed);
        duckdb_destroy_result(&changed);
        if ((rq.kind == "UPDATE" &&
             run_sql(c, "DROP TABLE " + undo_table(id), e)) ||
            run_sql(c,
                    "UPDATE lake.__mysql.history_requests SET state = "
                    "'undone' WHERE id = " +
                        std::to_string(id),
                    e) ||
            run_sql(c, "COMMIT", e))
          return fail();
        return false;
      },
      &lake_err);
  if (failed) {
    *err = lake_err;
    return true;
  }
  if (!user_err.empty()) {
    *err = user_err;
    return true;
  }
  std::string ignored;
  con->execute(
      [&](duckdb_connection c, std::string *e) {
        return still_marked(c, rq.db, rq.tbl, &marked, e);
      },
      &ignored);
  Registry::instance().set_marks(rq.db, rq.tbl, marked);
  if (purge) {
    g_rows_final += rows;
    *text = "request " + std::to_string(id) + " is final: " +
            std::to_string(rows) +
            (rq.kind == "DELETE" ? " marked rows deleted"
                                 : " before-image rows dropped");
  } else {
    *text = "request " + std::to_string(id) + " undone: " +
            std::to_string(rows) + " rows restored";
  }
  DUCKDB_LOG_INFO("history %s by %s", text->c_str(), requester(thd).c_str());
  return false;
}

bool undo_init_common(const char *name, UDF_INIT *initid, UDF_ARGS *args,
                      char *message) {
  if (args->arg_count != 1 || args->args[0] == nullptr) {
    snprintf(message, MYSQL_ERRMSG_SIZE,
             "%s(request id): one constant argument", name);
    return true;
  }
  args->arg_type[0] = INT_RESULT;
  initid->maybe_null = false;
  initid->const_item = false;
  initid->max_length = 255;
  try {
    initid->ptr = reinterpret_cast<char *>(new UdfState);
  } catch (...) {
    snprintf(message, MYSQL_ERRMSG_SIZE, "%s: out of memory", name);
    return true;
  }
  return false;
}

char *undo_main_common(const char *name, bool purge, UDF_INIT *initid,
                       UDF_ARGS *args, char *result, unsigned long *length,
                       unsigned char *is_null, unsigned char *error) {
  auto *st = reinterpret_cast<UdfState *>(initid->ptr);
  if (!st->done) {
    st->done = true;
    THD *thd = current_thd;
    std::string err;
    bool failed = true;
    try {
      failed = run_undo(thd,
                        static_cast<unsigned long long>(
                            *reinterpret_cast<long long *>(args->args[0])),
                        purge, &st->text, &err);
    } catch (const std::exception &e) {
      err = std::string("internal error: ") + e.what();
    } catch (...) {
      err = "internal error";
    }
    if (failed) {
      st->failed = true;
      if (!thd->is_error()) my_error(ER_UDF_ERROR, MYF(0), name, err.c_str());
    }
  }
  return text_result(st, result, length, is_null, error);
}

bool undo_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  return undo_init_common("duckdb_history_undo", initid, args, message);
}
char *undo_main(UDF_INIT *initid, UDF_ARGS *args, char *result,
                unsigned long *length, unsigned char *is_null,
                unsigned char *error) {
  return undo_main_common("duckdb_history_undo", false, initid, args, result,
                          length, is_null, error);
}
bool purge_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  return undo_init_common("duckdb_history_undo_purge", initid, args, message);
}
char *purge_main(UDF_INIT *initid, UDF_ARGS *args, char *result,
                 unsigned long *length, unsigned char *is_null,
                 unsigned char *error) {
  return undo_main_common("duckdb_history_undo_purge", true, initid, args,
                          result, length, is_null, error);
}

bool count_init(UDF_INIT *initid, UDF_ARGS *args, char *message) {
  return check_args("duckdb_history_count", initid, args, message);
}

long long count_main(UDF_INIT *initid, UDF_ARGS *args, unsigned char *is_null,
                     unsigned char *error) {
  UdfState *st = run_once("duckdb_history_count", initid, args, true,
                          Takes::EITHER);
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
    {"duckdb_history_update", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(update_main), update_init},
    {"duckdb_history_undo", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(undo_main), undo_init},
    {"duckdb_history_undo_purge", STRING_RESULT,
     reinterpret_cast<Udf_func_any>(purge_main), purge_init},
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
  STATEMENT,
  UNDO,
  UNDO_UNTIL,
  GTID,
  REQUEST_KEY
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
    {"STATE", 512, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"REQUESTED_BY", 288, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"REQUESTED_AT", 0, MYSQL_TYPE_DATETIME, 0, 0, nullptr, 0},
    {"STATEMENT", 65535, MYSQL_TYPE_STRING, 0, 0, nullptr, 0},
    {"UNDO_MODE", 32, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL, nullptr, 0},
    {"UNDO_UNTIL", 0, MYSQL_TYPE_DATETIME, 0, MY_I_S_MAYBE_NULL, nullptr, 0},
    {"GTID", 128, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL, nullptr, 0},
    {"REQUEST_KEY", 128, MYSQL_TYPE_STRING, 0, MY_I_S_MAYBE_NULL, nullptr, 0},
    {nullptr, 0, MYSQL_TYPE_NULL, 0, 0, nullptr, 0}};

struct RequestRow {
  unsigned long long id{0}, rows{0}, live_rows{0};
  std::string mode, kind, db, tbl, state, by, at, stmt, undo, until, gtid, key;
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
                               "'%Y-%m-%d %H:%M:%S'), stmt, undo, "
                               "strftime(undo_until, '%Y-%m-%d %H:%M:%S'), "
                               "gtid, source_key FROM lake.__mysql.history_requests ORDER BY "
                               "id",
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
                row.undo = text(12, r);
                row.until = text(13, r);
                row.gtid = text(14, r);
                row.key = text(15, r);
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
      for (auto [c, v] : {std::pair<Column, const std::string *>{UNDO, &r.undo},
                          {UNDO_UNTIL, &r.until},
                          {GTID, &r.gtid},
                          {REQUEST_KEY, &r.key}}) {
        if (v->empty())
          table->field[c]->set_null();
        else
          store(c, *v);
      }
      if (schema_table_store_record(thd, table)) return 1;
    }
    return 0;
  } catch (...) {
    my_error(ER_SECONDARY_ENGINE_PLUGIN, MYF(0),
             "INFORMATION_SCHEMA.DUCKDB_HISTORY_REQUESTS: internal error");
    return 1;
  }
}

// UPDATE: each SET value (a constant of the select list) is stored in the
// table's own field with MySQL's conversion rules, then written to a
// one-row chunk exactly as a load writes a row: the value, its collation
// weight, its ENUM / SET index. Anything MySQL would only accept with a
// warning (truncation, a NULL in a NOT NULL column) is refused.
bool capture_update(Translation *tr, Query_block *qb, TABLE *table) {
  const size_t n = tr->set_columns.size();
  if (qb->num_visible_fields() != n) {
    tr->reason = "unexpected_select_list";
    return true;
  }
  std::vector<Field *> fields;
  for (const std::string &name : tr->set_columns) {
    Field *found = nullptr;
    for (Field **f = table->field; *f != nullptr; ++f)
      if (my_strcasecmp(system_charset_info, (*f)->field_name, name.c_str()) ==
          0)
        found = *f;
    if (found == nullptr) {
      tr->reason = "unknown column " + name + " in SET";
      return true;
    }
    if (found->is_flag_set(PRI_KEY_FLAG)) {
      tr->reason = "the primary key column " + name +
                   " cannot be changed (the key identifies the archived rows)";
      return true;
    }
    if (found->is_gcol()) {
      tr->reason = "the generated column " + name + " cannot be set";
      return true;
    }
    fields.push_back(found);
  }
  std::vector<duckdb_logical_type> types;
  auto free_types = [&types] {
    for (auto &type : types) duckdb_destroy_logical_type(&type);
  };
  std::vector<Field *> weighted, indexed;
  size_t k = 0;
  for (Item *item : qb->visible_fields()) {
    Field *f = fields[k++];
    if (!item->const_item()) {
      tr->reason = std::string("the value of ") + f->field_name +
                   " must be a constant";
      free_types();
      return true;
    }
    bitmap_set_bit(table->write_set, f->field_index());
    bitmap_set_bit(table->read_set, f->field_index());
    const type_conversion_status st = item->save_in_field(f, true);
    if (st != TYPE_OK) {
      tr->reason = std::string("the value of ") + f->field_name +
                   " does not fit the column exactly (MySQL would " +
                   (st == TYPE_ERR_NULL_CONSTRAINT_VIOLATION
                        ? "refuse NULL"
                        : "refuse it, or store another value with a "
                          "warning") +
                   ")";
      free_types();
      return true;
    }
    std::string type_err;
    const std::string column_type = duckdb_column_type(*f, &type_err);
    if (column_type.empty()) {
      tr->reason = type_err;
      free_types();
      return true;
    }
    tr->copy_columns.push_back(quote_ident(f->field_name));
    tr->copy_names.push_back(f->field_name);
    types.push_back(duckdb_create_logical_type(chunk_type(*f)));
    if (column_type == "VARCHAR" && needs_weight(f->charset())) weighted.push_back(f);
    if (!index_column_type(*f).empty()) indexed.push_back(f);
  }
  for (Field *f : weighted) {
    tr->copy_columns.push_back(
        quote_ident(std::string(kWeightPrefix) + f->field_name));
    tr->copy_names.push_back(std::string(kWeightPrefix) + f->field_name);
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_BLOB));
  }
  for (Field *f : indexed) {
    tr->copy_columns.push_back(
        quote_ident(std::string(kIndexPrefix) + f->field_name));
    tr->copy_names.push_back(std::string(kIndexPrefix) + f->field_name);
    types.push_back(duckdb_create_logical_type(DUCKDB_TYPE_UBIGINT));
  }
  tr->values = duckdb_create_data_chunk(types.data(), types.size());
  free_types();
  if (tr->values == nullptr) {
    tr->reason = "cannot_allocate_values";
    return true;
  }
  duckdb_data_chunk_set_size(tr->values, 1);
  size_t col = 0;
  std::string store_err;
  for (Field *f : fields) {
    duckdb_vector vec = duckdb_data_chunk_get_vector(tr->values, col++);
    if (f->is_null())
      store_null(vec, 0);
    else if (store_field(vec, 0, *f, &store_err)) {
      tr->reason = store_err;
      return true;
    }
  }
  for (Field *f : weighted) {
    duckdb_vector vec = duckdb_data_chunk_get_vector(tr->values, col++);
    if (f->is_null()) {
      store_null(vec, 0);
      continue;
    }
    String buf;
    const String *v = f->val_str(&buf);
    const std::string w = collation_weight(f->charset(), v->ptr(), v->length());
    duckdb_vector_assign_string_element_len(vec, 0, w.data(), w.size());
  }
  for (Field *f : indexed) {
    duckdb_vector vec = duckdb_data_chunk_get_vector(tr->values, col++);
    if (f->is_null()) {
      store_null(vec, 0);
      continue;
    }
    static_cast<uint64_t *>(duckdb_vector_get_data(vec))[0] =
        static_cast<uint64_t>(f->val_int());
  }
  return false;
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
    tr->reason = "the WHERE clause is constant: a statement without a real "
                 "WHERE condition is never executed";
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
  if (!tr->set_columns.empty())
    capture_update(tr, qb, qb->leaf_tables->table);
  return true;
}

unsigned long long history_requests_done() { return g_requests.load(); }
unsigned long long history_undo_rows_final() { return g_rows_final.load(); }

namespace {
// Makes every pending request matching `where` final, one transaction each
// (under apply_mutex), and refreshes the tables' marks.
bool finalize_where(const std::string &where, const std::string &state,
                    std::string *err) {
  if (!Lake::instance().is_open()) return false;
  std::unique_ptr<Lake::Connection> con = Lake::instance().connect(nullptr, err);
  if (con == nullptr) return true;
  std::vector<PendingRequest> pending;
  if (con->execute(
          [&](duckdb_connection c, std::string *e) {
            return pending_requests(c, where, &pending, e);
          },
          err))
    return true;
  if (pending.empty()) return false;
  std::lock_guard<std::mutex> apply_guard(Lake::instance().apply_mutex());
  unsigned long long rows = 0;
  std::set<std::pair<std::string, std::string>> tables;
  for (const PendingRequest &rq : pending) {
    if (con->execute(
            [&](duckdb_connection c, std::string *e) {
              return finalize_request(c, rq, state, &rows, e);
            },
            err))
      return true;
    tables.insert({rq.db, rq.tbl});
  }
  g_rows_final += rows;
  for (const auto &[db, tbl] : tables) {
    bool marked = false;
    std::string ignored;
    con->execute(
        [&](duckdb_connection c, std::string *e) {
          return still_marked(c, db, tbl, &marked, e);
        },
        &ignored);
    Registry::instance().set_marks(db, tbl, marked);
  }
  DUCKDB_LOG_INFO("%zu history request(s) made final (%s): %llu rows",
                  pending.size(), state.c_str(), rows);
  return false;
}
}  // namespace

bool history_finalize_table(const std::string &db, const std::string &table,
                            const char *why, std::string *err) {
  const std::string where = " AND db = " + quote_literal(db) +
                            " AND tbl = " + quote_literal(table);
  std::string state = std::string("final (") + why + ")";
  return finalize_where(where, state, err);
}

bool history_expire_due_now() {
  const long long now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
  const long long last = g_last_expiry.load();
  // MTR: every idle pass ends the windows (with the debug point below).
  DBUG_EXECUTE_IF("duckdb_history_undo_expire_now", return true;);
  return last == 0 || now - last >= 3600;
}

void history_expire_due() {
  g_last_expiry = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  std::string err;
  std::string ended = " AND undo_until <= current_timestamp::TIMESTAMP";
  // MTR: as if every window had ended.
  DBUG_EXECUTE_IF("duckdb_history_undo_expire_now", ended.clear(););
  if (finalize_where(ended, "final", &err))
    DUCKDB_LOG_WARNING("ending the undo windows of history requests failed: "
                       "%s (tried again in an hour)",
                       err.c_str());
}

bool history_load_marks(duckdb_connection con, std::string *err) {
  duckdb_result res;
  if (duckdb_query(con,
                   "SELECT DISTINCT db, tbl FROM lake.__mysql.history_requests "
                   "WHERE state = 'done' AND undo_until IS NOT NULL AND kind = "
                   "'DELETE'",
                   &res) == DuckDBError) {
    const char *m = duckdb_result_error(&res);
    *err = m != nullptr ? m : "cannot read the history requests";
    duckdb_destroy_result(&res);
    return true;
  }
  for (idx_t r = 0; r < duckdb_row_count(&res); r++) {
    char *db = duckdb_value_varchar(&res, 0, r);
    char *tbl = duckdb_value_varchar(&res, 1, r);
    Registry::instance().set_marks(db != nullptr ? db : "",
                                   tbl != nullptr ? tbl : "", true);
    duckdb_free(db);
    duckdb_free(tbl);
  }
  duckdb_destroy_result(&res);
  // An expiry pass soon after the lake opens (windows that ended while the
  // plugin was off).
  g_last_expiry = 0;
  return false;
}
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
