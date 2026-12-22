/*****************************************************************************

Copyright (c) 2025, Alibaba and/or its affiliates. All Rights Reserved.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License, version 2.0, as published by the
Free Software Foundation.

This program is also distributed with certain software (including but not
limited to OpenSSL) that is licensed under separate terms, as designated in a
particular file or component or in included license documentation. The authors
of MySQL hereby grant you an additional permission to link the program and
your derivative works with the separately licensed software that they have
included with MySQL.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License, version 2.0,
for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

*****************************************************************************/

/** @file sql/duckdb/duckdb_query.cc
 * Invoke duckdb to execute query.
 */

#include "duckdb_query.h"
#include <algorithm>
#include <limits>
#include <optional>
#include <string_view>
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "my_server_version.h"
#include "my_time.h"
#include "mysql/components/services/log_builtins.h"
#include "mysql/strings/m_ctype.h"
#include "mysqld_error.h"
#include "scope_guard.h"
#include "sql/debug_sync.h"
#include "sql/duckdb/duckdb_context.h"
#include "sql/duckdb/duckdb_log.h"
#include "sql/duckdb/duckdb_manager.h"
#include "sql/duckdb/duckdb_table.h"
#include "sql/item.h"
#include "sql/log_event.h"  // net_field_length_checked
#include "sql/opt_explain.h"
#include "sql/protocol.h"
#include "sql/sql_class.h"  // THD
#include "sql/sql_lex.h"    // lex
#include "sql/sql_time.h"
#include "sql/table_trigger_dispatcher.h"
#include "sql/tztime.h"

//===--------------------------------------------------------------------===//
// Functions to execute query.
//===--------------------------------------------------------------------===//

namespace myduck {

static constexpr int INTERRUPT_CHECK_ROW = 256;

class DuckdbSchemaGuard {
 public:
  explicit DuckdbSchemaGuard(duckdb::ClientContext &context, bool enable = true)
      : m_context(context), m_enabled(enable) {
    if (m_enabled) {
      m_saved_entry =
          duckdb::ClientData::Get(context).catalog_search_path->GetDefault();
    }
  }

  ~DuckdbSchemaGuard() {
    /* Only restore if enabled and we have a saved entry */
    if (m_enabled && m_saved_entry.has_value()) {
      try {
        duckdb::ClientData::Get(m_context).catalog_search_path->Set(
            m_saved_entry.value(), duckdb::CatalogSetPathType::SET_SCHEMA);
      } catch (...) {
        /* Best-effort restore; ignore any exception during cleanup. */
      }
    }
  }

  /* Non-copyable, non-movable */
  DuckdbSchemaGuard(const DuckdbSchemaGuard &) = delete;
  DuckdbSchemaGuard &operator=(const DuckdbSchemaGuard &) = delete;

