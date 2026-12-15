# Copyright (c) 2025, Alibaba and/or its affiliates. All Rights Reserved.
#
# This program is free software; you can redistribute it and/or modify it under
# the terms of the GNU General Public License, version 2.0, as published by the
# Free Software Foundation.
#
# This program is also distributed with certain software (including but not
# limited to OpenSSL) that is licensed under separate terms, as designated in a
# particular file or component or in included license documentation. The authors
# of MySQL hereby grant you an additional permission to link the program and
# your derivative works with the separately licensed software that they have
# included with MySQL.
#
# This program is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
# FOR A PARTICULAR PURPOSE. See the GNU General Public License, version 2.0,
# for more details.
#
# You should have received a copy of the GNU General Public License along with
# this program; if not, write to the Free Software Foundation, Inc.,
# 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA

OPTION(WITH_DUCKDB_STORAGE_ENGINE "Enable the embedded DuckDB storage engine"
  OFF)
SET(HAVE_DUCKDB OFF)
SET(DUCKDB_LIBRARY "")

IF(WITH_DUCKDB_STORAGE_ENGINE AND NOT WITHOUT_SERVER AND NOT LINUX)
  MESSAGE(FATAL_ERROR
    "DuckDB currently supports Linux server builds only. "
    "Use -DWITH_DUCKDB_STORAGE_ENGINE=OFF on this platform.")
ENDIF()

