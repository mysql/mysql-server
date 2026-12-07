/* Copyright (c) 2013, 2026, Oracle and/or its affiliates.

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

#include "my_config.h"

#include <gtest/gtest.h>
#include <memory>
#include <vector>

#include "sql/dd/dd.h"
#include "sql/dd/impl/types/column_impl.h"
#include "sql/dd/impl/types/index_impl.h"
#include "sql/dd/impl/types/table_impl.h"
#include "sql/dd/properties.h"
#include "sql/dd/types/column.h"
#include "unittest/gunit/test_utils.h"

namespace dd_columns_unittest {

class ColumnsTest : public ::testing::Test {
 protected:
  typedef dd::Collection<dd::Column *> Column_collection;
  Column_collection m_columns;
  dd::Table_impl *m_table;

  void SetUp() override {
    m_table = dynamic_cast<dd::Table_impl *>(dd::create_object<dd::Table>());
  }

  void TearDown() override { delete m_table; }

  dd::Column *add_column() { return m_table->add_column(); }

  const dd::Column *get_column(const dd::String_type &name) {
    return m_table->get_column(name);
  }

  const Column_collection &columns() { return *m_table->columns(); }

  ColumnsTest() = default;

 private:
  ColumnsTest(ColumnsTest const &) = delete;
  ColumnsTest &operator=(ColumnsTest const &) = delete;
};

TEST_F(ColumnsTest, VectorIndexDiscriminators) {
  dd::Column *column = add_column();
  column->set_name("v");
  column->set_type(dd::enum_column_types::VECTOR);
  auto *index = dynamic_cast<dd::Index_impl *>(m_table->add_index());
  index->set_name("vi");
  index->set_engine("InnoDB");
  index->add_element(column);
  index->options().set("flags", uint32_t{7});
  uint32_t flags = 0;
  ASSERT_FALSE(index->options().get("flags", &flags));
  EXPECT_EQ(7U, flags);
  EXPECT_FALSE(index->options().valid_key("future_backend_option"));
  index->options().set("distance", dd::String_type("EUCLIDEAN"));
  index->options().set("encoding", dd::String_type("SQ8"));
  index->options().set("lists", uint64_t{5000});
  // Property storage does not depend on when the index type is assigned.
  index->set_type(dd::Index::IT_VECTOR);
  for (const auto algorithm : {dd::Index::IA_IVF_AUX_TABLE}) {
    index->set_algorithm(algorithm);
    EXPECT_FALSE(index->validate());
  }
  index->set_algorithm(dd::Index::IA_BTREE);
  my_testing::Server_initializer::set_expected_error(ER_INVALID_DD_OBJECT);
  EXPECT_TRUE(index->validate());
  my_testing::Server_initializer::set_expected_error(0);

  index->set_type(dd::Index::IT_MULTIPLE);
  EXPECT_TRUE(index->options().exists("distance"));
  EXPECT_TRUE(index->options().exists("encoding"));
  EXPECT_TRUE(index->options().exists("lists"));
  ASSERT_FALSE(index->options().get("flags", &flags));
  EXPECT_EQ(7U, flags);
  for (const auto algorithm : {dd::Index::IA_IVF_AUX_TABLE}) {
    index->set_algorithm(algorithm);
    my_testing::Server_initializer::set_expected_error(ER_INVALID_DD_OBJECT);
    EXPECT_TRUE(index->validate());
    my_testing::Server_initializer::set_expected_error(0);
  }
  // The DD whitelist describes property storage, not SQL option applicability.
  index->set_algorithm(dd::Index::IA_SE_SPECIFIC);
  EXPECT_FALSE(index->options().valid_key("future_backend_option"));
  EXPECT_FALSE(index->validate());
}

TEST_F(ColumnsTest, ColumnsConstIterator) {
  dd::Column *c1 = add_column();
  c1->set_name("col1");

  dd::Column *c2 = add_column();
  c2->set_name("col2");

  dd::Column *c3 = add_column();
  c3->set_name("Col3");

  dd::Column *c4 = add_column();
  c4->set_name("col3");

  dd::Column *c5 = add_column();
  c5->set_name("col4");

  const dd::Column *found_c3 = get_column("Col3");
  // Column names are case insensitive
  const dd::Column *found_c3_2 = get_column("col3");
  const dd::Column *found_c5 = get_column("col4");

  EXPECT_TRUE(found_c3 == c3);
  EXPECT_TRUE(found_c3_2 == c3);
  EXPECT_TRUE(found_c5 == c5);
}

TEST_F(ColumnsTest, Collection) {
  dd::Column *c1 = add_column();
  c1->set_name("col1");

  dd::Column *c2 = add_column();
  c2->set_name("col2");

  dd::Column *c3 = add_column();
  c3->set_name("Col3");

  dd::Column *c4 = add_column();
  c4->set_name("col3");

  dd::Column *c5 = add_column();
  c5->set_name("col4");

  EXPECT_EQ(c1, columns().front());
  EXPECT_EQ(c5, columns().back());
  EXPECT_EQ(c1, columns()[0]);
  EXPECT_EQ(c2, columns()[1]);
  EXPECT_EQ(c3, columns()[2]);
  EXPECT_EQ(c4, columns()[3]);
  EXPECT_EQ(c5, columns()[4]);
}

//
// Bug#Bug#36357937: Contribution: fix typo change ENUM to SET
//
TEST_F(ColumnsTest, ValidateEnum) {
  dd::Column *c1 = add_column();
  c1->set_name("col1");
  c1->set_collation_id(42);
  c1->set_type(dd::enum_column_types::ENUM);
  my_testing::Server_initializer::set_expected_error(ER_INVALID_DD_OBJECT);
  EXPECT_TRUE(dynamic_cast<dd::Column_impl *>(c1)->validate());
  my_testing::Server_initializer::set_expected_error(0);
}

TEST_F(ColumnsTest, ValidateSet) {
  dd::Column *c1 = add_column();
  c1->set_name("col1");
  c1->set_collation_id(42);
  c1->set_type(dd::enum_column_types::SET);
  my_testing::Server_initializer::set_expected_error(ER_INVALID_DD_OBJECT);
  EXPECT_TRUE(dynamic_cast<dd::Column_impl *>(c1)->validate());
  my_testing::Server_initializer::set_expected_error(0);
}

}  // namespace dd_columns_unittest