 private:
  duckdb::ClientContext &m_context;
  bool m_enabled;
  std::optional<duckdb::CatalogSearchEntry> m_saved_entry;
};

struct SelectLimit {
  ha_rows count;
  ha_rows offset;
};

static std::optional<SelectLimit> select_limit_override(THD *thd) {
  const auto *outer = thd->lex->unit->global_parameters();
  const ha_rows count = outer->get_limit(thd);
  constexpr ha_rows max_count = std::numeric_limits<int64_t>::max();
  if (!outer->has_limit()) {
    if (count <= max_count) return SelectLimit{count, 0};
    return std::nullopt;
  }
  const ha_rows offset = outer->get_offset(thd);
  // DuckDB binds both values as signed BIGINT. An offset beyond that
  // range skips every representable row. MySQL's no-limit sentinel keeps
  // the offset but does not impose a row count.
  if (offset > max_count) return SelectLimit{0, 0};
  if (count > max_count) return SelectLimit{HA_POS_ERROR, offset};
  return std::nullopt;
}

// Apply MySQL's outer limit to the parsed SELECT, including a UNION. This
// keeps nested limits, offsets, trailing comments and parameter values intact.
static duckdb::unique_ptr<duckdb::QueryResult> query_with_limit(
    duckdb::ClientContext &context, const std::string &query,
    SelectLimit limit) {
  auto statements = context.ParseStatements(query);
  if (statements.size() != 1)
    throw duckdb::InvalidInputException("Expected one DuckDB SELECT statement");

  auto *statement = statements.front().get();
  if (statement->type == duckdb::StatementType::EXPLAIN_STATEMENT)
    statement = statement->Cast<duckdb::ExplainStatement>().stmt.get();
  auto &modifiers = statement->Cast<duckdb::SelectStatement>().node->modifiers;
  auto existing = std::find_if(
      modifiers.begin(), modifiers.end(), [](const auto &modifier) {
        return modifier->type == duckdb::ResultModifierType::LIMIT_MODIFIER;
      });
  if (existing != modifiers.end()) modifiers.erase(existing);

  // An empty LIMIT modifier can produce an empty result, even for OFFSET 0.
  if (limit.count != HA_POS_ERROR || limit.offset != 0) {
    const auto constant = [](ha_rows n) {
      return duckdb::make_uniq<duckdb::ConstantExpression>(
          duckdb::Value::BIGINT(static_cast<int64_t>(n)));
    };
    auto modifier = duckdb::make_uniq<duckdb::LimitModifier>();
    if (limit.count != HA_POS_ERROR) modifier->limit = constant(limit.count);
    if (limit.offset != 0) modifier->offset = constant(limit.offset);
    modifiers.push_back(std::move(modifier));
  }
  return context.Query(std::move(statements.front()), true);
}

static std::unique_ptr<duckdb::QueryResult> run_query(
    duckdb::ClientContext &context, const std::string &query, bool keep_schema,
    std::optional<SelectLimit> select_limit = std::nullopt) {
  if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY) {
    LogErr(INFORMATION_LEVEL, ER_DUCKDB, query.c_str());
  }

  /* Guard captures and restores schema only if keep_schema is true */
  DuckdbSchemaGuard schema_guard(context, keep_schema);

  auto res = select_limit ? query_with_limit(context, query, *select_limit)
                          : context.Query(query, true);

  if (myduck::duckdb_log_options & LOG_DUCKDB_QUERY_RESULT) {
    if (res->HasError()) {
      LogErr(INFORMATION_LEVEL, ER_DUCKDB, res->GetError().c_str());
    }

    LogErr(INFORMATION_LEVEL, ER_DUCKDB, res->ToString().c_str());
  }

  return res;
}

static std::unique_ptr<duckdb::QueryResult> run_session_query(
    THD *thd, const std::string &query, bool need_config, bool keep_schema,
    std::optional<SelectLimit> select_limit) {
  DuckdbThdContext *context = thd->get_duckdb_context();
  /* Config duckdb parameters before executing query. */
  if (need_config) {
    auto res = context->config_duckdb_env(thd, context->get_connection());
    if (res && res->HasError()) {
      return res;
    }
  }

  return run_query(*context->get_connection().context, query, keep_schema,
                   select_limit);
}

std::unique_ptr<duckdb::QueryResult> duckdb_query(THD *thd,
                                                  const std::string &query,
                                                  bool need_config,
                                                  bool keep_schema) {
  return run_session_query(thd, query, need_config, keep_schema, std::nullopt);
}

std::unique_ptr<duckdb::QueryResult> duckdb_query(
    duckdb::Connection &connection, const std::string &query,
    bool keep_schema) {
  return run_query(*connection.context, query, keep_schema);
}

std::unique_ptr<duckdb::MaterializedQueryResult> duckdb_query(
    const std::string &query) {
  try {
    auto connection = DuckdbManager::CreateConnection();
    if (duckdb_log_options & LOG_DUCKDB_QUERY)
      LogErr(INFORMATION_LEVEL, ER_DUCKDB, query.c_str());
    auto result = connection->Query(query);
    if (duckdb_log_options & LOG_DUCKDB_QUERY_RESULT)
      LogErr(INFORMATION_LEVEL, ER_DUCKDB, result->ToString().c_str());
    return result;
  } catch (const std::exception &ex) {
    return std::make_unique<duckdb::MaterializedQueryResult>(
        duckdb::ErrorData(ex));
  }
}

