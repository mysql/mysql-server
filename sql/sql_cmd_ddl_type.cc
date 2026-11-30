/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is designed to work with certain software (including
   but not limited to OpenSSL) that is licensed under separate terms,
   as designated in a particular file or component or in included license
   documentation.  The authors of MySQL hereby grant you an additional
   permission to link the program and your derivative works with the
   separately licensed software that they have either included with
   the program or referenced in the documentation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include "sql/sql_cmd_ddl_type.h"
#include "sql/create_field.h"
#include "sql/dd/cache/dictionary_client.h"  // Dictionary_client
#include "sql/dd/dd_udt_method.h"
#include "sql/dd/dd_udt_parameter.h"
#include "sql/dd/dd_udt_type.h"
#include "sql/dd/types/udt_method.h"
#include "sql/mysqld.h"  // lower_case_table_names
#include "sql/parse_tree_column_attrs.h"
#include "sql/sql_lex.h"
#include "sql/transaction.h"
#include "sql/warn_not_implemented.h"

bool Sql_cmd_ddl_type::use_default_db(THD *thd) {
  if (m_type_ident->db.length == 0) {
    m_type_ident->db = thd->db();

    if (m_type_ident->db.length == 0) {
      my_error(ER_NO_DB_ERROR, MYF(0));
      return true;
    }
  }

  return false;
}

bool Sql_cmd_ddl_type::check_privileges(THD * /* thd */) {
  // TODO:
  // - check CREATE TYPE privilege on DB.TYPE
  // - check ALTER TYPE privilege on DB.TYPE
  // - check DROP TYPE privilege on DB.TYPE

  return false;
}

bool Sql_cmd_ddl_type::acquire_mdl_schema(THD *thd) {
  const char *db_name = m_type_ident->db.str;

  assert(db_name != nullptr);

  // MDL LOCK (SCHEMA)

  /*
    When creating the schema, we must lock the schema name without case (for
    correct MDL locking) when l_c_t_n == 2.
  */
  char name_buf[NAME_LEN + 1];
  const char *lock_db_name = db_name;
  if (lower_case_table_names == 2) {
    my_stpcpy(name_buf, db_name);
    my_casedn_str(&my_charset_utf8mb3_tolower_ci, name_buf);
    lock_db_name = name_buf;
  }

  if (lock_schema_name(thd, lock_db_name)) {
    return true;
  }

  return false;
}

bool Sql_cmd_ddl_type::acquire_mdl_type(THD *thd) {
  const char *db_name = m_type_ident->db.str;
  const char *type_name = m_type_ident->type.str;

  MDL_request mdl_request;
  MDL_REQUEST_INIT(&mdl_request, MDL_key::UDT_TYPE, db_name, type_name,
                   MDL_EXCLUSIVE, MDL_TRANSACTION);

  /*
    Acquire the lock request created above, and check if
    acquisition fails (e.g. timeout or deadlock).
  */
  if (thd->mdl_context.acquire_lock(&mdl_request,
                                    thd->variables.lock_wait_timeout)) {
    assert(thd->is_system_thread() || thd->killed || thd->is_error());
    return true;
  }

  return false;
}

const dd::Schema *Sql_cmd_ddl_type::acquire_dd_schema(THD *thd) {
  const dd::Schema *schema{nullptr};

  dd::cache::Dictionary_client &dc = *thd->dd_client();
  dd::String_type schema_name{m_type_ident->db.str};
  if (dc.acquire(schema_name, &schema)) {
    return nullptr;
  }

  return schema;
}

const dd::UDT_Type *Sql_cmd_ddl_type::acquire_dd_type(THD *thd) {
  const dd::UDT_Type *udt{nullptr};

  dd::cache::Dictionary_client &dc = *thd->dd_client();
  dd::String_type schema_name{m_type_ident->db.str};
  dd::String_type type_name{m_type_ident->type.str};
  if (dc.acquire(schema_name, type_name, &udt)) {
    return nullptr;
  }

  return udt;
}

dd::UDT_Type *Sql_cmd_ddl_type::acquire_for_modification_dd_type(THD *thd) {
  dd::UDT_Type *udt{nullptr};

  dd::cache::Dictionary_client &dc = *thd->dd_client();
  dd::String_type schema_name{m_type_ident->db.str};
  dd::String_type type_name{m_type_ident->type.str};
  if (dc.acquire_for_modification(schema_name, type_name, &udt)) {
    return nullptr;
  }

  return udt;
}

