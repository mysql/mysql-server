/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

// CSA relay log purge accounting. The tests drive the real
// Relay_log_adaptive_reader over a real relay log. A job's skip() stands for
// a worker that finds the transaction's GTID already executed.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <list>
#include <memory>
#include <random>
#include <string>
#include <system_error>

#include "mysql_version.h"
#include "scope_guard.h"
#include "sql/basic_ostream.h"
#include "sql/binlog.h"
#include "sql/changestreams/apply/context/tune.h"
#include "sql/changestreams/apply/jobs/fetchable_transaction.h"
#include "sql/changestreams/apply/jobs/job.h"
#include "sql/changestreams/apply/storage/relay_log/event_set_fetchable_cache.h"
#include "sql/changestreams/apply/storage/relay_log/relay_log_adaptive_reader.h"
#include "sql/changestreams/apply/storage/relay_log/relay_log_deleter.h"
#include "sql/log_event.h"
#include "sql/mdl.h"
#include "sql/mysqld.h"
#include "sql/rpl_gtid.h"
#include "sql/rpl_info_factory.h"
#include "sql/rpl_info_handler.h"
#include "sql/rpl_mi.h"
#include "sql/rpl_msr.h"
#include "sql/rpl_replica_until_options.h"
#include "sql/rpl_rli.h"
#include "sql/sql_base.h"
#include "unittest/gunit/test_utils.h"

namespace csa_relay_log_purge_unittest {

using mysql::binlog::event::BINLOG_CHECKSUM_ALG_CRC32;

#ifdef HAVE_PSI_INTERFACE
static PSI_mutex_key g_key = PSI_NOT_INSTRUMENTED;
#endif

class CsaRelayLogPurgeTest : public ::testing::Test {
 protected:
  void SetUp() override {
    m_initializer.SetUp();
    mdl_init();
    // The purge takes the backup lock, which asserts on LOCK_open.
    table_def_init();

    const auto dir =
        std::filesystem::temp_directory_path() /
        ("csa_relay_log_purge_" + std::to_string(std::random_device{}()));
    std::error_code error;
    ASSERT_TRUE(std::filesystem::create_directory(dir, error)) << dir;
    m_dir = dir.string();
    m_relay_base = (dir / "relay-bin").string();

    m_mi = Rpl_info_factory::create_mi(INFO_REPOSITORY_DUMMY, "");
    ASSERT_NE(nullptr, m_mi);
    m_rli = new Relay_log_info(false,
#ifdef HAVE_PSI_INTERFACE
                               &g_key, &g_key, &g_key, &g_key, &g_key, &g_key,
                               &g_key, &g_key,
#endif
                               1, "", false);
    m_mi->set_relay_log_info(m_rli);
    m_rli->set_master_info(m_mi);

    auto *src_fde = new Format_description_log_event();
    src_fde->common_footer->checksum_alg = BINLOG_CHECKSUM_ALG_CRC32;
    mysql_mutex_lock(m_rli->relay_log.get_log_lock());
    m_mi->set_mi_description_event(src_fde);
    mysql_mutex_unlock(m_rli->relay_log.get_log_lock());

    // Open the relay log as Relay_log_info::rli_init_info does.
    ASSERT_FALSE(
        m_rli->relay_log.open_index_file(nullptr, m_relay_base.c_str(), true));
    m_rli->relay_log.set_previous_gtid_set_relaylog(
        const_cast<Gtid_set *>(m_rli->get_gtid_set()));
    mysql_mutex_lock(m_rli->relay_log.get_log_lock());
    bool open_err = m_rli->relay_log.open_binlog(
        m_relay_base.c_str(), nullptr, 1024UL * 1024UL * 1024UL, true, true,
        true, m_mi->get_mi_description_event());
    mysql_mutex_unlock(m_rli->relay_log.get_log_lock());
    ASSERT_FALSE(open_err);
    m_relay_open = true;

    // Coordinator state read by sql_slave_killed().
    m_rli->info_thd = thd();
    m_rli->slave_running = 1;
    m_rli->abort_slave = false;
    m_rli->sql_thread_kill_accepted = false;

    global_tsid_lock->wrlock();
    mysql::gtid::Uuid uuid;
    const char *uuid_str = "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa";
    ASSERT_EQ(0, uuid.parse(uuid_str, strlen(uuid_str)));
    m_sidno = global_tsid_map->add_tsid(mysql::gtid::Tsid(uuid));
    global_tsid_lock->unlock();
    ASSERT_GT(m_sidno, 0);

    m_f0 = current_relay_log();
  }

