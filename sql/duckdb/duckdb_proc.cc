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

#include "sql/duckdb/duckdb_proc.h"
#include "sql/auth/auth_acls.h"
#include "sql/duckdb/duckdb_query.h"
#include "sql/protocol.h"
#include "sql/sql_lex.h"
#include "sql/sql_prepare.h"
#include "sql/strfunc.h"

namespace myduck {

/** Uniform schema name for duckdb procedures */
const LEX_CSTRING DUCKDB_PROC_SCHEMA = {STRING_WITH_LEN("dbms_duckdb")};

/**
 Singleton instance for dbms_duckdb.query().
*/
im::Proc *Duckdb_proc_query::instance() {
  static im::Proc *proc = new Duckdb_proc_query();
  return proc;
}

/**
  Create the SQL command for dbms_duckdb.query().
*/
Sql_cmd *Duckdb_proc_query::evoke_cmd(THD *thd,
                                      mem_root_deque<Item *> *list) const {
  return new (thd->mem_root) Sql_cmd_type(thd, list, this);
}

bool Sql_cmd_duckdb_query::pc_execute(THD *thd) {
  // Evaluate once. A string expression can be NULL at execution time.
  char buffer[1024];
  String scratch(buffer, sizeof(buffer), system_charset_info);
  String *input = (*m_list)[0]->val_str(&scratch);
  if (input == nullptr) {
    if (!thd->is_error())
      my_error(ER_NATIVE_PROC_PARAMETER_MISMATCH, MYF(0),
               m_proc->qname().c_str(), 1);
    return true;
  }

  try {
    auto res =
        duckdb_query(thd, std::string(input->ptr(), input->length()), false);
    if (res->type == duckdb::QueryResultType::STREAM_RESULT)
      res = res->Cast<duckdb::StreamQueryResult>().Materialize();
    // Preserve the administrative interface: backend SQL errors are returned
    // in the same text column as successful DuckDB results.
    const std::string result = res->ToString();
    if (m_proc->send_result_metadata(thd)) return true;
    Protocol *protocol = thd->get_protocol();
    protocol->start_row();
    if (protocol->store_string(result.data(), result.size(),
                               system_charset_info)) {
      protocol->abort_row();
      return true;
    }
    thd->inc_sent_row_count(1);
    return protocol->end_row();
  } catch (const std::exception &ex) {
    if (!thd->is_error()) {
      const duckdb::ErrorData detail(ex);
      my_error(ER_DUCKDB_CLIENT, MYF(0), detail.RawMessage().c_str());
    }
    return true;
  }
}

void Sql_cmd_duckdb_query::send_result(THD *thd, bool error) {
  if (!error) my_eof(thd);
}

}  // namespace myduck