# Extract once per verified combination of archive and integration patches. The
# include directory must exist when CMake generates imported target properties.
FUNCTION(MYSQL_UNPACK_DUCKDB package build_root source_out key_out)
  SET(archive "${package}/duckdb-8a66223119.tar.xz")
  SET(expected "aa2bb61bc31296217d3ec2e80d15647e0308d51d9db94087ef35397225ad73eb")
  FILE(SHA256 "${archive}" actual)
  IF(NOT actual STREQUAL expected)
    MESSAGE(FATAL_ERROR "DuckDB source archive checksum mismatch: ${archive}")
  ENDIF()

  SET(patches
    "${package}/patches/01-complete-profiling-timer.patch"
    "${package}/patches/02-parse-cgroup-memory-limits.patch"
    "${package}/patches/03-detect-native-platform.patch"
    "${package}/patches/04-disable-external-extension-loading.patch"
    "${package}/patches/05-export-static-bundle-inputs.patch"
    "${package}/patches/06-format-day-ordinal.patch")
  SET_PROPERTY(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${archive}" ${patches})
  SET(fingerprint "${actual}")
  FOREACH(patch IN LISTS patches)
    FILE(SHA256 "${patch}" digest)
    STRING(APPEND fingerprint ":${digest}")
  ENDFOREACH()
  STRING(SHA256 key "${fingerprint}")
  STRING(SUBSTRING "${key}" 0 16 key)
  SET(root "${build_root}/source-${key}")
  SET(source "${root}/duckdb-8a66223119")
  FILE(MAKE_DIRECTORY "${build_root}")
  FILE(LOCK "${build_root}/extract.lock" GUARD FUNCTION TIMEOUT 180)
  IF(NOT EXISTS "${root}/.ready")
    SET(tmp "${root}.tmp")
    FILE(REMOVE_RECURSE "${tmp}")
    FILE(MAKE_DIRECTORY "${tmp}")
    EXECUTE_PROCESS(COMMAND "${CMAKE_COMMAND}" -E env LC_ALL=C.UTF-8
      "${CMAKE_COMMAND}" -E tar xf "${archive}"
      WORKING_DIRECTORY "${tmp}" RESULT_VARIABLE err)
    IF(err OR NOT EXISTS "${tmp}/duckdb-8a66223119/CMakeLists.txt")
      MESSAGE(FATAL_ERROR "Could not unpack ${archive}")
    ENDIF()
    FIND_PROGRAM(DUCKDB_PATCH_EXECUTABLE patch)
    IF(patches AND NOT DUCKDB_PATCH_EXECUTABLE)
      MESSAGE(FATAL_ERROR "Building the embedded DuckDB requires the patch utility")
    ENDIF()
    FOREACH(patch IN LISTS patches)
      EXECUTE_PROCESS(COMMAND "${DUCKDB_PATCH_EXECUTABLE}" -p1 --batch --forward
          --fuzz=0 -i "${patch}"
        WORKING_DIRECTORY "${tmp}/duckdb-8a66223119" RESULT_VARIABLE err)
      IF(err)
        MESSAGE(FATAL_ERROR "Could not apply DuckDB patch ${patch}")
      ENDIF()
    ENDFOREACH()
    FILE(WRITE "${tmp}/.ready" "${fingerprint}\n")
    FILE(RENAME "${tmp}" "${root}")
  ENDIF()
  SET(${source_out} "${source}" PARENT_SCOPE)
  SET(${key_out} "${key}" PARENT_SCOPE)
ENDFUNCTION()

FUNCTION(MYSQL_CHECK_DUCKDB)
  INCLUDE(ExternalProject)
  SET(root "${CMAKE_BINARY_DIR}/extra/duckdb")
  MYSQL_UNPACK_DUCKDB("${CMAKE_SOURCE_DIR}/extra/duckdb" "${root}" source key)
  SET(binary "${root}/build-${key}")
  IF(CMAKE_CONFIGURATION_TYPES)
    SET(output "${binary}/$<CONFIG>/libduckdb_bundle.a")
  ELSE()
    SET(output "${binary}/libduckdb_bundle.a")
  ENDIF()
  ExternalProject_Add(duckdb_proj
    PREFIX "${root}/project-${key}"
    SOURCE_DIR "${source}"
    BINARY_DIR "${binary}"
    DOWNLOAD_COMMAND ""
    UPDATE_COMMAND ""
    CMAKE_ARGS
      "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}"
      "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
      "-DCMAKE_AR=${CMAKE_AR}"
      "-DCMAKE_RANLIB=${CMAKE_RANLIB}"
      "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
      "-DMYSQL_DUCKDB_BUNDLE_MANIFEST=${binary}/bundle-inputs"
      -DOVERRIDE_GIT_DESCRIBE=v1.5.1-736-g8a66223119
      -DBUILD_SHELL=OFF -DBUILD_UNITTESTS=OFF -DBUILD_PYTHON=OFF
      -DBUILD_JEMALLOC=OFF -DEXTENSION_STATIC_BUILD=ON -DDISABLE_EXTENSION_LOAD=ON
      "-DENABLE_SANITIZER=${WITH_ASAN}" "-DENABLE_UBSAN=${WITH_UBSAN}"
      "-DENABLE_THREAD_SANITIZER=${WITH_TSAN}"
    BUILD_COMMAND "${CMAKE_COMMAND}" --build <BINARY_DIR> --config $<CONFIG>
      --target mysql_duckdb_bundle_inputs
      COMMAND "${CMAKE_COMMAND}"
        "-DDUCKDB_ARCHIVES_FILE=${binary}/bundle-inputs-$<CONFIG>.list"
        "-DDUCKDB_BUNDLE=${output}" "-DDUCKDB_AR=${CMAKE_AR}"
        -P "${CMAKE_SOURCE_DIR}/cmake/duckdb_bundle.cmake"
    BUILD_BYPRODUCTS "${output}"
    INSTALL_COMMAND ""
    BUILD_ALWAYS ON
    LOG_CONFIGURE ON LOG_BUILD ON LOG_OUTPUT_ON_FAILURE ON)

  ADD_LIBRARY(libduckdb STATIC IMPORTED GLOBAL)
  IF(CMAKE_CONFIGURATION_TYPES)
    FOREACH(config IN LISTS CMAKE_CONFIGURATION_TYPES)
      STRING(TOUPPER "${config}" upper)
      SET_PROPERTY(TARGET libduckdb APPEND PROPERTY IMPORTED_CONFIGURATIONS "${config}")
      SET_PROPERTY(TARGET libduckdb PROPERTY IMPORTED_LOCATION_${upper}
        "${binary}/${config}/libduckdb_bundle.a")
    ENDFOREACH()
  ELSE()
    SET_PROPERTY(TARGET libduckdb PROPERTY IMPORTED_LOCATION "${output}")
  ENDIF()
  SET_TARGET_PROPERTIES(libduckdb PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${source}/src/include"
    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${source}/src/include")
  ADD_DEPENDENCIES(libduckdb duckdb_proj)
  SET(HAVE_DUCKDB ON PARENT_SCOPE)
  SET(DUCKDB_LIBRARY libduckdb PARENT_SCOPE)
ENDFUNCTION()
