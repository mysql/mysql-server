// Copyright (c) 2026, Alibaba and/or its affiliates.
// This program is free software under the GNU General Public License,
// version 2.0.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <string>

#include "duckdb/common/cgroups.hpp"
#include "duckdb/common/file_system.hpp"

namespace {

struct CgroupFile : public duckdb::FileHandle {
  using FileHandle::FileHandle;
  void Close() override {}
  size_t position = 0;
};

class CgroupFileSystem : public duckdb::FileSystem {
 public:
  std::map<std::string, std::string> files;
  std::string GetName() const override { return "cgroup fixture"; }
  bool FileExists(const std::string &name,
                  duckdb::optional_ptr<duckdb::FileOpener>) override {
    return files.count(name) != 0;
  }
  duckdb::unique_ptr<duckdb::FileHandle> OpenFile(
      const std::string &path, duckdb::FileOpenFlags flags,
      duckdb::optional_ptr<duckdb::FileOpener>) override {
    return duckdb::make_uniq<CgroupFile>(*this, path, flags);
  }
  int64_t Read(duckdb::FileHandle &handle, void *data, int64_t size) override {
    auto &file = static_cast<CgroupFile &>(handle);
    const auto &contents = files.at(file.path);
    size_t count =
        std::min(static_cast<size_t>(size), contents.size() - file.position);
    std::memcpy(data, contents.data() + file.position, count);
    file.position += count;
    return count;
  }
};

TEST(DuckdbCgroup, UnifiedHierarchy) {
  CgroupFileSystem fs;
  fs.files["/proc/self/cgroup"] = "0::/job/worker\n";
  auto &child = fs.files["/sys/fs/cgroup/job/worker/memory.max"];
  auto &parent = fs.files["/sys/fs/cgroup/job/memory.max"];
  auto &root = fs.files["/sys/fs/cgroup/memory.max"];
  child = parent = root = "max\n";
  EXPECT_FALSE(duckdb::CGroups::GetMemoryLimit(fs).IsValid());
  parent = "1024\n";
  EXPECT_EQ(1024U, duckdb::CGroups::GetMemoryLimit(fs).GetIndex());
  child = "512";
  EXPECT_EQ(512U, duckdb::CGroups::GetMemoryLimit(fs).GetIndex());
  child = "1024x\n";
  root = "256\n";
  EXPECT_EQ(256U, duckdb::CGroups::GetMemoryLimit(fs).GetIndex());
  child = "18446744073709551616";
  EXPECT_EQ(256U, duckdb::CGroups::GetMemoryLimit(fs).GetIndex());
  child = "0\n";
  EXPECT_EQ(0U, duckdb::CGroups::GetMemoryLimit(fs).GetIndex());
}

TEST(DuckdbCgroup, LegacyHierarchy) {
  CgroupFileSystem fs;
  fs.files["/proc/self/cgroup"] = "7:memory:/job\n";
  fs.files["/sys/fs/cgroup/memory/job/memory.limit_in_bytes"] = "4096\n";
  EXPECT_EQ(4096U, duckdb::CGroups::GetMemoryLimit(fs).GetIndex());
}

}  // namespace
