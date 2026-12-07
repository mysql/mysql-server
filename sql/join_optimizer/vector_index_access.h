/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software Foundation,
   Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA */

#pragma once

#include "my_base.h"
#include "my_inttypes.h"
#include "sql/join_optimizer/access_path.h"

class Field;
class Item;
class Query_block;
class THD;
struct TABLE;

/** A query vector owned by the optimizer's current MEM_ROOT. */
struct VectorSearchKey {
  const uchar *data;
  uint length;
};

/** Find the live ANN proposal stream to which a survivor LIMIT can belong.

  FILTER and the outer side of a nested loop preserve that stream. Stop at all
  other operators, especially a completed ANN subquery's sort or LIMIT. Planning
  and selected-plan finalization must use the same boundary. The template only
  preserves constness: costing passes const AccessPath; finalization needs the
  mutable selected scan to bind its post-filter hint.
*/
template <class Path>
Path *FindAnnSurvivorScan(Path *input) {
  for (;;) {
    switch (input->type) {
      case AccessPath::FILTER:
        input = input->filter().child;
        break;
      case AccessPath::NESTED_LOOP_JOIN:
        input = input->nested_loop_join().outer;
        break;
      case AccessPath::INDEX_DISTANCE_SCAN:
        return input->index_distance_scan().is_vector ? input : nullptr;
      default:
        return nullptr;
    }
  }
}

/** Prove that a predicate rejects NULL for this vector field, not just for
    some other column of the same table. The caller establishes where the
    predicate can be evaluated; the predicate must still be executed. */
bool PredicateRejectsNullVector(Item *condition, const Field *field);

/** Match the leading distance ORDER BY to this index and copy its query key.
    The caller separately proves row-source completeness and join eligibility.
    A false return leaves ordinary SQL evaluation in place; check THD for an
    allocation/evaluation error before considering another access method. */
bool MatchVectorIndex(THD *thd, Query_block *query_block, TABLE *table,
                      uint key_idx, Item *distance, VectorSearchKey *key);

AccessPath *NewDistanceIndexAccessPath(THD *thd, TABLE *table, uint key_idx,
                                       VectorSearchKey key, ha_rows limit);

/** Count surviving SQL outputs after filters/joins and before distance sorting.
 */
AccessPath *NewAnnSurvivorLimit(THD *thd, AccessPath *child, ha_rows limit);