const dd::UDT_Method *Sql_cmd_ddl_type::acquire_dd_method(
    THD *thd, const dd::UDT_Type *udt_type, const char *name) {
  dd::String_type method_name{name};
  dd::UDT_Method::Name_key method_key;
  dd::UDT_Method::update_name_key(&method_key, udt_type->id(), method_name);

  const dd::UDT_Method *udt_method{nullptr};
  dd::cache::Dictionary_client &dc = *thd->dd_client();
  if (dc.acquire(method_key, &udt_method)) {
    return nullptr;
  }

  return udt_method;
}

bool Sql_cmd_ddl_type::execute_add_method(
    THD *thd, const dd::UDT_Type *udt_type,
    const PT_type_add_method_def *method_def) {
  enum_method_call_option call_option = method_def->m_option;
  dd::String_type method_name(method_def->m_method_name.str);
  dd::String_type method_specific_name;

  auto is_determnistic = method_def->m_characteristics->m_deterministic;
  auto sql_data_access = method_def->m_characteristics->m_sql_data_access;
  bool is_null_call = (method_def->m_characteristics->m_null_call_option ==
                       enum_null_call_option::NULL_ON_NULL_INPUT);

  if (method_def->m_method_specific_name.length != 0) {
    method_specific_name = method_def->m_method_specific_name.str;
  } else {
    method_specific_name = method_def->m_method_name.str;
  }

  if (create_udt_method(thd, *udt_type, call_option, method_name,
                        method_specific_name, is_determnistic, sql_data_access,
                        is_null_call)) {
    return true;
  }

  const dd::UDT_Method *udt_method;
  const char *method_specific_name_str = method_specific_name.c_str();
  udt_method = acquire_dd_method(thd, udt_type, method_specific_name_str);

  if (method_def->m_parameters != nullptr) {
    size_t ordinal_position = 0;
    for (const auto *parameter_def : *method_def->m_parameters) {
      ordinal_position++;
      if (execute_add_method_parameter(thd, udt_method, parameter_def,
                                       ordinal_position)) {
        return true;
      }
    }
  }

  return false;
}

bool Sql_cmd_ddl_type::execute_add_method_parameter(
    THD *thd, const dd::UDT_Method *udt_method,
    const PT_method_parameter_def *parameter_def, size_t ordinal_position) {
  WARN_NOT_IMPLEMENTED(thd, "Sql_cmd_ddl_type::execute_add_method_parameter()");

  const char *method_name = udt_method->specific_name().c_str();
  const char *parameter_name = parameter_def->m_parameter_name.str;
  char default_name[80];

  if (parameter_name == nullptr) {
    snprintf(default_name, sizeof(default_name), "p%ld", ordinal_position);
    parameter_name = default_name;
  }

  bool exists{false};

  if (udt_parameter_exists(thd, *udt_method, parameter_name, &exists)) {
    return true;
  }

  if (exists) {
    my_error(ER_UDT_PARAMETER_EXISTS, MYF(0), method_name, parameter_name);
    return true;
  }

  if (create_udt_parameter(thd, *udt_method, parameter_name,
                           ordinal_position)) {
    return true;
  }

  return false;
}

bool Sql_cmd_create_type::execute(THD *thd) {
#ifdef WITH_EXPERIMENTAL_UDT
  WARN_NOT_IMPLEMENTED(thd, "Sql_cmd_create_type::execute()");

  if (use_default_db(thd)) {
    return true;
  }

  if (check_privileges(thd)) {
    return true;
  }

  if (acquire_mdl_schema(thd)) {
    return true;
  }

  if (acquire_mdl_type(thd)) {
    return true;
  }

  auto *dc = thd->dd_client();
  const dd::cache::Dictionary_client::Auto_releaser releaser(dc);
  const char *db_name = m_type_ident->db.str;
  const char *type_name = m_type_ident->type.str;

  const dd::Schema *schema = acquire_dd_schema(thd);
  if (schema == nullptr) {
    my_error(ER_NO_SUCH_DB, MYF(0), db_name);
    return true;
  }

  // CREATE TYPE

  bool exists;
  if (dd::udt_type_exists(thd->dd_client(), db_name, type_name, &exists)) {
    return true;
  }

  if (exists) {
    my_error(ER_UDT_TYPE_EXISTS, MYF(0), db_name, type_name);
    return true;
  }

  TypeDescriptor td;
  td.m_type = m_type->type;
  td.m_type_flags = m_type->get_type_flags();
  td.m_length_specified = m_type->get_length() != nullptr;
  td.m_length = m_type->get_length_as_size_t();
  td.m_dec_specified = m_type->get_dec() != nullptr;
  td.m_dec = m_type->get_dec_as_size_t();
  td.m_charset = m_type->get_charset();
  td.m_has_explicit_collation = false;  // FIXME PT_Type

  if (dd::create_udt_type(thd, *schema, type_name, td)) {
    return true;
  }

  const dd::UDT_Type *udt_type = nullptr;
  dd::String_type type_name_str(type_name);
  dd::UDT_Type::Name_key type_key;
  dd::UDT_Type::update_name_key(&type_key, schema->id(), type_name_str);
  if (dc->acquire(type_key, &udt_type)) {
    return true;
  }

  if (m_methods != nullptr) {
    for (const auto *method_def : *m_methods) {
      if (execute_add_method(thd, udt_type, method_def)) {
        return true;
      }
    }
  }

  if (trans_commit_stmt(thd) || trans_commit(thd)) {
    return true;
  }

  my_ok(thd);
  return false;
#else
  my_error(ER_NOT_SUPPORTED_YET, MYF(0), "CREATE TYPE");
  return true;
#endif
}