  void TearDown() override {
    m_reader.reset();
    if (m_relay_open) {
      m_rli->relay_log.close(LOG_CLOSE_INDEX | LOG_CLOSE_STOP_EVENT, true,
                             true);
    }
    // Delete the channel as Multisource_info::delete_mi() does: the
    // Relay_log_info first, under the channel_map and channel write locks.
    // ~Master_info() releases and deletes the channel lock.
    if (m_mi != nullptr) {
      channel_map.wrlock();
      m_mi->channel_wrlock();
      delete m_rli;
      m_rli = nullptr;
      delete m_mi;
      m_mi = nullptr;
      channel_map.unlock();
    }
    if (!m_dir.empty()) {
      std::error_code error;
      std::filesystem::remove_all(m_dir, error);
    }
    m_initializer.TearDown();
    mdl_destroy();
    table_def_free();
  }

  THD *thd() { return m_initializer.thd(); }

  std::string current_relay_log() {
    return std::string(m_rli->relay_log.get_log_fname());
  }

  std::string group_relay_log() {
    return std::string(m_rli->get_group_relay_log_name());
  }

  bool in_index(const std::string &file) {
    auto [files, status] = m_rli->relay_log.get_filename_list();
    EXPECT_FALSE(status.is_error());
    return std::find(files.begin(), files.end(), file) != files.end();
  }

  void write_event(Log_event *ev) {
    ev->common_footer->checksum_alg = BINLOG_CHECKSUM_ALG_CRC32;
    mysql_mutex_lock(m_rli->relay_log.get_log_lock());
    bool err = m_rli->relay_log.write_event(ev, m_mi);
    mysql_mutex_unlock(m_rli->relay_log.get_log_lock());
    ASSERT_FALSE(err);
  }

  std::unique_ptr<Log_event> make_query(const std::string &q) {
    auto *ev = new Query_log_event(thd(), q.c_str(), q.size(), true, false,
                                   true, 0, q == "BEGIN");
    ev->common_footer->checksum_alg = BINLOG_CHECKSUM_ALG_CRC32;
    return std::unique_ptr<Log_event>(ev);
  }

  std::unique_ptr<Log_event> make_xid(my_xid xid) {
    auto *ev = new Xid_log_event(thd(), xid);
    ev->common_footer->checksum_alg = BINLOG_CHECKSUM_ALG_CRC32;
    return std::unique_ptr<Log_event>(ev);
  }

  // Writes GTID, BEGIN, INSERT and, unless partial, XID. A partial copy is
  // what the receiver leaves when it reconnects inside the transaction.
  // Over 512 bytes, the reader reads the events after the GTID in metadata
  // mode, into a batch it appends after returning the job.
  void write_trx(rpl_gno gno, std::size_t payload_chars, bool partial = false) {
    // Query_log_event keeps a pointer to the query text, so the strings
    // must outlive the events.
    const std::string begin = "BEGIN";
    std::string insert =
        "INSERT INTO t1 VALUES ('" + std::string(payload_chars, 'x') + "')";
    std::size_t rest_size = 0;
    {
      std::unique_ptr<Log_event> evs[] = {make_query(begin), make_query(insert),
                                          make_xid(gno)};
      for (auto &e : evs) {
        StringBuffer_ostream<16384> os;
        ASSERT_FALSE(e->write(&os));
        rest_size += os.length();
      }
    }
    Gtid_specification spec;
    spec.set(m_sidno, gno);
    Gtid_log_event gtid(::server_id, true, gno - 1, gno, true, 0, 0, spec,
                        MYSQL_VERSION_ID, MYSQL_VERSION_ID);
    gtid.set_trx_length_by_cache_size(rest_size, true, 0);
    write_event(&gtid);
    write_event(make_query(begin).get());
    write_event(make_query(insert).get());
    if (!partial) write_event(make_xid(gno).get());
  }

  // FLUSH RELAY LOGS on the receiver side.
  std::string rotate_relay_log() {
    mysql_mutex_lock(m_rli->relay_log.get_log_lock());
    Format_description_log_event *fde = m_mi->get_mi_description_event();
    mysql_mutex_unlock(m_rli->relay_log.get_log_lock());
    EXPECT_EQ(0, m_rli->relay_log.new_file(fde));
    return current_relay_log();
  }

