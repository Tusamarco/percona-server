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

#include "storage/duckdb/duckdb_mysql_functions.h"

#include <cstring>
#include <string>

#include "my_sys.h"  // get_charset, get_charset_by_csname
#include "mysql/strings/m_ctype.h"
#include "storage/duckdb/duckdb_collation.h"  // collation_weight_utf8

namespace duckdb_se {

namespace {

// The copy's text is UTF-8: these character sets have the same bytes
// (utf8mb3 values are a subset of UTF-8, ascii of both).
bool utf8_bytes(const CHARSET_INFO *cs) {
  return strcmp(cs->csname, "utf8mb4") == 0 ||
         strcmp(cs->csname, "utf8mb3") == 0 ||
         strcmp(cs->csname, "ascii") == 0;
}

bool valid(uint64_t *validity, idx_t row) {
  return validity == nullptr || duckdb_validity_row_is_valid(validity, row);
}

// mysql_like(s, pattern, escape, collation): MySQL's LIKE
// (Item_func_like::val_int()).
void like_rows(duckdb_function_info info, duckdb_data_chunk input,
               duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  duckdb_vector vs = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector vp = duckdb_data_chunk_get_vector(input, 1);
  duckdb_vector ve = duckdb_data_chunk_get_vector(input, 2);
  duckdb_vector vc = duckdb_data_chunk_get_vector(input, 3);
  auto *s = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vs));
  auto *p = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vp));
  auto *e = static_cast<int32_t *>(duckdb_vector_get_data(ve));
  auto *c = static_cast<int32_t *>(duckdb_vector_get_data(vc));
  uint64_t *s_ok = duckdb_vector_get_validity(vs);
  uint64_t *p_ok = duckdb_vector_get_validity(vp);
  uint64_t *e_ok = duckdb_vector_get_validity(ve);
  uint64_t *c_ok = duckdb_vector_get_validity(vc);
  auto *out = static_cast<bool *>(duckdb_vector_get_data(output));
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_ok = duckdb_vector_get_validity(output);

  int32_t cs_id = -1;
  const CHARSET_INFO *cs = nullptr;
  const CHARSET_INFO *utf8 = nullptr;
  std::string native;  // the value in the collation's character set
  for (idx_t i = 0; i < rows; i++) {
    if (!valid(s_ok, i) || !valid(p_ok, i) || !valid(e_ok, i) ||
        !valid(c_ok, i)) {
      duckdb_validity_set_row_invalid(out_ok, i);
      out[i] = false;
      continue;
    }
    if (c[i] != cs_id) {
      cs_id = c[i];
      cs = cs_id > 0 ? get_charset(static_cast<uint>(cs_id), MYF(0))
                     : nullptr;
      if (cs == nullptr) {
        duckdb_scalar_function_set_error(info,
                                         "mysql_like: unknown collation");
        return;
      }
    }
    const char *str = duckdb_string_t_data(&s[i]);
    size_t len = duckdb_string_t_length(s[i]);
    if (!utf8_bytes(cs)) {
      if (utf8 == nullptr)
        utf8 = get_charset_by_csname("utf8mb4", MY_CS_PRIMARY, MYF(0));
      if (utf8 == nullptr) {
        duckdb_scalar_function_set_error(info, "mysql_like: no utf8mb4");
        return;
      }
      native.resize(len * cs->mbmaxlen + 1);
      uint errors = 0;
      len = my_convert(native.data(), native.size(), cs, str, len, utf8,
                       &errors);
      if (errors != 0) {
        duckdb_scalar_function_set_error(
            info, "mysql_like: a value has no conversion to the collation's "
                  "character set");
        return;
      }
      str = native.data();
    }
    const char *pat = duckdb_string_t_data(&p[i]);
    const size_t plen = duckdb_string_t_length(p[i]);
    const int escape = e[i];
    // As Item_func_like::val_int(): a wildcard that is the escape character
    // is not a wildcard.
    const int w_one = escape == '_' ? -1 : '_';
    const int w_many = escape == '%' ? -1 : '%';
    out[i] = cs->coll->wildcmp(cs, str, str + len, pat, pat + plen, escape,
                               w_one, w_many) == 0;
  }
}