bool Sql_cmd_alter_type::execute(THD *thd) {
#ifdef WITH_EXPERIMENTAL_UDT
  if (use_default_db(thd)) {
    return true;
  }

  if (check_privileges(thd)) {
    return true;
  }

  if (acquire_mdl_schema(thd)) {
    return true;
  }

  if (acquire_mdl_type(thd)) {
    return true;
  }

  auto *dc = thd->dd_client();
  const dd::cache::Dictionary_client::Auto_releaser releaser(dc);
  const char *db_name = m_type_ident->db.str;
  const char *type_name = m_type_ident->type.str;

  const dd::Schema *schema = acquire_dd_schema(thd);
  if (schema == nullptr) {
    my_error(ER_NO_SUCH_DB, MYF(0), db_name);
    return true;
  }

  const dd::UDT_Type *udt = acquire_dd_type(thd);
  if (udt == nullptr) {
    my_error(ER_NO_SUCH_UDT_TYPE, MYF(0), db_name, type_name);
    return true;
  }

  // ALTER TYPE

  if (m_add_method_def != nullptr) {
    if (execute_add_method(thd, udt, m_add_method_def)) {
      return true;
    }
  }

  if (m_drop_method_def != nullptr) {
    if (execute_drop_method(thd, udt, m_drop_method_def)) {
      return true;
    }
  }

  if (trans_commit_stmt(thd) || trans_commit(thd)) {
    return true;
  }

  my_ok(thd);
  return false;
#else
  my_error(ER_NOT_SUPPORTED_YET, MYF(0), "ALTER TYPE");
  return true;
#endif
}

bool Sql_cmd_alter_type::execute_drop_method(
    THD *thd, const dd::UDT_Type *udt_type,
    PT_type_drop_method_def *method_def) {
  const char *type_name = udt_type->name().c_str();
  const char *method_name = method_def->m_method_name.str;

  const dd::UDT_Method *udt_method =
      acquire_dd_method(thd, udt_type, method_name);
  if (udt_method == nullptr) {
    my_error(ER_NO_SUCH_UDT_METHOD, MYF(0), type_name, method_name);
    return true;
  }

  if (udt_method->id() == udt_type->ordering_method_id()) {
    my_error(ER_UDT_ORDERING_METHOD_USED, MYF(0), type_name, method_name);
    return true;
  }

  if (drop_udt_method(thd, *udt_method)) {
    return true;
  }

  return false;
}

bool Sql_cmd_drop_type::execute(THD *thd) {
#ifdef WITH_EXPERIMENTAL_UDT
  WARN_NOT_IMPLEMENTED(thd, "Sql_cmd_drop_type::execute()");

  if (use_default_db(thd)) {
    return true;
  }

  if (check_privileges(thd)) {
    return true;
  }

  if (acquire_mdl_schema(thd)) {
    return true;
  }

  if (acquire_mdl_type(thd)) {
    return true;
  }

  const dd::cache::Dictionary_client::Auto_releaser releaser(thd->dd_client());
  const char *db_name = m_type_ident->db.str;
  const char *type_name = m_type_ident->type.str;

  const dd::Schema *schema = acquire_dd_schema(thd);
  if (schema == nullptr) {
    my_error(ER_NO_SUCH_DB, MYF(0), db_name);
    return true;
  }

  const dd::UDT_Type *udt = acquire_dd_type(thd);

  if ((udt == nullptr) && !m_if_exists) {
    my_error(ER_NO_SUCH_UDT_TYPE, MYF(0), db_name, type_name);
    return true;
  }

  if (udt != nullptr) {
    if (dd::drop_udt_type(thd, *udt)) {
      return true;
    }
  }

  if (trans_commit_stmt(thd) || trans_commit(thd)) {
    return true;
  }

  my_ok(thd);
  return false;
#else
  my_error(ER_NOT_SUPPORTED_YET, MYF(0), "DROP TYPE");
  return true;
#endif
}

