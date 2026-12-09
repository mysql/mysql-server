/* Copyright (c) 2020, 2026, Oracle and/or its affiliates.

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

#include "sql/join_optimizer/vector_index_access.h"

#include <cstring>
#include "sql/field.h"
#include "sql/handler.h"
#include "sql/item.h"
#include "sql/item_cmpfunc.h"
#include "sql/item_func.h"
#include "sql/join_optimizer/access_path.h"
#include "sql/range_optimizer/range_optimizer.h"
#include "sql/sql_class.h"
#include "sql/sql_lex.h"
#include "sql/sql_optimizer.h"
#include "sql/sql_resolver.h"
#include "sql/table.h"
#include "template_utils.h"

/** Prove that a predicate cannot be TRUE when one vector field is NULL.

Use the optimizer's NULL-rejecting table information only when the indexed
field is the sole referenced column of its table. Otherwise that information
could be explained by a different column, for example in
COALESCE(VECTOR_DISTANCE(vec, query, EUCLIDEAN), 0) + other_column > 0.

@param[in] condition  Resolved predicate with updated table dependencies.
@param[in] field      Indexed vector field whose NULL rows would be omitted.
@retval true   The predicate rejects NULL for this particular field.
@retval false  The available information does not prove NULL rejection.
*/
bool PredicateRejectsNullVector(Item *condition, const Field *field) {
  if (condition->type() == Item::COND_ITEM) {
    auto *cond = down_cast<Item_cond *>(condition);
    const bool is_and = cond->functype() == Item_func::COND_AND_FUNC;
    if (!is_and && cond->functype() != Item_func::COND_OR_FUNC) {
      return false;
    }
    // One rejecting conjunct suffices; every OR branch must reject NULL.
    for (Item &arg : *cond->argument_list()) {
      const bool rejects = PredicateRejectsNullVector(&arg, field);
      if (rejects == is_and) return is_and;
    }
    return !is_and;
  }

  if (condition->has_subquery() ||
      !Overlaps(condition->not_null_tables(),
                field->table->pos_in_table_list->map())) {
    return false;
  }

  // With no other column of this table referenced, NULL-complementing the
  // table and setting only this field to NULL have the same predicate value.
  bool references_vector = false;
  const bool references_other_column =
      WalkItem(condition, enum_walk::PREFIX, [&](Item *item) {
        Item *real_item = item->real_item();
        if (real_item->type() != Item::FIELD_ITEM) return false;
        const Field *referenced = down_cast<Item_field *>(real_item)->field;
        if (referenced->table != field->table) return false;
        if (referenced != field) return true;
        references_vector = true;
        return false;
      });
  return references_vector && !references_other_column;
}