bool duckdb_query_and_send(THD *thd, const std::string &query, bool send_result,
                           bool push_error) {
  DEBUG_SYNC(thd, "before_duckdb_query");

  if (thd->killed) {
    if (push_error) {
      my_error(ER_DUCKDB_CLIENT, MYF(0),
               "current query or connection was killed");
    }
    return true;
  }

  std::optional<SelectLimit> select_limit;
  if (send_result && thd->lex->sql_command == SQLCOM_SELECT)
    select_limit = select_limit_override(thd);

  std::unique_ptr<duckdb::QueryResult> res;
  try {
    res = run_session_query(thd, query, true, true, select_limit);
  } catch (const std::exception &ex) {
    if (push_error && !thd->is_error()) {
      const duckdb::ErrorData error(ex);
      my_error(ER_DUCKDB_CLIENT, MYF(0), error.RawMessage().c_str());
    }
    return true;
  }

  if (res->HasError()) {
    if (push_error) {
      my_error(ER_DUCKDB_CLIENT, MYF(0), res->GetError().c_str());
    }
    return true;
  } else if (send_result) {
    try {
      const bool failed = duckdb_send_result(thd, *res);
      if (failed && push_error && !thd->is_error() && !thd->killed)
        my_error(ER_NET_ERROR_ON_WRITE, MYF(0));
      return failed || thd->is_error();
    } catch (const std::exception &ex) {
      duckdb::ErrorData error(ex);
      if (push_error && !thd->is_error()) {
        my_error(ER_DUCKDB_SEND_RESULT_ERROR, MYF(0),
                 error.RawMessage().c_str());
      }
      return true;
    }
  }
  return false;
}

bool convert_duckdb_date(duckdb::date_t value, MYSQL_TIME *out) {
  const int64_t day = static_cast<int64_t>(value.days) + days_at_timestart;
  if (day < 0 || day > MAX_DAY_NUMBER) return false;
  get_date_from_daynr(day, &out->year, &out->month, &out->day);
  out->time_type = MYSQL_TIMESTAMP_DATE;
  return true;
}

// A streaming failure may return an empty chunk and set the result error.
std::unique_ptr<duckdb::DataChunk> fetch_duckdb_chunk(
    duckdb::QueryResult &result) {
  if (result.HasError()) result.ThrowError();
  auto chunk = result.Fetch();
  DBUG_EXECUTE_IF("duckdb_fail_final_fetch", {
    if (!chunk || chunk->size() == 0)
      result.SetError(duckdb::ErrorData("injected DuckDB fetch failure"));
  });
  if (result.HasError()) result.ThrowError();
  return chunk;
}

bool check_duckdb_write(THD *thd, const TABLE *table) {
  if (!is_duckdb_table(table)) return false;

  const LEX *lex = thd->lex;
  const bool insert = lex->sql_command == SQLCOM_INSERT_SELECT;
  assert(insert || lex->sql_command == SQLCOM_UPDATE ||
         lex->sql_command == SQLCOM_DELETE);
  // Direct execution has no MySQL access plan from which to verify a key.
  if (!insert && (thd->variables.option_bits & OPTION_SAFE_UPDATES) &&
      !lex->query_block->has_limit()) {
    my_error(ER_UPDATE_WITHOUT_KEY_IN_SAFE_MODE, MYF(0),
             "MySQL cannot verify key access for a DuckDB update or delete.");
    return true;
  }

  // DuckDB executes the whole statement without MySQL's per-row callbacks.
  if (!table->triggers) return false;
  const auto event = insert                              ? TRG_EVENT_INSERT
                     : lex->sql_command == SQLCOM_UPDATE ? TRG_EVENT_UPDATE
                                                         : TRG_EVENT_DELETE;
  if (table->triggers->has_triggers(event, TRG_ACTION_BEFORE) ||
      table->triggers->has_triggers(event, TRG_ACTION_AFTER)) {
    my_error(ER_CHECK_NOT_IMPLEMENTED, MYF(0),
             "row triggers on pushed-down DuckDB writes");
    return true;
  }
  return false;
}

