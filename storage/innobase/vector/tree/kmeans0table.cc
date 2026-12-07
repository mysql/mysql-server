// Copyright (c) 2026, Oracle and/or its affiliates.
// Copyright 2026 Google LLC

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>

#include "kmeans0index.h"
#include "kmeans0table.h"
#include "kmeans0types.h"
#include "vector0build.h"
#include "vector0dd.h"
#include "vector0pk.h"
#include "vector0tab_types.h"
#include "vector0vector.h"

#include "btr0btr.h"
#include "btr0pcur.h"
#include "data0data.h"
#include "data0type.h"
#include "db0err.h"
#include "ddl0ddl.h"
#include "dict0dict.h"
#include "dict0mem.h"
#include "dict0types.h"
#include "handler/ha_innodb.h"
#include "lock0lock.h"
#include "mach0data.h"
#include "mem0mem.h"
#include "mtr0mtr.h"
#include "page0cur.h"
#include "page0types.h"
#include "pars0pars.h"
#include "que0que.h"
#include "rem0cmp.h"
#include "rem0rec.h"
#include "rem0types.h"
#include "rem0wrec.h"
#include "row0ins.h"
#include "row0mysql.h"
#include "row0row.h"
#include "row0upd.h"
#include "scope_guard.h"
#include "srv0srv.h"
#include "trx0trx.h"
#include "univ.i"
#include "ut0core.h"
#include "ut0dbg.h"
#include "ut0log.h"
#include "ut0lst.h"
#include "ut0stage.h"
#include "vector0tab_ddl.h"