  // Starts a CSA run at start_file with the production thresholds.
  void start_reader(const std::string &start_file) {
    m_rli->set_group_relay_log_name(start_file.c_str());
    m_rli->set_group_relay_log_pos(BIN_LOG_HEADER_SIZE);
    m_reader = std::make_unique<mysql::csa::Relay_log_adaptive_reader>(
        0, m_rli, mysql::csa::tune::provider_max_read_event_bytes,
        mysql::csa::tune::provider_max_read_payload_bytes);
    ASSERT_FALSE(m_reader->is_error());
  }

  mysql::csa::Job *read_until_job() {
    for (int i = 0; i < 20; ++i) {
      auto *job = m_reader->read();
      if (job != nullptr || m_reader->is_error()) return job;
    }
    return nullptr;
  }

  // Reads to the end of the relay log, leaving every earlier file.
  void read_to_end() {
    for (int i = 0; i < 3; ++i) {
      auto *job = m_reader->read();
      ASSERT_EQ(nullptr, job) << "unexpected job";
    }
  }

  my_testing::Server_initializer m_initializer;
  std::string m_dir;
  std::string m_relay_base;
  Master_info *m_mi{nullptr};
  Relay_log_info *m_rli{nullptr};
  bool m_relay_open{false};
  rpl_sidno m_sidno{0};
  std::string m_f0;
  std::unique_ptr<mysql::csa::Relay_log_adaptive_reader> m_reader;
};

// Control: a transaction applied after the reader appended all of its
// batches. The reader leaves f0, and f0 is purged.
TEST_F(CsaRelayLogPurgeTest, AppliedFileIsPurged) {
  write_trx(1, 1000);
  auto f1 = rotate_relay_log();
  start_reader(m_f0);
  auto *job = read_until_job();
  ASSERT_NE(nullptr, job);
  read_to_end();
  job->skip();
  delete job;
  EXPECT_EQ(f1, group_relay_log());
  EXPECT_FALSE(in_index(m_f0));
}

// The worker skips a partial copy P before the reader reaches the resent
// copy T and truncates P. P must count as successful once.
TEST_F(CsaRelayLogPurgeTest, SkippedPartialCopyIsCountedOnce) {
  write_trx(1, 10, true);  // P
  write_trx(1, 10);        // T
  auto f1 = rotate_relay_log();
  start_reader(m_f0);
  auto *job_p = read_until_job();
  ASSERT_NE(nullptr, job_p);
  job_p->skip();
  delete job_p;
  auto *job_t = read_until_job();  // the reader truncates P
  ASSERT_NE(nullptr, job_t);
  job_t->skip();
  delete job_t;
  read_to_end();
  EXPECT_EQ(f1, group_relay_log()) << "applied f0 was not purged";
  EXPECT_FALSE(in_index(m_f0));
}

// As above, with a transaction U in f0 that is not applied. f0 must be kept.
TEST_F(CsaRelayLogPurgeTest, SkippedPartialCopyKeepsUnappliedTrx) {
  write_trx(1, 10, true);  // P
  write_trx(1, 10);        // T
  write_trx(2, 10);        // U
  rotate_relay_log();
  start_reader(m_f0);
  auto *job_p = read_until_job();
  ASSERT_NE(nullptr, job_p);
  job_p->skip();
  delete job_p;
  auto *job_t = read_until_job();
  ASSERT_NE(nullptr, job_t);
  job_t->skip();
  delete job_t;
  auto *job_u = read_until_job();
  ASSERT_NE(nullptr, job_u);
  read_to_end();
  delete job_u;  // dropped without success, as by STOP REPLICA
  EXPECT_EQ(m_f0, group_relay_log()) << "purge moved past unapplied U";
  EXPECT_TRUE(in_index(m_f0));
}

// The worker skips a large transaction before the reader appends its late
// batch. The late batch must count as successful.
TEST_F(CsaRelayLogPurgeTest, SkipBeforeLateBatchPurgesFile) {
  write_trx(1, 1000);
  auto f1 = rotate_relay_log();
  start_reader(m_f0);
  auto *job = read_until_job();
  ASSERT_NE(nullptr, job);
  job->skip();
  delete job;
  read_to_end();
  EXPECT_EQ(f1, group_relay_log()) << "applied f0 was not purged";
  EXPECT_FALSE(in_index(m_f0));
}

// A run that starts after the first index file, as after a restart with
// relay_log_recovery=ON, must purge the files before its start file.
TEST_F(CsaRelayLogPurgeTest, RunStartingAfterFirstFilePurgesEarlierFiles) {
  auto f1 = rotate_relay_log();
  auto f2 = rotate_relay_log();
  start_reader(f1);
  read_to_end();
  EXPECT_EQ(f2, group_relay_log()) << "files before the start were kept";
  EXPECT_FALSE(in_index(m_f0));
  EXPECT_FALSE(in_index(f1));
}

// Stops the applier once the reader waits for more events.
class Stop_while_waiting : public Until_option {
 public:
  explicit Stop_while_waiting(Relay_log_info *rli) : Until_option(rli) {}

