/* Copyright (c) 2015, 2026, Oracle and/or its affiliates.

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

#include "sql/key_spec.h"

#include <stddef.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>

#include "my_dbug.h"
#include "my_inttypes.h"
#include "my_sys.h"
#include "mysql/strings/int2str.h"
#include "mysql/strings/m_ctype.h"
#include "mysql_com.h"
#include "mysqld_error.h"
#include "sql/create_field.h"                // Create_field
#include "sql/dd/cache/dictionary_client.h"  // dd::cache::Dictionary_client
#include "sql/dd/dd.h"                       // dd::get_dictionary
#include "sql/dd/dictionary.h"               // dd::Dictionary::check_dd...
#include "sql/dd/properties.h"
#include "sql/dd/types/index.h"          // dd::Index
#include "sql/dd/types/index_element.h"  // dd::Index_element
#include "sql/dd/types/table.h"          // dd::Table
#include "sql/derror.h"                  // ER_THD
#include "sql/item.h"                    // Item_field
#include "sql/item_func.h"               // Item_field
#include "sql/sql_class.h"               // THD
#include "sql/sql_parse.h"               // check_string_char_length
#include "sql/table.h"
#include "sql_lex.h"  // LEX

bool Vector_index_options::set_option(LEX_CSTRING name,
                                      std::optional<uint64_t> number,
                                      LEX_CSTRING text) {
  // SQL option names and enum values are ASCII. Compare with explicit lengths:
  // an embedded NUL must not turn an invalid string into a recognized value.
  const auto equals = [](LEX_CSTRING value, std::string_view expected) {
    if (value.length != expected.size()) return false;
    for (size_t i = 0; i < value.length; ++i) {
      char c = value.str[i];
      if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
      char e = expected[i];
      if (e >= 'A' && e <= 'Z') e += 'a' - 'A';
      if (c != e) return false;
    }
    return true;
  };
  const auto error = [](const char *detail) {
    my_error(ER_WRONG_USAGE, MYF(0), "vector index option", detail);
    return true;
  };
  const auto space = [](char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' ||
           c == '\v';
  };
  while (text.length && space(text.str[0])) {
    ++text.str;
    --text.length;
  }
  while (text.length && space(text.str[text.length - 1])) --text.length;
  if (equals(name, "lists")) {
    if (lists.has_value()) return error("duplicate lists");
    if (!number.has_value()) return error("lists requires an integer");
    lists = *number;
  } else if (equals(name, "distance")) {
    if (distance.has_value()) return error("duplicate distance");
    if (number.has_value()) return error("distance requires a name");
    for (const auto &[value, canonical] : vector_index_distance_names) {
      if (equals(text, canonical)) {
        distance = value;
        return false;
      }
    }
    return error("unknown distance");
  } else if (equals(name, "encoding")) {
    if (encoding.has_value()) return error("duplicate encoding");
    if (number.has_value()) return error("encoding requires a name");
    for (const auto &entry : vector_index_encoding_names) {
      if (equals(text, entry.canonical)) {
        encoding = entry.value;
        return false;
      }
    }
    return error("unknown encoding");
  } else {
    return error("unknown option name");
  }
  return false;
}

namespace {
bool invalid_vector_options() {
  my_error(ER_INVALID_DD_OBJECT, MYF(0), "indexes",
           "Invalid vector-index options");
  return true;
}
}  // namespace

bool Vector_index_options::store(dd::Properties *properties) const {
  const char *distance_name = nullptr;
  if (distance.has_value()) {
    distance_name = vector_index_distance_name(*distance);
    if (distance_name == nullptr) return invalid_vector_options();
  }
  const char *encoding_name = nullptr;
  if (encoding.has_value()) {
    const auto *name = vector_index_encoding_name(*encoding);
    if (name == nullptr) return invalid_vector_options();
    encoding_name = name->canonical;
  }
  if ((distance_name &&
       properties->set("distance", dd::String_type(distance_name))) ||
      (encoding_name &&
       properties->set("encoding", dd::String_type(encoding_name))) ||
      (lists.has_value() && properties->set("lists", *lists)))
    return invalid_vector_options();
  if (!distance.has_value()) properties->remove("distance");
  if (!encoding.has_value()) properties->remove("encoding");
  if (!lists.has_value()) properties->remove("lists");
  return false;
}

bool Vector_index_options::load(const dd::Properties &properties) {
  Vector_index_options decoded;
  for (const auto &[name, value] : properties) {
    if (name == "distance") {
      for (const auto &[distance, canonical] : vector_index_distance_names) {
        if (value == canonical) decoded.distance = distance;
      }
      if (!decoded.distance.has_value()) return invalid_vector_options();
    } else if (name == "encoding") {
      for (const auto &entry : vector_index_encoding_names) {
        if (value == entry.canonical) decoded.encoding = entry.value;
      }
      if (!decoded.encoding.has_value()) return invalid_vector_options();
    } else if (name == "lists") {
      uint64_t number;
      if (value.empty() ||
          value.find_first_not_of("0123456789") != value.npos ||
          dd::Properties::from_str(value, &number))
        return invalid_vector_options();
      decoded.lists = number;
    } else if (name != "flags" && name != "block_size" &&
               name != "parser_name" && name != "gipk") {
      return invalid_vector_options();
    }
  }
  *this = decoded;
  return false;
}

bool Vector_index_options::append_sql(String *output,
                                      ha_key_alg algorithm) const {
  DBUG_EXECUTE_IF("vector_definition_show_oom", { return true; });
  const char *algorithm_name = nullptr;
  switch (algorithm) {
    case HA_KEY_ALG_IVF_AUX_TABLE:
      algorithm_name = "IVF_AUX_TABLE";
      break;
    default:
      assert(false);
      return true;
  }
  if (!distance.has_value()) {
    assert(false);
    return true;
  }
  const char *distance_name = vector_index_distance_name(*distance);
  if (distance_name == nullptr) {
    assert(false);
    return true;
  }
  const auto *encoding_name =
      encoding.has_value() ? vector_index_encoding_name(*encoding) : nullptr;
  if (encoding.has_value() && encoding_name == nullptr) return true;
  if (output->append(STRING_WITH_LEN(" USING ")) ||
      output->append(algorithm_name, strlen(algorithm_name)) ||
      output->append(STRING_WITH_LEN(" (distance=")) ||
      output->append(distance_name, strlen(distance_name)))
    return true;
  if (lists.has_value()) {
    char buffer[32];
    const char *end = longlong10_to_str(*lists, buffer, 10);
    if (output->append(STRING_WITH_LEN(", lists=")) ||
        output->append(buffer, end - buffer))
      return true;
  }
  if (encoding.has_value()) {
    const char *name = encoding_name->sql;
    if (output->append(STRING_WITH_LEN(", encoding=")) ||
        output->append(name, strlen(name)))
      return true;
  }
  return output->append(')');
}

KEY_CREATE_INFO default_key_create_info;

bool Key_part_spec::operator==(const Key_part_spec &other) const {
  return get_prefix_length() == other.get_prefix_length() &&
         is_ascending() == other.is_ascending() &&
         !my_strcasecmp(system_charset_info, get_field_name(),
                        other.get_field_name());
}

bool foreign_key_prefix(const Key_spec *a, const Key_spec *b) {
  /* Ensure that 'a' is the generated key */
  if (a->generated) {
    if (b->generated && a->columns.size() > b->columns.size())
      std::swap(a, b);  // Put shorter key in 'a'
  } else {
    if (!b->generated) return true;  // No foreign key
    std::swap(a, b);                 // Put generated key in 'a'
  }

  /* Test if 'a' is a prefix of 'b' */
  if (a->columns.size() > b->columns.size()) return true;  // Can't be prefix