bool Sql_cmd_create_cast::execute(THD * /* thd */) {
  my_error(ER_NOT_SUPPORTED_YET, MYF(0), "CREATE CAST");
  return true;
}

bool Sql_cmd_drop_cast::execute(THD * /* thd */) {
  my_error(ER_NOT_SUPPORTED_YET, MYF(0), "DROP CAST");
  return true;
}

bool Sql_cmd_create_ordering::execute(THD *thd) {
#ifdef WITH_EXPERIMENTAL_UDT
  if (use_default_db(thd)) {
    return true;
  }

  if (check_privileges(thd)) {
    return true;
  }

  if (acquire_mdl_schema(thd)) {
    return true;
  }

  if (acquire_mdl_type(thd)) {
    return true;
  }

  auto *dc = thd->dd_client();
  const dd::cache::Dictionary_client::Auto_releaser releaser(dc);
  const char *db_name = m_type_ident->db.str;
  const char *type_name = m_type_ident->type.str;

  const dd::Schema *schema = acquire_dd_schema(thd);
  if (schema == nullptr) {
    my_error(ER_NO_SUCH_DB, MYF(0), db_name);
    return true;
  }

  dd::UDT_Type *udt_type = acquire_for_modification_dd_type(thd);
  if (udt_type == nullptr) {
    my_error(ER_NO_SUCH_UDT_TYPE, MYF(0), db_name, type_name);
    return true;
  }

  // CREATE ORDERING

  if (udt_type->get_ordering_form() != enum_ordering_form::NO_ORDER) {
    my_error(ER_UDT_ORDERING_EXISTS, MYF(0), db_name, type_name);
    return true;
  }

  // Find the ordering method
  const char *method_name = m_method_name;

  const dd::UDT_Method *udt_method =
      acquire_dd_method(thd, udt_type, method_name);
  if (udt_method == nullptr) {
    my_error(ER_NO_SUCH_UDT_METHOD, MYF(0), type_name, method_name);
    return true;
  }

  udt_type->set_ordering_form(m_ordering_form);
  udt_type->set_ordering_category(m_ordering_category);
  udt_type->set_ordering_method_id(udt_method->id());

  if (dc->update(udt_type)) {
    return true;
  }

  if (trans_commit_stmt(thd) || trans_commit(thd)) {
    return true;
  }

  my_ok(thd);
  return false;
#else
  my_error(ER_NOT_SUPPORTED_YET, MYF(0), "CREATE ORDERING");
  return true;
#endif
}

bool Sql_cmd_drop_ordering::execute(THD *thd) {
#ifdef WITH_EXPERIMENTAL_UDT
  if (use_default_db(thd)) {
    return true;
  }

  if (check_privileges(thd)) {
    return true;
  }

  if (acquire_mdl_schema(thd)) {
    return true;
  }

  if (acquire_mdl_type(thd)) {
    return true;
  }

  auto *dc = thd->dd_client();
  const dd::cache::Dictionary_client::Auto_releaser releaser(dc);
  const char *db_name = m_type_ident->db.str;
  const char *type_name = m_type_ident->type.str;

  const dd::Schema *schema = acquire_dd_schema(thd);
  if (schema == nullptr) {
    my_error(ER_NO_SUCH_DB, MYF(0), db_name);
    return true;
  }

  dd::UDT_Type *udt_type = acquire_for_modification_dd_type(thd);
  if (udt_type == nullptr) {
    my_error(ER_NO_SUCH_UDT_TYPE, MYF(0), db_name, type_name);
    return true;
  }

  // DROP ORDERING

  if (udt_type->get_ordering_form() == enum_ordering_form::NO_ORDER) {
    my_error(ER_NO_SUCH_UDT_ORDERING, MYF(0), db_name, type_name);
    return true;
  }

  udt_type->set_ordering_form(NO_ORDER);
  udt_type->set_ordering_category(NO_CATEGORY);
  udt_type->set_ordering_method_id(dd::INVALID_OBJECT_ID);

  if (dc->update(udt_type)) {
    return true;
  }

  if (trans_commit_stmt(thd) || trans_commit(thd)) {
    return true;
  }

  my_ok(thd);
  return false;
#else
  my_error(ER_NOT_SUPPORTED_YET, MYF(0), "DROP ORDERING");
  return true;
#endif
}
