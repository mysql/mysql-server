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

/**
  @file

  Extends the binlog code for AliSQL
*/

#include "sql/binlog_ext.h"

#include <cerrno>

#include "my_dir.h"
#include "mysql/psi/mysql_file.h"
#include "sql/duckdb/duckdb_config.h"
#include "sql/duckdb/duckdb_context.h"
#include "sql/duckdb/duckdb_query.h"
#include "sql/duckdb/duckdb_sql_quote.h"

Binlog_ext mysql_bin_log_ext;

void Binlog_ext::init() {
  m_log_num = 0;
  open_binlog_file();
}

bool Binlog_ext::open_binlog_file() {
  /* m_log_num is stored in big-endian  */
  int4store(reinterpret_cast<uchar *>(&m_log_num),
            static_cast<uint>(atoi(fn_ext(mysql_bin_log.get_log_fname()) + 1)));
  m_log_name =
      mysql_bin_log.log_file_name + dirname_length(mysql_bin_log.log_file_name);
  return false;
}

static std::string binlog_position_insert(const char *name, my_off_t position) {
  return "INSERT INTO mysql.duckdb_binlog_position VALUES(" +
         myduck::quote_duckdb_string(name) + ", " + std::to_string(position) +
         ")";
}

bool Binlog_ext::duckdb_commit(THD *thd) {
  DBUG_TRACE;
  my_off_t total_bytes = 0;
  bool do_rotate = false;
  bool error = false;

  thd->get_transaction()->m_flags.run_hooks = false;

  DBUG_EXECUTE_IF("crash_commit_before_log", DBUG_SUICIDE(););

  mysql_mutex_lock(&mysql_bin_log.LOCK_log);
  // used for truncate binlog if error happens
  my_off_t before_pos = mysql_bin_log.m_binlog_file->position();

  mysql_bin_log.assign_automatic_gtids_to_flush_group(thd);
  {
    std::pair<int, my_off_t> result = mysql_bin_log.flush_thread_caches(thd);
    error = result.first;
    total_bytes = result.second;
  }

  if (error == 0 && total_bytes > 0) {
    my_off_t flush_end_pos;
    error = mysql_bin_log.flush_cache_to_file(&flush_end_pos);
  }

  if (error == 0 && total_bytes > 0) {
    std::pair<bool, bool> result = mysql_bin_log.sync_binlog_file(false);
    error = result.first;
  }

  if (error) {
    mysql_bin_log.handle_binlog_flush_or_sync_error(
        thd, false /* need_lock_log */,
        (thd->commit_error == THD::CE_FLUSH_GNO_EXHAUSTED_ERROR)
            ? ER_THD(thd, ER_GNO_EXHAUSTED)
            : nullptr);
  }
  DBUG_EXECUTE_IF("crash_after_binlog_sync", DBUG_SUICIDE(););
  DEBUG_SYNC(thd, "after_binlog_sync");

  /*
    For the case DuckDB engine does not envovled into the transaction,
    A duckdb transaction should be started and the handlerton is registered
    to Server layer here for updating duckdb_binlog_position table.
  */

  auto duckdb_ctx = thd->get_duckdb_context();
  if (!duckdb_ctx->has_transaction() && duckdb_ctx->duckdb_trans_begin()) {
    thd->commit_error = THD::CE_COMMIT_ERROR;
  } else {
    if (thd->get_transaction()->is_active(Transaction_ctx::SESSION)) {
      trans_register_ha(thd, true, myduck_hton, nullptr);
    } else if (thd->get_transaction()->is_active(Transaction_ctx::STMT)) {
      /*
        If a SQL does nothing(e.g ALTER TABLE t1), it even doesn't open the
        table. It will be the status that both transaction and stmt is not
        active. In this case, ha_commit_trans will not be called.
        tc_log->commit is called directly. It should not be registered
        in this case.
      */
      trans_register_ha(thd, false, myduck_hton, nullptr);
    }

    auto query_res = myduck::duckdb_query(
        thd,
        binlog_position_insert(
            m_log_name, mysql_bin_log.m_binlog_file->get_real_file_size()),
        false);

    // For the case SQL does nothing, commit DuckDB Engine here.
    if (!query_res->HasError() &&
        !thd->get_transaction()->is_active(Transaction_ctx::SESSION) &&
        !thd->get_transaction()->is_active(Transaction_ctx::STMT)) {
      query_res = myduck::duckdb_query(thd, "COMMIT", false);
      DBUG_EXECUTE_IF("crash_after_duckdb_commit", DBUG_SUICIDE(););
    }

    if (query_res->HasError()) {
      thd->commit_error = THD::CE_COMMIT_ERROR;
      my_error(ER_DUCKDB_COMMIT_ERROR, MYF(0), query_res->GetError().c_str());
    }
  }

  if (thd->commit_error == THD::CE_NONE) {
    mysql_bin_log.finish_transaction_in_engines(
        thd, thd->get_transaction()->m_flags.real_commit, false);
  }

  // finish_transaction_in_engines may return CE_COMMIT_ERROR
  if (thd->commit_error == THD::CE_COMMIT_ERROR) {
    bool truncate_failed = mysql_bin_log.m_binlog_file->truncate(before_pos);
    DBUG_EXECUTE_IF("duckdb_fail_binlog_truncate", { truncate_failed = true; });
    (void)mysql_bin_log.finish_commit(thd);
    if (truncate_failed) {
      // A subsequent group must never append to an untrusted binlog tail.
      mysql_bin_log.handle_binlog_flush_or_sync_error(
          thd, false /* LOCK_log is held */,
          "Could not truncate the binary log after a DuckDB commit failure.");
    }
    mysql_mutex_unlock(&mysql_bin_log.LOCK_log);

    return true;
  }

  mysql_bin_log.update_binlog_end_pos();

  do_rotate = (mysql_bin_log.m_binlog_file->get_real_file_size() >=
               (my_off_t)mysql_bin_log.max_size);
  (void)mysql_bin_log.finish_commit(thd);
  mysql_mutex_unlock(&mysql_bin_log.LOCK_log);

  /*
   If we need to rotate, we do it without commit error.
   Otherwise the thd->commit_error will be possibly reset.
  */
  if (DBUG_EVALUATE_IF("force_rotate", 1, 0) ||
      (do_rotate && thd->commit_error == THD::CE_NONE)) {
    bool check_purge = false;
    mysql_mutex_lock(&mysql_bin_log.LOCK_log);
    /*
      The transaction has committed, thus we ignore rotation error
      here. The server will crash if any severe error happens during
      rotation.
    */
    (void)mysql_bin_log.rotate(false, &check_purge);
    mysql_mutex_unlock(&mysql_bin_log.LOCK_log);

    if (check_purge) mysql_bin_log.auto_purge();
  }
  return false;
}