// mysql_weight(s, collation): MySQL's weight of s under the collation, the
// bytes the copy stores in its weight columns (collation_weight_utf8(), as
// the loads compute them), so a weighted expression compares, groups and
// orders exactly like a weighted column.
void weight_rows(duckdb_function_info info, duckdb_data_chunk input,
                 duckdb_vector output) {
  const idx_t rows = duckdb_data_chunk_get_size(input);
  duckdb_vector vs = duckdb_data_chunk_get_vector(input, 0);
  duckdb_vector vc = duckdb_data_chunk_get_vector(input, 1);
  auto *s = static_cast<duckdb_string_t *>(duckdb_vector_get_data(vs));
  auto *c = static_cast<int32_t *>(duckdb_vector_get_data(vc));
  uint64_t *s_ok = duckdb_vector_get_validity(vs);
  uint64_t *c_ok = duckdb_vector_get_validity(vc);
  duckdb_vector_ensure_validity_writable(output);
  uint64_t *out_ok = duckdb_vector_get_validity(output);

  int32_t cs_id = -1;
  const CHARSET_INFO *cs = nullptr;
  std::string value, weight;
  for (idx_t i = 0; i < rows; i++) {
    if (!valid(s_ok, i) || !valid(c_ok, i)) {
      duckdb_validity_set_row_invalid(out_ok, i);
      continue;
    }
    if (c[i] != cs_id) {
      cs_id = c[i];
      cs = cs_id > 0 ? get_charset(static_cast<uint>(cs_id), MYF(0))
                     : nullptr;
      if (cs == nullptr) {
        duckdb_scalar_function_set_error(info,
                                         "mysql_weight: unknown collation");
        return;
      }
    }
    value.assign(duckdb_string_t_data(&s[i]), duckdb_string_t_length(s[i]));
    if (collation_weight_utf8(cs, value, &weight)) {
      duckdb_scalar_function_set_error(
          info, "mysql_weight: a value has no conversion to the collation's "
                "character set");
      return;
    }
    duckdb_vector_assign_string_element_len(output, i, weight.data(),
                                            weight.size());
  }
}

// No exception may leave a DuckDB C function.
void mysql_like(duckdb_function_info info, duckdb_data_chunk input,
                duckdb_vector output) {
  try {
    like_rows(info, input, output);
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_like: out of memory");
  }
}

void mysql_weight(duckdb_function_info info, duckdb_data_chunk input,
                  duckdb_vector output) {
  try {
    weight_rows(info, input, output);
  } catch (...) {
    duckdb_scalar_function_set_error(info, "mysql_weight: out of memory");
  }
}

}  // namespace

bool register_mysql_functions(duckdb_connection con, std::string *err) {
  duckdb_logical_type varchar = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
  duckdb_logical_type blob = duckdb_create_logical_type(DUCKDB_TYPE_BLOB);
  duckdb_logical_type integer = duckdb_create_logical_type(DUCKDB_TYPE_INTEGER);
  duckdb_logical_type boolean = duckdb_create_logical_type(DUCKDB_TYPE_BOOLEAN);

  duckdb_scalar_function like = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(like, "mysql_like");
  duckdb_scalar_function_add_parameter(like, varchar);
  duckdb_scalar_function_add_parameter(like, blob);
  duckdb_scalar_function_add_parameter(like, integer);
  duckdb_scalar_function_add_parameter(like, integer);
  duckdb_scalar_function_set_return_type(like, boolean);
  duckdb_scalar_function_set_function(like, mysql_like);
  bool failed = duckdb_register_scalar_function(con, like) == DuckDBError;
  duckdb_destroy_scalar_function(&like);

  duckdb_scalar_function weight = duckdb_create_scalar_function();
  duckdb_scalar_function_set_name(weight, "mysql_weight");
  duckdb_scalar_function_add_parameter(weight, varchar);
  duckdb_scalar_function_add_parameter(weight, integer);
  duckdb_scalar_function_set_return_type(weight, blob);
  duckdb_scalar_function_set_function(weight, mysql_weight);
  failed = failed ||
           duckdb_register_scalar_function(con, weight) == DuckDBError;
  duckdb_destroy_scalar_function(&weight);

  duckdb_destroy_logical_type(&varchar);
  duckdb_destroy_logical_type(&blob);
  duckdb_destroy_logical_type(&integer);
  duckdb_destroy_logical_type(&boolean);
  if (failed) *err = "cannot register the DuckDB functions mysql_like, mysql_weight";
  return failed;
}

}  // namespace duckdb_se