bool execute_duckdb_dml(THD *thd, const std::string &query,
                        ha_rows *affected_rows, unsigned int error_code) {
  try {
    std::string error;
    if (thd->get_duckdb_context()->flush_appenders(error)) {
      my_error(error_code, MYF(0), error.c_str());
      return true;
    }
    auto result = duckdb_query(thd, query);
    if (thd->is_error()) return true;
    if (result->HasError()) {
      my_error(error_code, MYF(0), result->GetError().c_str());
      return true;
    }
    auto chunk = fetch_duckdb_chunk(*result);
    if (!chunk || chunk->size() != 1 || chunk->ColumnCount() != 1) {
      my_error(error_code, MYF(0), "Missing DuckDB affected-row count");
      return true;
    }
    const auto value = chunk->GetValue(0, 0);
    if (value.IsNull()) {
      my_error(error_code, MYF(0), "NULL DuckDB affected-row count");
      return true;
    }
    const auto count = value.GetValue<int64_t>();
    // Even after returning the count, a stream can fail on its final fetch.
    auto last = fetch_duckdb_chunk(*result);
    if (count < 0 || (last && last->size() != 0)) {
      my_error(error_code, MYF(0), "Invalid DuckDB affected-row count");
      return true;
    }
    *affected_rows = static_cast<ha_rows>(count);
    return false;
  } catch (const std::exception &ex) {
    if (!thd->is_error()) {
      const duckdb::ErrorData detail(ex);
      my_error(error_code, MYF(0), detail.RawMessage().c_str());
    }
    return true;
  }
}

static bool duckdb_send_explain_result(THD *thd, duckdb::QueryResult &result) {
  assert(result.statement_type == duckdb::StatementType::EXPLAIN_STATEMENT);

  Query_result_send my_result;
  {
    mem_root_deque<Item *> field_list(thd->mem_root);
    Item *item =
        new Item_empty_string("EXPLAIN FROM DUCKDB", 78, system_charset_info);
    field_list.push_back(item);
    if (my_result.send_result_set_metadata(
            thd, field_list, Protocol::SEND_NUM_ROWS | Protocol::SEND_EOF)) {
      return true;
    }
  }

  std::string plan_str;
  std::unique_ptr<duckdb::DataChunk> data_chunk = fetch_duckdb_chunk(result);
  while (true) {
    if (!data_chunk || !data_chunk->size()) {
      break;
    }
    assert(data_chunk->ColumnCount() == 2);
    for (idx_t row_idx = 0; row_idx < data_chunk->size(); ++row_idx) {
      plan_str += data_chunk->GetValue(0, row_idx).ToString();
      plan_str += "\n";
      plan_str += data_chunk->GetValue(1, row_idx).ToString();
    }
    data_chunk = fetch_duckdb_chunk(result);
  }
  if (plan_str.empty()) {
    my_error(ER_INTERNAL_ERROR, MYF(0), "Failed to get query plan from duckdb");
    return true;
  }

  {
    mem_root_deque<Item *> field_list(thd->mem_root);
    Item *item =
        new Item_string(plan_str.data(), plan_str.size(), system_charset_info);
    field_list.push_back(item);

    if (thd->killed) {
      thd->raise_warning(ER_QUERY_INTERRUPTED);
    }

    if (my_result.send_data(thd, field_list)) {
      return true;
    }
  }

  return my_result.send_eof(thd);
}