bool Binlog_ext::duckdb_binlog_rotate() {
  if (!myduck::global_mode_on()) return false;

  // Old positions are keyed by file. Failure to prune them need not stop
  // rotation.
  auto query_res =
      myduck::duckdb_query("TRUNCATE TABLE mysql.duckdb_binlog_position");
  if (query_res->HasError())
    LogErr(WARNING_LEVEL, ER_DUCKDB, query_res->GetError().c_str());

  DBUG_EXECUTE_IF("crash_during_duckdb_binlog_rotate", DBUG_SUICIDE(););

  query_res = myduck::duckdb_query(binlog_position_insert(
      m_log_name, mysql_bin_log.m_binlog_file->get_real_file_size()));
  if (query_res->HasError())
    LogErr(ERROR_LEVEL, ER_DUCKDB, query_res->GetError().c_str());

  return DBUG_EVALUATE_IF("simulate_duckdb_binlog_roate_error", true,
                          query_res->HasError());
}

bool Binlog_ext::duckdb_binlog_init() {
  using namespace myduck;
  std::string query =
      "SELECT 1 FROM information_schema.tables "
      "WHERE table_schema = 'mysql' AND table_name = 'duckdb_binlog_position'";
  auto res = duckdb_query(query);
  if (res->HasError()) {
    LogErr(ERROR_LEVEL, ER_DUCKDB, res->GetError().c_str());
    return true;
  }

  if (res->RowCount() > 0) return false;

  LogErr(INFORMATION_LEVEL, ER_DUCKDB, "Create duckdb_binlog_position table");

  query = "CREATE SCHEMA IF NOT EXISTS mysql";
  res = duckdb_query(query);
  if (res->HasError()) goto err;

  query =
      "CREATE TABLE mysql.duckdb_binlog_position("
      "  file VARCHAR(128) NOT NULL,"
      "  position BIGINT NOT NULL)";
  res = duckdb_query(query);
  if (res->HasError()) goto err;

  return false;
err:
  LogErr(ERROR_LEVEL, ER_DUCKDB, res->GetError().c_str());
  return true;
}

bool Binlog_ext::duckdb_recover(const char *log_name) {
  Binlog_file_reader binlog_file_reader(opt_source_verify_checksum);
  if (binlog_file_reader.open(log_name)) {
    LogErr(ERROR_LEVEL, ER_BINLOG_FILE_OPEN_FAILED,
           binlog_file_reader.get_error_str());
    return true;
  }

  if (!mysql_bin_log.read_binlog_in_use_flag(binlog_file_reader)) return false;

  const std::string stmt =
      "SELECT max(position) FROM mysql.duckdb_binlog_position WHERE file = " +
      myduck::quote_duckdb_string(log_name + dirname_length(log_name));
  auto res = myduck::duckdb_query(stmt);
  if (res->HasError()) {
    LogErr(ERROR_LEVEL, ER_DUCKDB, res->GetError().c_str());
    return true;
  }
  if (res->RowCount() == 0 || res->GetValue(0, 0).IsNull()) return false;
  const auto pos = res->GetValue<int64_t>(0, 0);
  if (pos == 0) return false;

  // Positions include the encryption header. Compare against the physical
  // file size, since truncate() would otherwise also extend a shorter log.
  MY_STAT info;
  if (!mysql_file_stat(mysql_bin_log.m_key_file_log, log_name, &info,
                       MYF(MY_WME)))
    return true;
  if (pos < BIN_LOG_HEADER_SIZE || pos > info.st_size) {
    LogErr(ERROR_LEVEL, ER_DUCKDB,
           "Stored DuckDB recovery position is outside the binary log");
    return true;
  }
  if (pos == info.st_size) return false;
  if (truncate(log_name, pos) != 0) {
    const int error = errno;
    const std::string message = "Could not truncate binary log " +
                                std::string(log_name) + " at position " +
                                std::to_string(pos) + " (errno " +
                                std::to_string(error) + ")";
    LogErr(ERROR_LEVEL, ER_DUCKDB, message.c_str());
    return true;
  }
  std::ostringstream errmsg;
  errmsg << "Truncate last binlog file to position " << pos;
  LogErr(INFORMATION_LEVEL, ER_DUCKDB, errmsg.str().c_str());
  return false;
}

void trx_cache_write_event(THD *thd, Log_event *event) {
  binlog_cache_mngr *cache_mngr = thd_get_cache_mngr(thd);
  cache_mngr->trx_cache.write_event(event);
}
