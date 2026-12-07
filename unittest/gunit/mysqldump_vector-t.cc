/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
   GNU General Public License, version 2.0, for more details.
*/

#include <gtest/gtest.h>
#include "client/mysqldump_vector.h"

namespace {
TEST(MysqldumpVector, OrdinaryDdlIsUnchanged) {
  const std::string ddl =
      "CREATE TABLE `t` (\n  id INT, `v` VECTOR(3),\n"
      "  KEY ordinary(id),\n"
      "  CHECK (length('VECTOR INDEX x (v) USING IVF_AUX_TABLE,') > 0)\n"
      ") COMMENT='IVF_AUX_TABLE (a,b)'";
  std::string create;
  std::vector<std::string> indexes;
  ASSERT_TRUE(mysqldump::defer_ivf_indexes(ddl, &create, &indexes));
  EXPECT_EQ(ddl, create);
  EXPECT_TRUE(indexes.empty());
}

TEST(MysqldumpVector, RetainsOptionsAndOtherClauses) {
  const std::string ddl =
      "CREATE TABLE t (id int PRIMARY KEY,v VECTOR(3),"
      "VECTOR INDEX vi (v) USING IVF_AUX_TABLE "
      "(distance=COSINE,lists=8,encoding=sq8) "
      "COMMENT 'a,b()' /*!80000 INVISIBLE */,"
      "KEY k(id),CONSTRAINT c CHECK(id IN (1,2))) ENGINE=InnoDB";
  std::string create;
  std::vector<std::string> indexes;
  ASSERT_TRUE(mysqldump::defer_ivf_indexes(ddl, &create, &indexes));
  EXPECT_EQ(
      "CREATE TABLE t (id int PRIMARY KEY,v VECTOR(3),KEY k(id),"
      "CONSTRAINT c CHECK(id IN (1,2))) ENGINE=InnoDB",
      create);
  ASSERT_EQ(1U, indexes.size());
  EXPECT_EQ(
      "VECTOR INDEX vi (v) USING IVF_AUX_TABLE "
      "(distance=COSINE,lists=8,encoding=sq8) COMMENT 'a,b()' "
      "/*!80000 INVISIBLE */",
      indexes[0]);
}

TEST(MysqldumpVector, DefersIndexWithItsTrainingOptions) {
  const std::string definition =
      "VECTOR INDEX `aux` (`v`) USING IVF_AUX_TABLE "
      "(distance=EUCLIDEAN, lists=4, encoding=SQ8) COMMENT 'aux,()'";
  const std::string ddl =
      "CREATE TABLE t (`v` VECTOR(1), " + definition + ") ENGINE=InnoDB";
  std::string create;
  std::vector<std::string> indexes;
  ASSERT_TRUE(mysqldump::defer_ivf_indexes(ddl, &create, &indexes));
  EXPECT_EQ("CREATE TABLE t (`v` VECTOR(1)) ENGINE=InnoDB", create);
  ASSERT_EQ(1U, indexes.size());
  EXPECT_EQ(definition, indexes[0]);
}

TEST(MysqldumpVector, QuotedNamesAndEscapes) {
  for (char quote : {'`', '"'}) {
    const std::string q(1, quote);
    const std::string name = q + "a,)" + q + q + "(\n" + q;
    const std::string definition = "VECTOR INDEX " + name + " (" + name +
                                   ") USING IVF_AUX_TABLE(lists=2) COMMENT "
                                   "'quote\\\'comma,) and ''quote'''";
    const std::string ddl = "CREATE TABLE " + name + " (" + name +
                            " VECTOR(3)," + definition + ",id INT)";
    std::string create;
    std::vector<std::string> indexes;
    ASSERT_TRUE(mysqldump::defer_ivf_indexes(ddl, &create, &indexes));
    EXPECT_EQ("CREATE TABLE " + name + " (" + name + " VECTOR(3),id INT)",
              create);
    ASSERT_EQ(1U, indexes.size());
    EXPECT_EQ(definition, indexes[0]);
  }
}

TEST(MysqldumpVector, FirstLastAndMultipleDefinitions) {
  std::string create;
  std::vector<std::string> indexes;
  ASSERT_TRUE(mysqldump::defer_ivf_indexes(
      "CREATE TABLE t (VECTOR INDEX a(v) USING IVF_AUX_TABLE(lists=2),"
      "v VECTOR(3),vector index b(v) using ivf_aux_table(lists=4))",
      &create, &indexes));
  EXPECT_EQ("CREATE TABLE t (v VECTOR(3))", create);
  EXPECT_EQ(2U, indexes.size());
}

TEST(MysqldumpVector, RejectsTruncatedDdlWithoutPublishingPartialOutput) {
  for (const auto *ddl :
       {"CREATE TABLE t (v VECTOR(3)",
        "CREATE TABLE t (v VECTOR(3), COMMENT 'x)",
        "CREATE TABLE t (v VECTOR(3), /* x)", "CREATE TABLE t (v VECTOR(3),)",
        "CREATE TABLE t ()"}) {
    std::string create = "unchanged";
    std::vector<std::string> indexes{"unchanged"};
    EXPECT_FALSE(mysqldump::defer_ivf_indexes(ddl, &create, &indexes));
    EXPECT_EQ("unchanged", create);
    EXPECT_EQ(std::vector<std::string>{"unchanged"}, indexes);
  }
}
}  // namespace