// Bug#112090. Older Connector/J versions wait for a second terminator
// when a requested cursor falls back to an empty binary result set.
// Other clients would read that packet as part of their next response.
static bool needs_extra_cursor_eof(const THD *thd) {
  const auto &attrs = thd->m_connection_attributes;
  const auto *pos = reinterpret_cast<const uchar *>(attrs.data());
  size_t remaining = attrs.size();
  auto read_string = [&](std::string_view *out) {
    size_t length;
    if (net_field_length_checked(&pos, &remaining, &length) ||
        length > remaining)
      return false;
    *out = std::string_view(reinterpret_cast<const char *>(pos), length);
    pos += length;
    remaining -= length;
    return true;
  };

  std::string_view name, version;
  while (remaining != 0) {
    std::string_view key, value;
    if (!read_string(&key) || !read_string(&value)) return false;
    if (key == "_client_name") name = value;
    if (key == "_client_version") version = value;
  }
  if (name != "MySQL Connector/J" || version.empty()) return false;
  const uint id = My_server_version::version_string_to_id(std::string(version));
  return id != 0 && id < My_server_version::encode_version(9, 5, 0);
}

// TODO: extract Result_convertor for converting from QueryResult to item_list
bool duckdb_send_result(THD *thd, duckdb::QueryResult &result) {
  if (result.statement_type == duckdb::StatementType::EXPLAIN_STATEMENT) {
    thd->status_var.com_duckdb_explain++;
    return duckdb_send_explain_result(thd, result);
  }

  DEBUG_SYNC(thd, "wait_duckdb_send_result");
  mem_root_deque<Item *> visible_field_list(thd->mem_root);
  mem_root_deque<Item *> *field_list = nullptr;

  std::vector<result_template> mysql_data_types;

  Query_expression *unit = thd->lex->unit;
  /**
    Depending on the sql type, we need to get field_list from three different
    places.
    1. Simple query without any set operatoin
    2. There is a set operation in SQL and a temporary table needs to be
    materialized, such as union.
    3. There is a set operation in SQL and it can be executed in streaming mode.
  */
  if (unit->is_simple())
    field_list = &(down_cast<Query_block *>(unit->query_term()))->fields;
  else if (unit->set_operation()->is_materialized())
    field_list = &(unit->query_term()->query_block()->fields);
  else
    field_list = unit->query_term()->fields();
  for (Item *item : VisibleFields(*field_list)) {
    visible_field_list.push_back(item);
    mysql_data_types.push_back(
        result_template{item->data_type(), item->unsigned_flag, item->decimals,
                        item->collation.collation});
  }

  if (mysql_data_types.size() != result.types.size()) {
    my_error(ER_DUCKDB_SEND_RESULT_ERROR, MYF(0),
             "DuckDB result column count differs from MySQL metadata");
    return true;
  }

  if (thd->send_result_metadata(visible_field_list,
                                Protocol::SEND_NUM_ROWS | Protocol::SEND_EOF))
    return true;

  std::unique_ptr<duckdb::DataChunk> data_chunk = fetch_duckdb_chunk(result);
  if (result.statement_type == duckdb::StatementType::INSERT_STATEMENT) {
    my_eof(thd);
    return false;
  }

  if ((!data_chunk || data_chunk->size() == 0) && thd->stmt_arena &&
      thd->stmt_arena->is_duckdb_cursor_disabled &&
      thd->variables.duckdb_psmt_cursor_send_extra_eof &&
      thd->get_protocol()->has_client_capability(CLIENT_DEPRECATE_EOF) &&
      needs_extra_cursor_eof(thd)) {
    if (thd->get_protocol()->send_eof(thd->server_status, 0)) return true;
    my_eof(thd);
    return false;
  }

  while (true) {
    if (!data_chunk || data_chunk->size() == 0) {
      my_eof(thd);
      return false;
    }
    assert(data_chunk->ColumnCount() == result.types.size());

    Protocol *protocol = thd->get_protocol();
    for (uint64_t row_index = 0; row_index < data_chunk->size(); row_index++) {
      DBUG_EXECUTE_IF("simulate_interrupt_duckdb_row", {
        sleep(1);
        row_index = 256;
      });
      if (thd->duckdb_context->get_connection().context->interrupted &&
          row_index % INTERRUPT_CHECK_ROW == 0) {
#ifndef NDEBUG
        fprintf(stderr, "Interrupt when fetching rows\n");
#endif
        throw duckdb::InterruptException();
      }

      protocol->start_row();
      auto abort_row =
          create_scope_guard([protocol] { protocol->abort_row(); });

      for (idx_t col = 0; col < data_chunk->ColumnCount(); ++col) {
        const auto &mysql_type = mysql_data_types[col];
        auto value = data_chunk->GetValue(col, row_index);
        bool store_error = false;
        if (value.IsNull()) {
          store_error = protocol->store_null();
        } else {
          switch (mysql_type.type) {
            case MYSQL_TYPE_TINY_BLOB:
            case MYSQL_TYPE_MEDIUM_BLOB:
            case MYSQL_TYPE_LONG_BLOB:
            case MYSQL_TYPE_BLOB:
            case MYSQL_TYPE_GEOMETRY:
            case MYSQL_TYPE_BIT:
            case MYSQL_TYPE_VARCHAR:
            case MYSQL_TYPE_VAR_STRING:
            case MYSQL_TYPE_STRING: {
              if (mysql_type.cs != &my_charset_bin) {
                auto str = value.GetValue<duckdb::string>();
                auto varchar = str.c_str();
                auto varchar_len = str.size();

                /* DuckDB store latin1 column's data as utf8mb4. */
                if (strcmp(mysql_type.cs->csname, "latin1") == 0) {
                  const CHARSET_INFO *utf8mb4_cs =
                      myduck::get_utf8mb4_charset_for_latin1(mysql_type.cs);
                  /* Here we donot do the conversion, but use utf8mb4 as input.
                  protocol will convert to character_set_result if need. */
                  store_error =
                      protocol->store_string(varchar, varchar_len, utf8mb4_cs);
                } else {
                  store_error = protocol->store_string(varchar, varchar_len,
                                                       mysql_type.cs);
                }
              } else {
                auto str = value.GetValueUnsafe<duckdb::string>();
                auto varchar = str.c_str();
                auto varchar_len = str.size();
                if (value.type().id() == duckdb::LogicalTypeId::BIT) {
                  auto padding = *(reinterpret_cast<const uint8_t *>(varchar));
                  str[1] = str[1] & ((1 << (8 - padding)) - 1);
                  varchar = str.c_str() + 1;
                  varchar_len -= 1;
                }
                store_error = protocol->store_string(varchar, varchar_len,
                                                     &my_charset_bin);
              }
              break;
            }
            case MYSQL_TYPE_JSON:
            case MYSQL_TYPE_NULL:
            case MYSQL_TYPE_BOOL:
            case MYSQL_TYPE_INVALID:
            case MYSQL_TYPE_DECIMAL:
            case MYSQL_TYPE_ENUM:
            case MYSQL_TYPE_SET:
            case MYSQL_TYPE_NEWDECIMAL: {
              auto str = value.GetValue<duckdb::string>();
              auto varchar = str.c_str();
              auto varchar_len = str.size();
              store_error = protocol->store_string(varchar, varchar_len,
                                                   system_charset_info);
              break;
            }
            case MYSQL_TYPE_TINY: {
              int64_t v = value.GetValue<int64_t>();
              store_error = protocol->store_tiny(v);
              break;
            }
            case MYSQL_TYPE_YEAR:
            case MYSQL_TYPE_SHORT: {
              int64_t v = value.GetValue<int64_t>();
              store_error = protocol->store_short(v);
              break;
            }
            case MYSQL_TYPE_INT24:
            case MYSQL_TYPE_LONG: {
              int64_t v = value.GetValue<int64_t>();
              store_error = protocol->store_long(v);
              break;
            }
            case MYSQL_TYPE_LONGLONG: {
              int64_t v;
              if (mysql_type.is_unsigned) {
                v = value.GetValue<uint64_t>();
              } else {
                v = value.GetValue<int64_t>();
              }
              store_error = protocol->store_longlong(v, mysql_type.is_unsigned);
              break;
            }
            case MYSQL_TYPE_DATE: {
              MYSQL_TIME tm{};
              if (!convert_duckdb_date(value.GetValue<duckdb::date_t>(), &tm)) {
                push_warning_printf(thd, Sql_condition::SL_WARNING,
                                    ER_DATETIME_FUNCTION_OVERFLOW,
                                    ER_THD(thd, ER_DATETIME_FUNCTION_OVERFLOW),
                                    "datetime");
                store_error = protocol->store_null();
              } else {
                store_error =
                    protocol->store_date(Date_val(tm.year, tm.month, tm.day));
              }
              break;
            }
            case MYSQL_TYPE_FLOAT: {
              float v = value.GetValue<float>();
              store_error = protocol->store_float(v, mysql_type.decimals, 0);
              break;
            }
            case MYSQL_TYPE_DOUBLE: {
              double v = value.GetValue<double>();
              store_error = protocol->store_double(v, mysql_type.decimals, 0);
              break;
            }
            case MYSQL_TYPE_DATETIME: {
              Time_zone *time_zone =
                  (value.type().id() == duckdb::LogicalTypeId::TIMESTAMP_TZ)
                      ? thd->time_zone()
                      : my_tz_UTC;

              int64_t v = value.GetValue<int64_t>();
              MYSQL_TIME ltime;
              my_timeval tm;
              if (v < 0) {
                my_micro_time_to_timeval(0, &tm);
                time_zone->gmt_sec_to_TIME(&ltime, tm);

                Interval interval{};
                interval.neg = true;
                interval.second_part = -v;
                date_add_interval_with_warn(thd, &ltime, INTERVAL_MICROSECOND,
                                            interval);
              } else {
                my_micro_time_to_timeval(v, &tm);
                time_zone->gmt_sec_to_TIME(&ltime, tm);
              }
              store_error =
                  protocol->store_datetime(ltime, mysql_type.decimals);
              break;
            }
            case MYSQL_TYPE_TIMESTAMP: {
              int64_t v = value.GetValue<int64_t>();
              MYSQL_TIME ltime;
              my_timeval tm;
              my_micro_time_to_timeval(v, &tm);
              thd->time_zone()->gmt_sec_to_TIME(&ltime, tm);
              store_error =
                  protocol->store_datetime(ltime, mysql_type.decimals);
              break;
            }
            case MYSQL_TYPE_TIME: {
              const auto time_value =
                  value.type().id() == duckdb::LogicalTypeId::TIME
                      ? value
                      : value.CastAs(*thd->get_duckdb_context()
                                          ->get_connection()
                                          .context,
                                     duckdb::LogicalType::TIME);
              int64_t v = time_value.GetValue<int64_t>();
              bool negative = v < 0;
              if (negative) v = -v;
              MYSQL_TIME ltime;
              ltime.second_part = v % 1000000;
              v /= 1000000;
              ltime.second = v % 60;
              v /= 60;
              ltime.minute = v % 60;
              v /= 60;
              ltime.hour = v;
              ltime.year = ltime.month = ltime.day = 0;
              ltime.neg = negative;
              ltime.time_zone_displacement = 0;
              ltime.time_type = MYSQL_TIMESTAMP_TIME;
              store_error =
                  protocol->store_time(Time_val(ltime), mysql_type.decimals);
              break;
            }
            default:
              my_error(ER_DUCKDB_SEND_RESULT_ERROR, MYF(0),
                       "Unsupported MySQL result column type");
              return true;
          }
        }
        if (store_error || thd->is_error()) return true;
      }
      DBUG_EXECUTE_IF("duckdb_fail_send_row", { return true; });
      abort_row.release();
      thd->inc_sent_row_count(1);
      if (protocol->end_row()) return true;
    }

    DBUG_EXECUTE_IF("simulate_interrupt_duckdb_chunk", { sleep(1); });
    if (thd->duckdb_context->get_connection().context->interrupted) {
#ifndef NDEBUG
      fprintf(stderr, "Interrupt when fetching chunks\n");
#endif
      throw duckdb::InterruptException();
    }
    data_chunk = fetch_duckdb_chunk(result);
  }
}

std::string BytesToHumanReadableString(uint64_t bytes, uint64_t multiplier) {
  std::string str =
      duckdb::StringUtil::BytesToHumanReadableString(bytes, multiplier);
  str.erase(std::remove(str.begin(), str.end(), ' '), str.end());
  return str;
}
}  // namespace myduck