#ifdef ENABLE_WHEN_INNODB_CAN_HANDLE_SWAPED_FOREIGN_KEY_COLUMNS
  while ((col1 = col_it1++)) {
    bool found = false;
    col_it2.rewind();
    while ((col2 = col_it2++)) {
      if (*col1 == *col2) {
        found = true;
        break;
      }
    }
    if (!found) return true;  // Error
  }
  return false;  // Is prefix
#else
  for (size_t i = 0; i < a->columns.size(); i++) {
    if (!(*(a->columns[i]) == (*b->columns[i]))) return true;
  }
  return false;  // Is prefix
#endif
}

bool Key_part_spec::resolve_expression(THD *thd) {
  assert(has_expression());
  if (get_expression()->fixed) {
    return false;
  }

  get_expression()->allow_array_cast();
  return get_expression()->fix_fields(thd, &m_expression);
}

void Key_part_spec::set_name_and_prefix_length(const char *name,
                                               uint prefix_length) {
  m_prefix_length = prefix_length;
  m_field_name = name;
}

bool Foreign_key_spec::validate(THD *thd, const char *table_name,
                                List<Create_field> &table_fields) const {
  DBUG_TRACE;

  // Reject FKs to inaccessible DD tables.
  const dd::Dictionary *dictionary = dd::get_dictionary();
  if (dictionary && !dictionary->is_dd_table_access_allowed(
                        thd->is_dd_system_thread(), true, ref_db.str,
                        ref_db.length, ref_table.str)) {
    my_error(ER_NO_SYSTEM_TABLE_ACCESS, MYF(0),
             ER_THD_NONCONST(thd, dictionary->table_type_error_code(
                                      ref_db.str, ref_table.str)),
             ref_db.str, ref_table.str);
    return true;
  }

  Create_field *sql_field;
  List_iterator<Create_field> it(table_fields);
  if (ref_columns.size() != columns.size()) {
    my_error(ER_WRONG_FK_DEF, MYF(0),
             (has_explicit_name ? name.str : "foreign key without name"),
             ER_THD(thd, ER_KEY_REF_DO_NOT_MATCH_TABLE_REF));
    return true;
  }
  for (const Key_part_spec *column : columns) {
    // Index prefixes on foreign keys columns are not supported.
    if (column->get_prefix_length() > 0) {
      my_error(ER_CANNOT_ADD_FOREIGN, MYF(0), table_name);
      return true;
    }

    it.rewind();
    while ((sql_field = it++) &&
           my_strcasecmp(system_charset_info, column->get_field_name(),
                         sql_field->field_name)) {
    }
    if (!sql_field) {
      my_error(ER_KEY_COLUMN_DOES_NOT_EXITS, MYF(0), column->get_field_name());
      return true;
    }
    if (sql_field->gcol_info) {
      if (delete_opt == FK_OPTION_SET_NULL) {
        my_error(ER_WRONG_FK_OPTION_FOR_GENERATED_COLUMN, MYF(0),
                 "ON DELETE SET NULL");
        return true;
      }
      if (update_opt == FK_OPTION_SET_NULL) {
        my_error(ER_WRONG_FK_OPTION_FOR_GENERATED_COLUMN, MYF(0),
                 "ON UPDATE SET NULL");
        return true;
      }
      if (update_opt == FK_OPTION_CASCADE) {
        my_error(ER_WRONG_FK_OPTION_FOR_GENERATED_COLUMN, MYF(0),
                 "ON UPDATE CASCADE");
        return true;
      }
    }
  }

  for (const Key_part_spec *fk_col : ref_columns) {
    if (check_column_name(to_lex_cstring(fk_col->get_field_name()))) {
      my_error(ER_WRONG_COLUMN_NAME, MYF(0), fk_col->get_field_name());
      return true;
    }
  }

  return false;
}