bool MatchVectorIndex(THD *thd, Query_block *qb, TABLE *table, uint key_idx,
                      Item *distance_item, VectorSearchKey *key) {
  const KEY &index = table->key_info[key_idx];
  if (index.user_defined_key_parts == 0) return false;
  Field *field = index.key_part[0].field;
  if (field == nullptr || field->type() != MYSQL_TYPE_VECTOR) return false;
  const JOIN *join = qb->join;
  const auto *qe = qb->master_query_expression();
  const ORDER *order = join->order.order;
  // ANN chooses a bounded subset before the final SQL distance sort. It is
  // therefore not a general replacement for reading the table: grouping,
  // DISTINCT, windows and similar operations could change meaning if their
  // input were truncated here. Until their placement has an explicit ANN
  // contract, leave these shapes to ordinary execution rather than silently
  // applying the survivor limit at the wrong level.
  if (qe->select_limit_cnt == HA_POS_ERROR || qe->select_limit_cnt == 0 ||
      qe->offset_limit_cnt != 0 || !qb->has_limit_approximate() ||
      !table->file->vector_index_scan_is_supported(key_idx) ||
      table->pos_in_table_list->uses_materialization() || qb->is_grouped() ||
      qb->is_distinct() || qb->has_windows() || qb->having_cond() != nullptr ||
      join->calc_found_rows || order == nullptr ||
      order->direction != ORDER_ASC) {
    return false;
  }
  distance_item = distance_item->real_item();
  if (distance_item->type() != Item::FUNC_ITEM) return false;
  if (down_cast<Item_func *>(distance_item)->functype() !=
      Item_func::VECTOR_DISTANCE_FUNC) {
    return false;
  }
  auto *distance = down_cast<Item_func_vector_distance *>(distance_item);
  if (!(*order->item)->real_item()->eq(distance)) return false;
  // Items register themselves for statement cleanup; they cannot live on
  // this function's stack, even when used only while matching expressions.
  auto *indexed_item = new Item_field(field);
  if (indexed_item == nullptr) return false;
  Item *query = nullptr;
  if (indexed_item->eq(distance->arguments()[0])) {
    query = distance->arguments()[1];
  } else if (indexed_item->eq(distance->arguments()[1])) {
    query = distance->arguments()[0];
  } else {
    return false;
  }
  // A constant stored function can still have effects. Plain EXPLAIN must
  // not execute it, and planning must preserve runtime error precedence.
  if (!query->const_for_execution() || !evaluate_during_optimization(query, qb))
    return false;
  assert(distance->metric() == Vector_distance_metric::EUCLIDEAN ||
         distance->metric() == Vector_distance_metric::COSINE ||
         distance->metric() == Vector_distance_metric::MANHATTAN ||
         distance->metric() == Vector_distance_metric::DOT);
  if (!((distance->metric() == Vector_distance_metric::EUCLIDEAN &&
         index.vector_options.distance == VECTOR_INDEX_DISTANCE_EUCLIDEAN) ||
        (distance->metric() == Vector_distance_metric::COSINE &&
         index.vector_options.distance == VECTOR_INDEX_DISTANCE_COSINE) ||
        (distance->metric() == Vector_distance_metric::MANHATTAN &&
         index.vector_options.distance == VECTOR_INDEX_DISTANCE_MANHATTAN) ||
        (distance->metric() == Vector_distance_metric::DOT &&
         index.vector_options.distance == VECTOR_INDEX_DISTANCE_DOT))) {
    return false;
  }

  String query_buffer;
  String *value = query->val_str(&query_buffer);
  if (value == nullptr || value->length() != field->key_length()) return false;
  // Keep the binary query after the temporary String goes out of scope.
  auto *owned = static_cast<uchar *>(thd->mem_root->Alloc(value->length()));
  if (owned == nullptr) return false;
  std::memcpy(owned, value->ptr(), value->length());
  *key = {owned, static_cast<uint>(value->length())};
  return true;
}

AccessPath *NewDistanceIndexAccessPath(THD *thd, TABLE *table, uint key_idx,
                                       VectorSearchKey key, ha_rows limit) {
  auto *path = new (thd->mem_root) AccessPath;
  if (path == nullptr) return nullptr;
  auto *range = new (thd->mem_root)
      QUICK_RANGE(thd->mem_root, key.data, key.length, make_keypart_map(0),
                  key.data, 0, 0, 0, HA_READ_NEAREST_NEIGHBOR);
  // The endpoint buffers are separate allocations. The range object can
  // exist even when its constructor could not copy one of the keys.
  if (range == nullptr || range->min_key == nullptr ||
      range->max_key == nullptr)
    return nullptr;
  path->type = AccessPath::INDEX_DISTANCE_SCAN;
  auto &scan = path->index_distance_scan();
  scan.table = table;
  scan.idx = key_idx;
  scan.reverse = false;
  scan.range = range;
  scan.vector_limit = limit;
  scan.is_vector = (table->key_info[key_idx].flags & HA_VECTOR) != 0;
  scan.vector_post_filtering = false;
  const auto estimate = table->file->distance_scan_cost(
      key_idx, limit, table->file->stats.records);
  path->set_num_output_rows(estimate.output_rows);
  path->num_output_rows_before_filter = estimate.output_rows;
  path->set_init_cost(estimate.startup_cost);
  path->set_init_once_cost(0.0);
  path->set_cost(estimate.total_cost);
  path->set_cost_before_filter(estimate.total_cost);
  return path;
}

AccessPath *NewAnnSurvivorLimit(THD *thd, AccessPath *child, ha_rows limit) {
  // Limit surviving SQL output, not raw index proposals. A proposal may fail
  // WHERE or find no matching inner row, so limiting at the scan could return
  // too few results even when more useful proposals are available. Conversely,
  // one base row may produce several legitimate joined rows; each counts
  // toward the requested row count. Both optimizers put this node above
  // the supported streaming filters/joins and below the final distance sort.
  //
  // Sorting first would drain the candidate stream before this limit could
  // stop it. The selected survivors still need that sort: posting scores may
  // use quantized or older vectors and do not establish SQL ordering by the
  // visible base-row values.
  AccessPath *scan = FindAnnSurvivorScan(child);
  assert(scan != nullptr);
  AccessPath *path =
      NewLimitOffsetAccessPath(thd, child, limit, 0, false, false, nullptr);
  scan->index_distance_scan().vector_post_filtering = scan != child;
  return path;
}
