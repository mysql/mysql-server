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

// Transaction_conflict_manager must report a failed thread creation, and
// stop() must return after it. The test makes thread creation fail by
// lowering RLIMIT_NPROC around start(), in a death-test child process.

#include <gtest/gtest.h>
#include <pthread.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "sql/changestreams/apply/service/transaction_conflict_manager.h"

namespace mysql::csa::unittest_conflict_manager {

using namespace std::chrono_literals;

// Calls stop() on a helper thread; true if it returned within 5 seconds.
static bool stop_returns(Transaction_conflict_manager *manager) {
  auto *done = new std::atomic<bool>(false);
  std::thread stopper([manager, done] {
    manager->stop();
    done->store(true);
  });
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!done->load() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(1ms);
  if (!done->load()) {
    stopper.detach();  // still blocked; the child process exits
    return false;
  }
  stopper.join();
  delete done;
  return true;
}

static void *noop_thread(void *) { return nullptr; }

[[noreturn]] static void start_without_thread() {
  Transaction_conflict_manager manager;
  struct rlimit saved;
  if (getrlimit(RLIMIT_NPROC, &saved) != 0) _exit(2);
  struct rlimit low = saved;
  low.rlim_cur = 1;
  if (setrlimit(RLIMIT_NPROC, &low) != 0) _exit(2);
  const bool start_failed = manager.start();
  pthread_t probe;
  const bool limit_works =
      pthread_create(&probe, nullptr, noop_thread, nullptr) != 0;
  setrlimit(RLIMIT_NPROC, &saved);
  if (!limit_works) {
    // Root, or CAP_SYS_RESOURCE, ignores RLIMIT_NPROC.
    pthread_join(probe, nullptr);
    std::fprintf(stderr, "thread creation did not fail\n");
    _exit(3);
  }
  if (!start_failed) {
    std::fprintf(stderr, "start() did not report the failure\n");
    _exit(1);
  }
  if (!stop_returns(&manager)) {
    std::fprintf(stderr, "stop() did not return\n");
    _exit(1);
  }
  std::fprintf(stderr, "done\n");
  _exit(0);
}

[[noreturn]] static void start_with_thread() {
  Transaction_conflict_manager manager;
  if (manager.start() || !stop_returns(&manager)) _exit(1);
  std::fprintf(stderr, "done\n");
  _exit(0);
}

class RplCsaConflictManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  }
};

TEST_F(RplCsaConflictManagerTest, StartAndStop) {
  EXPECT_EXIT(start_with_thread(), ::testing::ExitedWithCode(0), "done");
}

TEST_F(RplCsaConflictManagerTest, FailedThreadCreation) {
  if (geteuid() == 0) GTEST_SKIP() << "root ignores RLIMIT_NPROC";
  EXPECT_EXIT(start_without_thread(), ::testing::ExitedWithCode(0), "done");
}

}  // namespace mysql::csa::unittest_conflict_manager