namespace ib_vector {

// TODO: review the ut_a()'s in the vector implementation, to make sure
//       we don't crash unless absolutely ncessary. The preferred way
//       is to mark the index corrupt so user can rebuild.

KMeansTable::KMeansTable(KMeansIndex *index, que_thr_t *thr,
                         CreateVectorIndexInfo *create_info)
    : m_index(index), m_que_thr(thr), m_create_info(create_info) {
  ut_a(m_index);
  ut_a(m_create_info != nullptr || m_que_thr != nullptr);
  // enough space for a 1536 vector w/ a fairly straightforward PK
  m_heap = mem_heap_create(2048, UT_LOCATION_HERE);
}

KMeansTable::KMeansTable(KMeansIndex *index, dict_index_t *vector_index)
    : m_index(index), m_vector_index(vector_index) {
  // no point guessing how big the partitioner data is
  m_heap = mem_heap_create(1, UT_LOCATION_HERE);
}

KMeansTable::~KMeansTable() {
  if (m_ins_node && m_ins_node->entry_sys_heap) {
    mem_heap_free(m_ins_node->entry_sys_heap);
  }

  if (m_upd_node != nullptr) {
    if (m_upd_node->pcur != nullptr) {
      m_upd_node->pcur->close();
      btr_pcur_t::free_for_mysql(m_upd_node->pcur);
    }

    if (m_upd_node->update != nullptr) {
      m_upd_node->update->free_per_stmt_heap();
    }

    if (m_upd_node->heap != nullptr) {
      mem_heap_free(m_upd_node->heap);
    }

    ut_ad(m_upd_node->cascade_heap == nullptr);
  }

  if (m_heap != nullptr) {
    mem_heap_free(m_heap);
  }
}

dberr_t KMeansTable::persist() {
  ut_a(m_create_info != nullptr && m_que_thr == nullptr);
  return backfill();
}

std::pair<dberr_t, void *> KMeansTable::load() {
  ut_a(!m_que_thr && !m_create_info && m_vector_index);

  auto info = tab_index_info(m_vector_index);
  ut_a(info);

  MONITOR_INC(MONITOR_VECTOR_INDEXES_NUM_TREE_LOAD);

  // load the partitioner
  auto partitioner_len = info->tree_size();
  auto multipliers_len = m_index->dims() * sizeof(VectorDataT);
  auto sub_table = info->open_sub_table();
  ut_a(sub_table);
  auto close_table =
      create_scope_guard([&] { info->close_sub_table(sub_table); });
  DBUG_EXECUTE_IF("vector_tab_fail_reload_allocation", throw std::bad_alloc(););
  byte *data = nullptr;
  auto err = get_partitioner(sub_table, &data, partitioner_len);
  if (err != DB_SUCCESS) {
    goto func_exit;
  }

  // Readable bytes do not imply a valid model. Do not publish a ready index
  // unless ScaNN successfully reconstructed its partitioner.
  if (!m_index->set_partitioner((const char *)data, partitioner_len)) {
    err = DB_INDEX_CORRUPT;
    goto func_exit;
  }

  // load the multipliers
  err = get_multipliers(sub_table, &data, multipliers_len);
  if (err != DB_SUCCESS) {
    goto func_exit;
  }

  {
    multipliers_len /= sizeof(VectorDataT);
    auto mult = absl::MakeConstSpan((const VectorDataT *)data, multipliers_len);
    m_index->set_multipliers(mult);
  }

func_exit:
  if (err != DB_SUCCESS) {
    MONITOR_INC(MONITOR_VECTOR_INDEXES_NUM_TREE_LOAD_FAILED);
  } else {
    m_index->set_state(INDEX_READY_TO_USE);
  }
  return std::make_pair(err, err == DB_SUCCESS ? m_index : nullptr);
}

dberr_t KMeansTable::mutate(dict_index_t *vector_index,
                            const dtuple_t *old_entry,
                            const dtuple_t *new_entry,
                            const innobase_vector_update_fields &fields) {
  ut_a(m_que_thr != nullptr && m_create_info == nullptr);
  ut_a(old_entry != nullptr || new_entry != nullptr);
  m_vector_index = vector_index;
  const auto *clustered = m_vector_index->table->first_index();

  // Entries borrow row-operation memory for this synchronous callback. Map PK
  // parts by dictionary position, never by base-row or query-node layout.
  auto primary_key = [&](const dtuple_t *entry) -> dtuple_t * {
    if (entry == nullptr) {
      return nullptr;
    }
    const auto fields = dict_index_get_n_unique(clustered);
    auto *key = dtuple_create(m_heap, fields);
    dict_index_copy_types(key, clustered, fields);
    for (ulint i = 0; i < fields; ++i) {
      const auto pos = dict_index_get_nth_field_pos(vector_index, clustered, i);
      if (pos == ULINT_UNDEFINED || pos >= dtuple_get_n_fields(entry)) {
        return nullptr;
      }
      const auto *field = dtuple_get_nth_field(entry, pos);
      if (dfield_is_null(field) || dfield_is_ext(field)) {
        return nullptr;
      }
      dfield_copy(dtuple_get_nth_field(key, i), field);
    }
    return key;
  };
  m_old_pk = old_entry;
  if (m_old_pk &&
      dtuple_get_n_fields(m_old_pk) != dict_index_get_n_unique(clustered)) {
    return DB_ERROR;
  }
  const bool insert = old_entry == nullptr;
  const bool new_key_needed =
      new_entry != nullptr && (insert || fields.primary_key_updated);
  m_new_pk = new_key_needed ? primary_key(new_entry) : nullptr;
  if (new_key_needed && m_new_pk == nullptr) {
    return DB_ERROR;
  }
  if (new_entry != nullptr && (insert || fields.vector_updated)) {
    if (dtuple_get_n_fields(new_entry) == 0) {
      return DB_ERROR;
    }
    const auto *vector = dtuple_get_nth_field(new_entry, 0);
    if (dfield_is_ext(vector) ||
        (!dfield_is_null(vector) &&
         dfield_get_len(vector) != m_index->dims() * sizeof(float))) {
      // This is valid base-column input rejected by the index's dimension
      // contract. DB_ERROR is fatal in row_mysql_handle_errors(); use the
      // vector statement-error code so base and auxiliary changes roll back.
      return DB_VECTOR_INDEX_ERROR;
    }
    m_new_embedding =
        static_cast<dfield_t *>(mem_heap_alloc(m_heap, sizeof(dfield_t)));
    dfield_copy(m_new_embedding, vector);
  }
  // A PK-only update must not repartition or requantize the vector. The row
  // layer already knows which inputs were updated, so do not rediscover that
  // information by comparing potentially large vector values.
  // With neither field changed, the common row layer explicitly requested a
  // visibility refresh: create an auxiliary MVCC version without changing its
  // key, partition or quantized content. Ordinary payload updates do not call
  // us.

  auto info = tab_index_info(vector_index);
  auto *auxiliary = info->load_index_and_open_sub_table(vector_index);
  if (auxiliary == nullptr) {
    return DB_VEC_INDEX_LOAD_FAILED;
  }
  struct Auxiliary_guard {
    std::shared_ptr<VectorIndexInfo> info;
    dict_table_t *table;
    bool locked{true};
    ~Auxiliary_guard() {
      if (locked) {
        info->release_index_lock();
      }
      info->close_sub_table(table);
    }
    void unlock() {
      info->release_index_lock();
      locked = false;
    }
  } guard{info, auxiliary};
  MONITOR_INC(MONITOR_VECTOR_INDEXES_NUM_MUTATIONS);
  dberr_t err = insert ? build_ins_node(auxiliary)
                       : build_upd_node(new_entry == nullptr, auxiliary);
  guard.unlock();
  if (err == DB_SUCCESS) {
    err = run_node(insert ? static_cast<que_node_t *>(m_ins_node)
                          : static_cast<que_node_t *>(m_upd_node));
  }
  if (err == DB_SUCCESS) {
    info->inc_mutations();
    if (insert) {
      srv_stats.n_rows_inserted.inc();
      dict_table_n_rows_inc(auxiliary);
      row_update_statistics_if_needed(auxiliary);
    } else if (new_entry == nullptr) {
      srv_stats.n_rows_deleted.inc();
    } else {
      srv_stats.n_rows_updated.inc();
    }
  } else {
    MONITOR_INC(MONITOR_VECTOR_INDEXES_NUM_MUTATIONS_FAILED);
  }
  return err;
}

dberr_t KMeansTable::backfill() {
  ut_a(m_que_thr == nullptr && m_create_info != nullptr);
  ut_a(m_create_info->validate());

  /** We are going to do a bit of trickery here. When we land here, we are
  trying to fill the sub_table. While we'll use the ddl::Context to do the
  parallel build of the sub_table, the ddl::Context assumes things to be laid
  out a little differently. We are coming here in the path of CREATE VECTOR
  INDEX. The operation we are trying to do is to create a vector index as a
  secondary index on the base table. However, physically what we are going to do
  will be roughly:

  * Read each clustered index row from base table
    -- Create sub_table clustered index entry
    -- Create sub_table secondary index entry
  * Sort these entries on key order
  * Spill them to disk when we hit the memory limit
  * Merge all sorted entries to build the btree for sub_table clustered index
  * Merge all sorted entries to build the btree for sub_table secondary index
  * Flush all dirty pages of the sub_table

  Though the code thinks we are building secondary index on the base_table, here
  we'll instead pass it the handle of sub_table and the two indexes of the
  sub_table which we want built. As such, ddl::Context will not even be aware of
  the presence of a vector index.

  Whatever sorcery we do here must be handled by us and no trace of this should
  go back to the upper layers e.g.: if ddl::Context is expected to update the
  index it is building in some way then we should update the vector_index
  accordingly after successful return from ddl::Context::build().  */
  dberr_t err = DB_SUCCESS;

  auto vec_info = tab_index_info(m_create_info->m_vector_index);
  ut_a(vec_info != nullptr);
  auto st_handle = vec_info->open_sub_table();
  /** We have just created the sub_table and pinned it in memory. This open
  call should never fail.  */
  ut_a(st_handle != nullptr);

  /* We have two indexes to build in sub_table. */
  dict_index_t *indexes_to_build[2];
  indexes_to_build[0] = st_handle->first_index();
  indexes_to_build[1] = st_handle->first_index()->next();

  auto seq = ddl::Sequence(nullptr, 0, 0);

  /* Both physical indexes report errors against their logical vector index.
  There is one ordinary error-key mapping entry per target index. */
  ulint key_numbers[2] = {m_create_info->m_key_num, m_create_info->m_key_num};

  auto trx = m_create_info->m_trx;

  // find a reasonable memory size to parallel building
  size_t memory_limit = std::max<size_t>(m_create_info->m_mem_size,
                                         thd_ddl_buffer_size(trx->mysql_thd));
  memory_limit =
      std::min<size_t>(memory_limit, std::numeric_limits<uint32_t>::max());

  const auto num_threads = thd_ddl_threads(trx->mysql_thd);
  ib::info() << "building the index with: num_threads: " << num_threads
             << " memory_limit: " << memory_limit;

  ddl::Vector_index_aux_table_build_adapter build_adapter(
      m_create_info->m_vector_index);
  ddl::Context sub_table_build(
      trx,                     // transaction which must have an id assigned
      m_create_info->m_table,  // base table with vector column
      st_handle,               // sub table handle
      false,                   // not an online operation
      indexes_to_build,        // indexes to build on sub_table
      key_numbers,             // SQL error-key mapping for each target
      2,                       // number of indexes to build
      m_create_info->m_mysql_table,  // base table mysql table
      nullptr,                       // no added columns
      nullptr,                       // no column map
      ULINT_UNDEFINED,               // no autoinc involved
      seq,                           // no sequence
      false,                         // don't skip PK merge sort
      m_create_info->m_stage,        // alter stage
      nullptr,                       // no virtual columns added
      nullptr,                       // no TABLE* needed for virtual columns
      memory_limit,                  // memory limit
      num_threads,                   // number of parallel threads
      &build_adapter  // IVF_AUX_TABLE conversion and worker state
  );

  err = sub_table_build.build();
  if (err != DB_SUCCESS) {
    ib::error() << "Failed building sub_table, " << ut_strerr(err);
    /** In case of any error from ddl::Context we pass this back to the calling
    code in handler0alter.cc. We flag it as a build error. */
    if (err == DB_OUT_OF_MEMORY) {
      /** In case of OOM, we'd rather have our own error message. */
      err = DB_VEC_INDEX_OUT_OF_MEMORY;
    } else {
      m_create_info->m_build_error = true;
    }
  } else {
    /** Persist the non-leaf partitioner to the sub_table. */
    err = persist_partitioner(st_handle);
    DBUG_EXECUTE_IF("vector_index_persist_err", err = DB_IO_ERROR;);
    DBUG_EXECUTE_IF("vector_index_persist_crash", DBUG_SUICIDE(););
    if (err != DB_SUCCESS) {
      ib::error() << "Failed to persist partitioner to sub_table: error: "
                  << ut_strerr(err);
      err = DB_VEC_INDEX_PERSIST_FAILED;
    }

    // restore the mutate partitioner to its default (database instead of tlp)
    ib::info() << "restoring the mutate partitioner to its default";
    m_index->restore_mutate_partitioner();
  }
  vec_info->close_sub_table(st_handle);
  return err;
}

dberr_t KMeansTable::build_ins_node(dict_table_t *sub_table) {
  m_ins_node = ins_node_create(INS_DIRECT, sub_table, m_heap);
  que_node_set_parent(m_ins_node, m_que_thr->run_node);
  auto [pk_val, pk_len] = write_pk_from_tuple(
      m_new_pk, m_vector_index->table->first_index(), m_heap);
  const auto *emb_data =
      static_cast<const byte *>(dfield_get_data(m_new_embedding));
  const auto emb_len = dfield_get_len(m_new_embedding);

  // create the sub_table insert node
  dtuple_t *tuple = dtuple_create(m_heap, sub_table->get_n_cols());
  dict_table_copy_types(tuple, sub_table);
  ut_ad(dtuple_check_typed(tuple));

  ins_node_set_new_row(m_ins_node, tuple);

  // populate the sub_table insert node
  ut_ad(emb_len == UNIV_SQL_NULL || emb_len / 4 == (size_t)m_index->dims());

  for (int i = 0; i < Cols::NUM_COLS; i++) {
    dfield_t *field = dtuple_get_nth_field(tuple, i);
    switch (i) {
      case Cols::PARTITION_ID: {
        Partitions part;
        dfield_set_data(field, get_partition_id(emb_data, emb_len),
                        partition_id_len);
        break;
      }
      case Cols::BASE_PK: {
        dfield_set_data(field, pk_val, pk_len);
        break;
      }
      case Cols::CONTENT: {
        auto [q_vec, q_len] = get_quantized_vector(emb_data, emb_len);
        dfield_set_data(field, q_vec, q_len);
        break;
      }
    }
  }

  return DB_SUCCESS;
}

dberr_t KMeansTable::build_upd_node(bool is_delete, dict_table_t *sub_table) {
  // find the secondary index which is based on base table PK
  dict_index_t *sec_index = get_secondary_index(sub_table);
  ut_a(sec_index != nullptr);

  // get IX lock on the sub table. We know we are going to update a row
  dberr_t err = lock_table(0, sub_table, LOCK_IX, m_que_thr);

  // This should never fail. IX conflicts with X but we only attempt to get X
  // lock in case we are doing some DDL operation.
  ut_a(err == DB_SUCCESS);

  mtr_t mtr;
  mtr_start(&mtr);

  // get the row (to be updated) from sub_table
  auto *base_table = m_vector_index->table;
  auto row_ref = get_row(sec_index, base_table, &mtr);
  if (row_ref == nullptr) {
    mtr_commit(&mtr);
    return DB_RECORD_NOT_FOUND;
  }

  // create the update node for the sub_table
  ut_a(m_upd_node == nullptr);
  m_upd_node = row_create_update_node_for_mysql(sub_table, m_heap);
  que_node_set_parent(m_upd_node, m_que_thr->run_node);
  m_upd_node->is_delete = is_delete;

  dict_index_t *clust_index = sub_table->first_index();
  auto clust_pcur = m_upd_node->pcur;
  clust_pcur->open_no_init(clust_index, row_ref, PAGE_CUR_LE, BTR_SEARCH_LEAF,
                           0, &mtr, UT_LOCATION_HERE);
  auto clust_rec = clust_pcur->get_rec();
  auto clust_block = clust_pcur->get_block();

  if (!validate_rec(clust_rec, row_ref, clust_index)) {
    err = DB_RECORD_NOT_FOUND;
    ut_d(ut_error);
  } else {
    // get the lock on the clustered record, no GAP lock needed
    err = lock_clust_rec_read_check_and_lock_alt(clust_block, clust_rec,
                                                 clust_index, LOCK_X,
                                                 LOCK_REC_NOT_GAP, m_que_thr);

    // There is a 1:1 mapping between base_table and sub_table. We only come
    // here if we are updating a row in the base table, which implies that we
    // are holding a lock on the base table. Hence we should also be able to
    // obtain the lock on sub_table w/o any wait
    ut_a(err == DB_SUCCESS);

    if (!m_upd_node->is_delete) {
      auto base_index = base_table->first_index();
      update_upd_node_fields(clust_rec, base_index);
    }

    clust_pcur->store_position(&mtr);
    ut_a(clust_pcur->m_rel_pos == BTR_PCUR_ON);
  }

  if (err != DB_SUCCESS) {
    if (clust_pcur) {
      clust_pcur->close();
      btr_pcur_t::free_for_mysql(clust_pcur);
      m_upd_node->pcur = nullptr;
    }
  }

  mtr_commit(&mtr);

  return err;
}

bool KMeansTable::validate_rec(const rec_t *rec, const dtuple_t *match_entry,
                               const dict_index_t *clust_index) {
  std::string err_text;
  bool valid = true;

  // rec has to a user record
  if (!page_rec_is_user_rec(rec)) {
    err_text = "record is not user record";
    valid = false;
  }

  if (valid) {
    ulint offsets_[REC_OFFS_NORMAL_SIZE];
    ulint *offsets = offsets_;
    rec_offs_init(offsets_);
    offsets = rec_get_offsets(rec, clust_index, offsets, ULINT_UNDEFINED,
                              UT_LOCATION_HERE, &m_heap);

    // record has to exactly match the match entry
    if (cmp_dtuple_rec(match_entry, rec, clust_index, offsets)) {
      err_text = "record does not match the entry";
      valid = false;
    }

    // record cannot be a delete marked
    // TODO: this check seemed to be redundant, see get_row()
    if (valid && rec_get_deleted_flag(rec, rec_offs_comp(offsets))) {
      err_text = "record is delete marked";
      valid = false;
    }
  }

  if (!valid) {
    ib::error() << "KMeansTable sub_table record validation failed. "
                << "table: " << clust_index->table->name.m_name << ", "
                << "index: " << clust_index->name << ", "
                << "error: " << err_text;
    rec_print(stderr, rec, clust_index);
  }

  return valid;
}

void KMeansTable::update_upd_node_fields(const rec_t *clust_rec,
                                         const dict_index_t *base_index) {
  ut_a(m_upd_node);

  auto update = m_upd_node->update;
  auto index = update->table->first_index();

  ulint offsets_[REC_OFFS_NORMAL_SIZE];
  ulint *offsets = offsets_;
  rec_offs_init(offsets_);
  offsets = rec_get_offsets(clust_rec, index, offsets, ULINT_UNDEFINED,
                            UT_LOCATION_HERE, &m_heap);

  ulint n_diff = 0;

  auto upd = [&](const Cols upd_col, const byte *upd_data, ulint upd_len) {
    auto col = update->table->get_col(upd_col);
    auto field = upd_get_nth_field(update, n_diff);
    if (upd_len != UNIV_SQL_NULL) {
      dfield_set_data(&field->new_val, upd_data, upd_len);
    } else {
      dfield_set_null(&field->new_val);
    }
    auto col_pos_in_index = dict_col_get_index_pos(col, index);
    upd_field_set_field_no(field, col_pos_in_index, index);
    n_diff++;
  };

  // update the partition id
  if (m_new_embedding) {
    // it is always possible that the partition changed
    auto part_id = get_partition_id((const byte *)(m_new_embedding->data),
                                    m_new_embedding->len);
    upd(Cols::PARTITION_ID, part_id, partition_id_len);
  }

  // update PK
  if (m_new_pk != nullptr) {
    auto [pk_val, pk_len] = write_pk_from_tuple(m_new_pk, base_index, m_heap);
    upd(Cols::BASE_PK, pk_val, pk_len);
  }

  // update the content, i.e., (quantized) vector data
  if (m_new_embedding) {
    auto [q_vec, q_vec_len] = get_quantized_vector(
        reinterpret_cast<const byte *>(m_new_embedding->data),
        m_new_embedding->len);
    upd(Cols::CONTENT, q_vec, q_vec_len);
  }

  update->n_fields = n_diff;
  ut_d(update->validate());
}

dberr_t KMeansTable::run_node(que_node_t *node) {
  ut_a(node == static_cast<que_node_t *>(m_ins_node) ||
       node == static_cast<que_node_t *>(m_upd_node));
  ut_a(node);

  // Auxiliary execution must not leave the caller pointing at a node owned by
  // this temporary writer, including after lock waits and statement failures.
  struct RestoreGraph {
    que_thr_t *thr;
    que_node_t *run;
    que_node_t *previous;
    TABLE *mysql_table;
    ~RestoreGraph() {
      thr->run_node = run;
      thr->prev_node = previous;
      if (thr->prebuilt != nullptr) {
        thr->prebuilt->m_mysql_table = mysql_table;
      }
    }
  } restore{m_que_thr, m_que_thr->run_node, m_que_thr->prev_node,
            m_que_thr->prebuilt ? m_que_thr->prebuilt->m_mysql_table : nullptr};
  dberr_t err = DB_SUCCESS;
  auto trx = thr_get_trx(m_que_thr);
  ut_a(trx->error_state == DB_SUCCESS);

  for (;;) {
    m_que_thr->run_node = node;
    m_que_thr->prev_node = node;

    if (node == static_cast<que_node_t *>(m_upd_node)) {
      if (m_que_thr->prebuilt != nullptr) {
        m_que_thr->prebuilt->m_mysql_table = nullptr;
      }
      row_upd_step(m_que_thr);
      if (m_que_thr->prebuilt != nullptr) {
        m_que_thr->prebuilt->m_mysql_table = restore.mysql_table;
      }
    } else {
      row_ins_step(m_que_thr);
    };

    err = trx->error_state;
    if (err == DB_LOCK_WAIT) {
      // handle lock wait & possible retry
      que_thr_stop_for_mysql(m_que_thr);

      lock_wait_suspend_thread(m_que_thr);

      // if lucky enough, i.e., not ended in a lock wait timeout, or got
      // picked up as a victim of the selective deadlock resolution
      if (trx->error_state != DB_SUCCESS) {
        err = trx->error_state;
        break;
      } else {
        continue;
      }
    } else {
      break;
    }
  }

  // sub_table insert only happens after a successful base table insert, so
  // there should never be a duplicate key error.
  ut_a(err != DB_DUPLICATE_KEY);

  return err;
}

dict_index_t *KMeansTable::get_secondary_index(dict_table_t *sub_table) {
  dict_index_t *sec_index = nullptr;
  auto base_pk_col = sub_table->get_col(Cols::BASE_PK);
  for (auto idx = sub_table->first_index(); idx != nullptr; idx = idx->next()) {
    if (idx->n_user_defined_cols == 1 &&
        dict_col_get_index_pos(base_pk_col, idx) == 0) {
      ut_a(dict_index_is_unique(idx));
      ut_a(idx->n_uniq == 1);
      sec_index = idx;
      break;
    }
  }
  return sec_index;
}

dtuple_t *KMeansTable::get_row(dict_index_t *sec_index,
                               dict_table_t *base_table, mtr_t *mtr) {
  // build an index entry to search the secondary index
  dtuple_t *base_pk_entry = dtuple_create(m_heap, 1);
  dtuple_set_n_fields_cmp(base_pk_entry, 1);
  dict_index_copy_types(base_pk_entry, sec_index, 1);

  // store the old pk (prior to this update) as the search key
  auto [pk_val, pk_len] =
      write_pk_from_tuple(m_old_pk, base_table->first_index(), m_heap);
  dfield_set_data(dtuple_get_nth_field(base_pk_entry, 0), pk_val, pk_len);
  ut_ad(dtuple_check_typed(base_pk_entry));

  // open and position cursor on the secondary index record
  btr_pcur_t sec_pcur;
  sec_pcur.open(sec_index, 0, base_pk_entry, PAGE_CUR_GE, BTR_SEARCH_LEAF, mtr,
                UT_LOCATION_HERE);

  ulint offsets_[REC_OFFS_NORMAL_SIZE];
  ulint *offsets = offsets_;
  rec_offs_init(offsets_);

  do {
    const rec_t *rec = sec_pcur.get_rec();

    // skip system records
    if (!page_rec_is_user_rec(rec)) {
      continue;
    }

    offsets = rec_get_offsets(rec, sec_index, offsets, ULINT_UNDEFINED,
                              UT_LOCATION_HERE, &m_heap);

    if (rec_get_deleted_flag(rec, rec_offs_comp(offsets))) {
      /* TODO: Figure out if we need to take record lock on secondary index
      entries. Intuitively, we should not need to. Multiple exact entries
      exist because it is possible that this transaction or some other
      transaction has deleted marked this entry as part of an update where
      partition_id changed. As secondary indexes contain PK and partition_id
      is part of PK, we'd have delete marked this entry and inserted a new
      entry with same base_pk value but different partition_id.
      As we are only interested in the non-delete mark entry, we are probably
      OK to skip locking this record but we need to verify this. */
#if 0
      auto ret = lock_sec_rec_read_check_and_lock(
          lock_duration_t::AT_LEAST_STATEMENT, block, rec, sec_index, offsets,
          SELECT_ORDINARY, LOCK_S, LOCK_REC_NOT_GAP, thr);
      if (ret != DB_SUCCESS && ret != DB_SUCCESS_LOCKED_REC) {
        break;
      }
#endif
      continue;
    }

    break;
  } while (sec_pcur.move_to_next(mtr));

  if (!validate_rec(sec_pcur.get_rec(), base_pk_entry, sec_index)) {
    ut_d(ut_error);
    sec_pcur.close();
    return nullptr;
  }

  // build the row reference from the secondary index record
  auto ref =
      row_build_row_ref(ROW_COPY_DATA, sec_index, sec_pcur.get_rec(), m_heap);

  sec_pcur.close();

  return ref;
}

byte *KMeansTable::get_partition_id(KMeansIndex *vec_index, const byte *data,
                                    size_t len, mem_heap_t *heap) {
  ut_a(len == UNIV_SQL_NULL || len == vec_index->dims() * sizeof(VectorDataT));

  static int64_t null_partition_id = m_null_partition_id_threshold;
  auto buf = static_cast<byte *>(mem_heap_alloc(heap, partition_id_len));
  if (len == UNIV_SQL_NULL) {
    mach_write_int_type(buf, (const byte *)&null_partition_id, partition_id_len,
                        false);
    return buf;
  }

  Vector vec(reinterpret_cast<VectorDataT *>(const_cast<byte *>(data)),
             reinterpret_cast<VectorDataT *>(const_cast<byte *>(data + len)));

  Partitions part;
  vec_index->tokenize(vec, &part, 1);
  ut_a(part.size() == 1);
  ut_a(part[0] >= 0);

  uint64_t id = part[0];
  mach_write_int_type(buf, (const byte *)&id, partition_id_len, false);
  return buf;
}

std::pair<byte *, size_t> KMeansTable::get_quantized_vector(
    KMeansIndex *vec_index, const byte *data, size_t len, mem_heap_t *heap) {
  ut_a(len == UNIV_SQL_NULL || len == vec_index->dims() * sizeof(VectorDataT));

  if (len == UNIV_SQL_NULL) {
    return {nullptr, UNIV_SQL_NULL};
  }

  size_t dim = len / sizeof(VectorDataT);
  auto orig_vec = absl::MakeConstSpan((VectorDataT *)data, dim);
  auto d = kmeans_wrapper::CreateDatapointFromPtr(orig_vec.data(), dim);
  vec_index->normalize_data(d.get());

  auto vec = absl::MakeConstSpan(d->float_values(), d->dimensionality());

  /* Allocate one byte per dimension */
  size_t total_len = dim;
  /* For L2_SQUARED we append the l2_norm to the vector. */
  if (vec_index->dist_measure() == DistMeasure::L2_SQUARED) {
    total_len += 4;
  }

  auto q_buf = static_cast<byte *>(mem_heap_alloc(heap, total_len));

  /* Quantize the vector into the buffer */
  auto q_vec = absl::MakeSpan((QuantizedDataT *)q_buf, dim);
  vec_index->quantize(vec, q_vec);

  /* Calculate and write the l2_norm based on original vector. */
  if (vec_index->dist_measure() == DistMeasure::L2_SQUARED) {
    auto inv_multi = vec_index->inverse_multipliers();
    VectorDistT l2_norm = 0.0;
    for (size_t i = 0; i < dim; i++) {
      auto dequantized = inv_multi[i] * q_vec[i];
      l2_norm += dequantized * dequantized;
    }
    memcpy(q_buf + dim, &l2_norm, 4);
  }

  return {q_buf, total_len};
}

void KMeansTable::create_query_graph(dict_table_t *sub_table) {
  ut_a(m_ins_node == nullptr);
  ut_a(m_que_thr == nullptr);
  ut_a(m_create_info != nullptr);

  m_ins_node = ins_node_create(INS_DIRECT, sub_table, m_heap);
  m_ins_node->select = nullptr;
  m_ins_node->values_list = nullptr;

  dtuple_t *tuple = dtuple_create(m_heap, sub_table->get_n_cols());
  dict_table_copy_types(tuple, sub_table);
  ut_ad(dtuple_check_typed(tuple));
  ut_ad(!dict_table_have_virtual_index(sub_table));

  ins_node_set_new_row(m_ins_node, tuple);

  m_que_thr = pars_complete_graph_for_exec(m_ins_node, m_create_info->m_trx,
                                           m_heap, nullptr);

  auto ins_graph = static_cast<que_fork_t *>(que_node_get_parent(m_que_thr));
  ins_graph->state = QUE_FORK_ACTIVE;
}

dberr_t KMeansTable::get_partitioner(dict_table_t *sub_table, byte **data,
                                     ulint len) {
  ut_a(sub_table);
  ut_a(data && len);

  *data = nullptr;
  auto buf = static_cast<byte *>(mem_heap_alloc(m_heap, len));
  size_t actual_len = 0;
  auto err = read_non_leaf_row(sub_table, m_partitioner_id, m_partitioner_pk,
                               &buf, &actual_len);
  if (err == DB_SUCCESS) {
    if (actual_len != len) {
      err = DB_INDEX_CORRUPT;
    } else {
      *data = buf;
    }
  }

  return err;
}

dberr_t KMeansTable::get_multipliers(dict_table_t *sub_table, byte **data,
                                     ulint len) {
  ut_a(sub_table);
  ut_a(data && len);

  *data = nullptr;
  auto buf = static_cast<byte *>(mem_heap_alloc(m_heap, len));
  size_t actual_len = 0;
  auto err = read_non_leaf_row(sub_table, m_multipliers_id, m_multipliers_pk,
                               &buf, &actual_len);
  if (err == DB_SUCCESS) {
    if (actual_len != len) {
      err = DB_INDEX_CORRUPT;
    } else {
      *data = buf;
    }
  }

  return err;
}

dberr_t KMeansTable::insert_non_leaf_row(dict_table_t *sub_table,
                                         int64_t partition_id, byte pk) {
  ut_a(m_index);
  create_query_graph(sub_table);
  ut_ad(m_ins_node != nullptr);
  ut_ad(m_que_thr != nullptr);

  dtuple_t *tuple = dtuple_create(m_heap, sub_table->get_n_cols());
  dict_table_copy_types(tuple, sub_table);
  ut_ad(dtuple_check_typed(tuple));

  ins_node_set_new_row(m_ins_node, tuple);

  /* Buffer to hold partition id */
  auto buf = static_cast<byte *>(mem_heap_alloc(m_heap, partition_id_len));
  mach_write_int_type(buf, (const byte *)&partition_id, partition_id_len,
                      false);

  for (int i = 0; i < Cols::NUM_COLS; i++) {
    dfield_t *field = dtuple_get_nth_field(tuple, i);
    switch (i) {
      case Cols::PARTITION_ID: {
        dfield_set_data(field, buf, partition_id_len);
        break;
      }
      case Cols::BASE_PK: {
        dfield_set_data(field, &pk, partitioner_pk_len);
        break;
      }
      case Cols::CONTENT: {
        if (partition_id == m_partitioner_id) {
          std::string part_buf;
          m_index->serialized_partitioner(part_buf);
          auto len = part_buf.size();
          auto serialized_partitioner =
              static_cast<byte *>(mem_heap_alloc(m_heap, len));
          memcpy(serialized_partitioner, part_buf.data(), len);
          dfield_set_data(field, serialized_partitioner, len);

          /** Update the tree_size in the vector index info */
          auto info = tab_index_info(m_create_info->m_vector_index);
          ut_a(info != nullptr);
          info->set_tree_size(len);
        } else {
          auto multipliers = m_index->multipliers();
          auto len = multipliers.size() * sizeof(VectorDataT);
          dfield_set_data(field, (byte *)multipliers.data(), len);
        }
        break;
      }
    }
  }

  auto err = run_node(m_ins_node);

  /* We don't expect any errors here. No lock waits, no duplicate keys etc. */
  if (err == DB_SUCCESS) {
    srv_stats.n_rows_inserted.inc();
    dict_table_n_rows_inc(sub_table);
  } else {
    ib::error() << "Failed to insert non-leaf row in: " << sub_table->name;
    ut_d(ut_error);
  }

  if (m_ins_node->entry_sys_heap != nullptr) {
    mem_heap_free(m_ins_node->entry_sys_heap);
    m_ins_node->entry_sys_heap = nullptr;
  }

  m_ins_node = nullptr;
  m_que_thr = nullptr;
  return err;
}

dberr_t KMeansTable::persist_partitioner(dict_table_t *sub_table) {
  ut_ad(m_ins_node == nullptr);
  ut_ad(m_que_thr == nullptr);
  ut_ad(m_create_info != nullptr);

  /* Insert partitioner */
  auto err = insert_non_leaf_row(sub_table, m_partitioner_id, m_partitioner_pk);
  if (err == DB_SUCCESS) {
    /* Insert multipliers */
    err = insert_non_leaf_row(sub_table, m_multipliers_id, m_multipliers_pk);
  }

  ut_ad(m_ins_node == nullptr);
  ut_ad(m_que_thr == nullptr);
  ut_ad(m_create_info != nullptr);

  return err;
}

dberr_t KMeansTable::read_non_leaf_row(dict_table_t *sub_table, int64_t id,
                                       byte pk, byte **data, ulint *len) {
  dberr_t err = DB_SUCCESS;
  /* Build an entry to search the clustered index */
  dict_index_t *clust_index = sub_table->first_index();
  dtuple_t *entry = dtuple_create(m_heap, 2);
  dtuple_set_n_fields_cmp(entry, 2);
  dict_index_copy_types(entry, clust_index, 2);
  ut_ad(dtuple_check_typed(entry));

  auto buf = static_cast<byte *>(mem_heap_alloc(m_heap, partition_id_len));
  mach_write_int_type(buf, (const byte *)&id, partition_id_len, false);

  auto field_data = buf;
  auto field_len = partition_id_len;
  auto field = dtuple_get_nth_field(entry, 0);
  dfield_set_data(field, field_data, field_len);

  field_data = &pk;
  field_len = partitioner_pk_len;
  field = dtuple_get_nth_field(entry, 1);
  dfield_set_data(field, field_data, field_len);

  btr_pcur_t pcur;
  mtr_t mtr;
  mtr_start(&mtr);
  pcur.open_on_user_rec(clust_index, entry, PAGE_CUR_GE, BTR_SEARCH_LEAF, &mtr,
                        UT_LOCATION_HERE);

  /* We must be able to find the partitioner row. Though we play safe here. */
  ut_ad(pcur.is_on_user_rec());
  if (!pcur.is_on_user_rec()) {
    err = DB_RECORD_NOT_FOUND;
    goto func_exit;
  }

  /* No reason for it to be delete marked. */
  if (!validate_rec(pcur.get_rec(), entry, clust_index)) {
    err = DB_RECORD_NOT_FOUND;
    goto func_exit;
  }

  {
    /* Read the record */
    const rec_t *rec = pcur.get_rec();
    ulint offsets_[REC_OFFS_NORMAL_SIZE];
    ulint *offsets = offsets_;
    rec_offs_init(offsets_);
    offsets = rec_get_offsets(rec, clust_index, offsets, ULINT_UNDEFINED,
                              UT_LOCATION_HERE, &m_heap);

    auto pos = ClustIndexFields::CLUST_CONTENT;
    if (rec_offs_nth_extern(clust_index, offsets, pos)) {
      *data = lob::btr_rec_copy_externally_stored_field(
          nullptr, clust_index, rec, offsets, dict_table_page_size(sub_table),
          pos, len, nullptr, dict_index_is_sdi(clust_index), m_heap);

      /* We shouldn't get NULL here. */
      ut_a(*len != UNIV_SQL_NULL);

      /* We shouldn't get 0 in length which happens only if other threads are
      trying to update the same blob. */
      if (*len == 0) {
        err = DB_RECORD_NOT_FOUND;
        goto func_exit;
      }
    } else {
      const byte *rec_data =
          rec_get_nth_field(clust_index, rec, offsets, pos, len);
      if (*len == UNIV_SQL_NULL) {
        err = DB_RECORD_NOT_FOUND;
        goto func_exit;
      }

      /* Copy the data to the buffer. */
      *data = static_cast<byte *>(mem_heap_alloc(m_heap, *len));
      memcpy(*data, rec_data, *len);
    }
  }

func_exit:
  if (err != DB_SUCCESS) {
    ib::error() << "Failed to read non-leaf row in: " << sub_table->name;
    *data = nullptr;
    *len = 0;
    ut_d(ut_error);
  }

  mtr_commit(&mtr);
  pcur.close();

  return err;
}

} /* namespace ib_vector */
