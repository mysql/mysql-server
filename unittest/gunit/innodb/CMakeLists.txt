# Copyright (c) 2013, 2026, Oracle and/or its affiliates.
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License, version 2.0,
# as published by the Free Software Foundation.
#
# This program is designed to work with certain software (including
# but not limited to OpenSSL) that is licensed under separate terms,
# as designated in a particular file or component or in included license
# documentation.  The authors of MySQL hereby grant you an additional
# permission to link the program and your derivative works with the
# separately licensed software that they have either included with
# the program or referenced in the documentation.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License, version 2.0, for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

INCLUDE_DIRECTORIES(
  ${CMAKE_SOURCE_DIR}/sql
  ${CMAKE_SOURCE_DIR}/storage/innobase/include
)

INCLUDE(${CMAKE_SOURCE_DIR}/storage/innobase/innodb.cmake)

IF(WITH_LTO OR CMAKE_COMPILER_FLAG_WITH_LTO)
  IF(MY_COMPILER_IS_GNU)
    # -Walloc-size-larger-than=PTRDIFF_MAX is enabled by default.
    STRING_APPEND(CMAKE_EXE_LINKER_FLAGS " -Wno-alloc-size-larger-than")
  ENDIF()
ENDIF()

IF(MY_COMPILER_IS_GNU AND FPROFILE_USE)
  IF(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 14)
    STRING_APPEND(CMAKE_CXX_FLAGS " -Wno-error=alloc-size-larger-than=")
  ENDIF()
ENDIF()

SET(TESTS
  #example
  dict0boot
  fil_path
  fts0vlc
  ha_innodb
  fts0fts
  log0log
  log0redo
  mem0mem
  os0file
  os0thread-create
  rem0rec
  srv0conc
  sync0rw
  vector0interface
  ut0bitset
  ut0crc32
  ut0lock_free_hash
  ut0math
  ut0mem
  ut0new
  ut0object_cache
  ut0per_thread
  ut0prefix_cache
  ut0rbt
  ut0rnd
)

# Treat warnings as errors on MSVC for InnoDB's unittests
IF(MSVC AND NOT WIN32_CLANG)
  ADD_COMPILE_OPTIONS("/WX")
ENDIF()

# Fixes "C1128: number of sections exceeded object file format limit" in MSVC
IF(MSVC)
  ADD_COMPILE_FLAGS(
    ut0new-t.cc
    COMPILE_FLAGS "/bigobj"
    )
ENDIF()

# WITH_IVF_AUX_TABLE is otherwise defined only in the storage/innobase directory.
# Enable the existing conditional backend-ownership checks in both the merged
# unit executable and the standalone vector0interface test when TAB is built.
IF(WITH_IVF_AUX_TABLE)
  SET_PROPERTY(SOURCE vector0interface-t.cc APPEND PROPERTY
    COMPILE_DEFINITIONS WITH_IVF_AUX_TABLE)
ENDIF()

LIST(TRANSFORM TESTS APPEND "-t.cc" OUTPUT_VARIABLE ALL_INNODB_TESTS)

MYSQL_ADD_EXECUTABLE(merge_innodb_tests-t ${ALL_INNODB_TESTS}
  DEPENDENCIES GenError
  ENABLE_EXPORTS
  ADD_TEST merge_innodb_tests-t
  EXCLUDE_FROM_GCOV
  LINK_LIBRARIES gunit_large server_unittest_library
  ${LINK_FILESYSTEM_LIBRARY}
  )

# Download TBB from https://www.threadingbuildingblocks.org
#SET(TBB_INCDIR /path/to/tbb43_20150611oss/include)
#SET(TBB_LIBDIR /path/to/tbb43_20150611oss/build/linux_intel64_gcc_cc4.9.1_libc2.12_kernel2.6.39_release)
#TARGET_LINK_LIBRARIES(merge_innodb_tests-t tbb -L${TBB_LIBDIR} -Wl,-rpath=${TBB_LIBDIR})
#INCLUDE_DIRECTORIES(${TBB_INCDIR})

FOREACH(test ${TESTS})
  MYSQL_ADD_EXECUTABLE(${test}-t ${test}-t.cc
    ENABLE_EXPORTS
    EXCLUDE_FROM_ALL
    SKIP_INSTALL
    LINK_LIBRARIES gunit_large server_unittest_library
    ${LINK_FILESYSTEM_LIBRARY}
    DEPENDENCIES GenError
    ADD_GCOV_TEST ${test}
    )
ENDFOREACH()

ADD_SUBDIRECTORY(lob)
