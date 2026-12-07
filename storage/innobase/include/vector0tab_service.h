/*****************************************************************************
Copyright (c) 2026, Oracle and/or its affiliates.
*****************************************************************************/

/** @file vector0tab_service.h
IVF_AUX_TABLE lifecycle, configuration and diagnostic snapshots used outside the
backend. No registry, partitioner, index implementation or ScaNN type escapes
through this header. The historical INNODB_*VECTOR* I_S views describe
IVF_AUX_TABLE, not every implementation of the common vector-index interface.
*/
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "db0err.h"
#include "dict0types.h"
#include "mem0mem.h"
#include "rem0types.h"

class MDL_ticket;
struct mtr_t;

/** Storage for the InnoDB plugin's TAB-specific system variables. The backend
owns their definitions; registration needs their addresses, not backend types.
*/
extern unsigned long srv_vector_tab_max_mem_size;
extern bool srv_vector_tab_test_mode;

namespace ib_vector {

/** Startup uses the TAB-owned memory setting. Abort may precede initialization;
normal shutdown follows dictionary close and has no remaining index clients. */
dberr_t init_vector_index_registry();
void abort_index_registry();
void shutdown_index_registry();

/** Configuration callbacks also run before registry creation during startup. */
void update_vector_max_mem_size();
void disable_vector_index_memory_regulator();

/** To get state of an index for information schema table. */
struct VectorIndexStats {
  std::string name_{""};
  std::string table_name_{""};
  std::string type_{"UNKNOWN"};
  std::string dist_measure_{"UNKNOWN"};
  std::string index_state_{"UNKNOWN"};
  uint32_t dimension_{0};
  uint32_t partitions_{0};
  uint32_t query_partitions_{0};
  uint64_t tree_size_{0};

  uint64_t queries_{0};
  uint64_t mutations_{0};
  std::string status_{"UNKNOWN"};
};

/** To get state of index memory for information schema table. */
struct VectorIndexMemoryInfo {
  bool disabled_{false};
  uint64_t total_memory_{0};
  uint64_t index_memory_{0};
  uint64_t training_memory_{0};
  uint64_t num_loaded_indexes_{0};
};

/** Owned snapshot: consumers need not pin a TAB runtime while filling fields.
 */
struct VectorIndexDetails {
  uint64_t sub_table_id{0};
  std::string state{"UNKNOWN"};
  std::string config;
};

VectorIndexDetails index_details(const dict_index_t *index);
void i_s_fill_vector_info(std::vector<VectorIndexStats> &info);
/** Return false when the TAB memory inventory is unavailable. */
bool i_s_fill_vector_memory_info(VectorIndexMemoryInfo &info);

/** Decode one mysql.indexes record for the TAB-only inventory. The caller owns
its DD-table cursor/MTR; the returned index is protected by the returned table
MDL. Non-TAB indexes are skipped. */
bool process_dd_indexes_rec(mem_heap_t *heap, const rec_t *rec,
                            const dict_index_t **index, MDL_ticket **mdl,
                            dict_table_t *dd_indexes, mtr_t *mtr);

}  // namespace ib_vector