bool Foreign_key_spec::set_ref_columns_for_implicit_pk(
    THD *thd, bool is_self_referencing_fk,
    Mem_root_array<Key_spec *> &key_list) {
  assert(ref_columns.empty());

  if (is_self_referencing_fk) {
    for (auto key : key_list) {
      if (key->type != KEYTYPE_PRIMARY) continue;

      for (auto column : key->columns) {
        ref_columns.push_back(column);
      }
      break;
    }
  } else {
    /*
      For non-self referencing FKs, implicit FK references is not supported with
      FOREIGN_KEY_CHECKS = 0. Hence ref_columns is not set. Error is reported in
      FK validate stage.
    */
    if (thd->variables.option_bits & OPTION_NO_FOREIGN_KEY_CHECKS) return false;

    // Get parent table DD object.
    const dd::cache::Dictionary_client::Auto_releaser releaser(
        thd->dd_client());
    const dd::Table *parent_table_def = nullptr;
    if (thd->dd_client()->acquire(ref_db.str, ref_table.str, &parent_table_def))
      return true;
    if (parent_table_def == nullptr) {
      /*
        If parent table does not exists, then an error is reported in the
        FK validate stage. In this case, ref_columns() is not set.
      */
      return false;
    }

    for (const dd::Index *idx : parent_table_def->indexes()) {
      if (idx->type() != dd::Index::IT_PRIMARY) continue;

      for (const dd::Index_element *idx_el : idx->elements()) {
        if (idx_el->is_hidden()) continue;

        Key_part_spec *ref_column = new (thd->mem_root)
            Key_part_spec(idx_el->column().name().c_str(), nullptr, ORDER_ASC);
        if (ref_column == nullptr || ref_columns.push_back(ref_column))
          return true;  // OOM
      }
      break;
    }
  }

  /*
    ref_columns() is set or either parent table or PK in parent table is missing
    and ref_columns() is not set. Error is reported in FK validate stage if
    ref_columns() is empty.
  */
  return false;
}