 private:
  bool check_at_start_slave() override { return false; }
  bool check_before_dispatching_event(const Log_event *) override {
    return false;
  }
  bool check_after_dispatching_event() override { return false; }
  bool check_all_transactions_read_from_relay_log() override { return true; }
};

// A STOP while the reader waits in f1 for the rest of T, split across f0 and
// f1, must not count T as successful and purge f0. The restart applies T.
TEST_F(CsaRelayLogPurgeTest, StoppedReadKeepsUnfinishedTrx) {
  write_trx(1, 10, true);  // GTID, BEGIN and INSERT of T
  auto f1 = rotate_relay_log();
  m_rli->is_receiver_waiting_for_rl_space = true;
  m_rli->set_until_option(new Stop_while_waiting(m_rli));
  start_reader(m_f0);
  auto *job = read_until_job();
  ASSERT_NE(nullptr, job);
  ASSERT_EQ(nullptr, m_reader->read());  // stops in f1, inside T
  delete job;  // dropped without success, as by STOP REPLICA
  // A restart past T's GTID would read T's tail alone and assert.
  ASSERT_EQ(m_f0, group_relay_log()) << "purge moved past unapplied T";
  ASSERT_TRUE(in_index(m_f0));
  // Restart with the rest of T received.
  m_reader.reset();
  m_rli->clear_until_option();
  m_rli->abort_slave = false;
  m_rli->sql_thread_kill_accepted = false;
  m_rli->is_receiver_waiting_for_rl_space = false;
  write_event(make_xid(1).get());
  start_reader(group_relay_log());
  job = read_until_job();
  ASSERT_NE(nullptr, job);
  read_to_end();
  job->skip();
  delete job;
  EXPECT_EQ(f1, group_relay_log()) << "applied f0 was not purged";
  EXPECT_FALSE(in_index(m_f0));
}

// The relay log's own FDE inside T, written under an older server_id, must
// not count as a reconnect: the run applies T and purges f0.
TEST_F(CsaRelayLogPurgeTest, SplitTrxSurvivesServerIdChange) {
  write_trx(1, 10, true);  // GTID, BEGIN and INSERT of T
  auto f1 = rotate_relay_log();
  write_event(make_xid(1).get());
  const auto saved_server_id = ::server_id;
  auto restore = create_scope_guard([&] { ::server_id = saved_server_id; });
  ::server_id = saved_server_id + 1;  // SET GLOBAL server_id, SQL thread off
  start_reader(m_f0);
  auto *job = read_until_job();
  ASSERT_NE(nullptr, job);
  read_to_end();
  ASSERT_FALSE(m_reader->is_error());
  job->skip();
  delete job;
  EXPECT_EQ(f1, group_relay_log()) << "applied f0 was not purged";
  EXPECT_FALSE(in_index(m_f0));
}

// A batch that counts how often the transaction reports success for it.
class Counting_batch : public mysql::csa::Event_set_fetchable_cache {
 public:
  using Event_set_fetchable_cache::Event_set_fetchable_cache;
  void set_success() override { ++success_calls; }
  int success_calls{0};
};

// Success is reported once per attempt; a reset starts a new attempt.
TEST_F(CsaRelayLogPurgeTest, SuccessIsReportedOncePerAttempt) {
  auto deleter = std::make_shared<mysql::csa::Relay_log_deleter>(m_f0, nullptr);
  auto batch = std::make_unique<Counting_batch>(
      mysql::csa::Event_set_fetchable_cache::Event_set_type{}, false,
      std::make_shared<Format_description_log_event>(), deleter, true);
  auto *counting = batch.get();
  mysql::csa::Fetchable_transaction trx;
  trx.append_batch(std::move(batch));
  trx.set_success();
  trx.set_success();
  EXPECT_EQ(1, counting->success_calls);
  trx.reset_fetching(false);
  trx.set_success();
  EXPECT_EQ(2, counting->success_calls);
}

}  // namespace csa_relay_log_purge_unittest
