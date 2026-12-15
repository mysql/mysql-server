# Native CMake integration for the InnoDB vector-index proof of concept.
# Upstream provenance and local changes are documented in README.mysql.
IF(NOT (LINUX OR WIN32) OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64")
  MESSAGE(FATAL_ERROR "ScaNN requires Linux or Windows x86-64")
ENDIF()
IF(NOT WITH_PROTOBUF STREQUAL "bundled")
  MESSAGE(FATAL_ERROR "The ScaNN CMake PoC requires WITH_PROTOBUF=bundled")
ENDIF()

IF(MSVC)
  SET(SCANN_OPTIMIZE /O2)
  SET(SCANN_MANY_OPTIONS /O2)
  SET(SCANN_QUIET /w)
ELSE()
  SET(SCANN_OPTIMIZE -O3)
  SET(SCANN_MANY_OPTIONS -O3 -mtune=generic)
  SET(SCANN_QUIET -w)
ENDIF()

SET(HWY_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
SET(HWY_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
SET(HWY_ENABLE_CONTRIB OFF CACHE BOOL "" FORCE)
ADD_SUBDIRECTORY(${CMAKE_SOURCE_DIR}/extra/highway
                 ${CMAKE_BINARY_DIR}/extra/highway EXCLUDE_FROM_ALL)
# ScaNN requires constexpr lanes even when the MySQL server is a Debug build.
TARGET_COMPILE_DEFINITIONS(hwy PUBLIC HWY_IS_DEBUG_BUILD=0)
# ScaNN instantiates Highway's header-only sort kernels and needs this support
# unit for their random seed; it does not use the typed VQSort entry points.
ADD_LIBRARY(scann_hwy_sort STATIC
  ${CMAKE_SOURCE_DIR}/extra/highway/hwy/contrib/sort/vqsort.cc)
TARGET_LINK_LIBRARIES(scann_hwy_sort PUBLIC hwy)
TARGET_COMPILE_OPTIONS(scann_hwy_sort PRIVATE ${SCANN_QUIET})

# Generate in the binary tree, using MySQL's protoc and protobuf runtime.
FILE(GLOB_RECURSE SCANN_PROTOS CONFIGURE_DEPENDS "scann/*.proto")
LIST(FILTER SCANN_PROTOS EXCLUDE REGEX "/scann_ops/")
SET(SCANN_GENERATED)
FOREACH(PROTO IN LISTS SCANN_PROTOS)
  FILE(RELATIVE_PATH REL "${CMAKE_CURRENT_SOURCE_DIR}" "${PROTO}")
  STRING(REGEX REPLACE "\\.proto$" ".pb.cc" CC "${REL}")
  STRING(REGEX REPLACE "\\.proto$" ".pb.h" HH "${REL}")
  LIST(APPEND SCANN_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated/${CC}")
  ADD_CUSTOM_COMMAND(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/${CC}"
           "${CMAKE_CURRENT_BINARY_DIR}/generated/${HH}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/generated"
    COMMAND $<TARGET_FILE:protoc>
      --experimental_editions
      --cpp_out=lite:${CMAKE_CURRENT_BINARY_DIR}/generated
      -I ${CMAKE_CURRENT_SOURCE_DIR} -I ${PROTOBUF_INCLUDE_DIR}
      ${PROTO}
    DEPENDS protoc ${SCANN_PROTOS}
    VERBATIM)
ENDFOREACH()
ADD_LIBRARY(scann_proto_lib STATIC ${SCANN_GENERATED})
TARGET_INCLUDE_DIRECTORIES(scann_proto_lib SYSTEM PUBLIC
  ${CMAKE_CURRENT_BINARY_DIR}/generated)
TARGET_LINK_LIBRARIES(scann_proto_lib PUBLIC ext::libprotobuf-lite)
ADD_DEPENDENCIES(protobuf_generated_all scann_proto_lib)

INCLUDE(sources.cmake)
# Equivalent to upstream hashes/internal/template_sharding.bzl.
FILE(GLOB SCANN_KERNEL_TEMPLATES CONFIGURE_DEPENDS
  "scann/hashes/internal/bazel_templates/*.tpl.cc")
FOREACH(TEMPLATE IN LISTS SCANN_KERNEL_TEMPLATES)
  GET_FILENAME_COMPONENT(KERNEL "${TEMPLATE}" NAME_WE)
  FILE(READ "${TEMPLATE}" TEMPLATE_TEXT)
  SET_PROPERTY(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${TEMPLATE}")
  FOREACH(BATCH_SIZE RANGE 1 9)
    STRING(REPLACE "{BATCH_SIZE}" "${BATCH_SIZE}" KERNEL_TEXT "${TEMPLATE_TEXT}")
    SET(KERNEL_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/${KERNEL}_${BATCH_SIZE}.cc")
    FILE(CONFIGURE OUTPUT "${KERNEL_SOURCE}" CONTENT "${KERNEL_TEXT}" @ONLY)
    LIST(APPEND SCANN_SOURCES "${KERNEL_SOURCE}")
    # Upstream requires optimization to avoid enormous debug stack frames.
    SET_SOURCE_FILES_PROPERTIES("${KERNEL_SOURCE}" PROPERTIES COMPILE_OPTIONS ${SCANN_OPTIMIZE})
  ENDFOREACH()
ENDFOREACH()
SET_SOURCE_FILES_PROPERTIES(scann/hashes/internal/lut16_avx512_swizzle.cc
  PROPERTIES COMPILE_OPTIONS ${SCANN_OPTIMIZE})
IF(NOT MSVC)
SET_SOURCE_FILES_PROPERTIES(scann/hashes/internal/asymmetric_hashing_impl_omit_frame_pointer.cc
  PROPERTIES COMPILE_OPTIONS -fomit-frame-pointer)
ENDIF()
SET_SOURCE_FILES_PROPERTIES(
  scann/distance_measures/many_to_many/many_to_many_double.cc
  scann/distance_measures/many_to_many/many_to_many_float.cc
  scann/distance_measures/many_to_many/many_to_many_fixed8.cc
  scann/distance_measures/many_to_many/many_to_many_orthogonality_amplification.cc
  scann/distance_measures/many_to_many/many_to_many_sfp8.cc
  PROPERTIES COMPILE_OPTIONS "${SCANN_MANY_OPTIONS}")
IF(NOT MSVC)
  SET_SOURCE_FILES_PROPERTIES(scann/distance_measures/one_to_one/limited_inner_product.cc
    PROPERTIES COMPILE_OPTIONS -fno-tree-vectorize)
ENDIF()
SET(scann_compile_targets scann_mysql)
IF(LINUX AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
   (WITH_LTO OR CMAKE_COMPILER_FLAG_WITH_LTO))
  # GCC LTO can leave weak references to ScaNN's explicitly instantiated
  # mutator methods. A weak reference alone does not pull the defining
  # object out of a static archive. Keep those objects in a separate archive
  # so the final link can include all four without pulling in all of ScaNN.
  SET(scann_mutator_sources
    scann/base/single_machine_base_mutator.cc
    scann/brute_force/brute_force_mutator.cc
    scann/data_format/dataset_mutator.cc
    scann/hashes/asymmetric_hashing2/searcher_mutator.cc)
  LIST(REMOVE_ITEM SCANN_SOURCES ${scann_mutator_sources})
  ADD_LIBRARY(scann_mutators STATIC ${scann_mutator_sources})
  LIST(APPEND scann_compile_targets scann_mutators)
ENDIF()
ADD_LIBRARY(scann_mysql STATIC ${SCANN_SOURCES}
  ${CMAKE_SOURCE_DIR}/kmeans_interface/scann_interface.cc)
SET_PROPERTY(GLOBAL APPEND PROPERTY JOB_POOLS scann_compile=8)
FOREACH(target IN LISTS scann_compile_targets)
  SET_PROPERTY(TARGET ${target} PROPERTY JOB_POOL_COMPILE scann_compile)
  TARGET_INCLUDE_DIRECTORIES(${target} SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/extra/eigen
    ${CMAKE_SOURCE_DIR}/extra/googletest/googletest-1.17.0/googletest/include)
  TARGET_INCLUDE_DIRECTORIES(${target} PUBLIC ${CMAKE_SOURCE_DIR}/kmeans_interface)
  TARGET_LINK_LIBRARIES(${target} PUBLIC scann_proto_lib PRIVATE
    scann_hwy_sort absl::base absl::flags absl::flags_parse absl::flat_hash_map
    absl::flat_hash_set absl::log absl::check absl::status absl::statusor
    absl::strings absl::str_format absl::synchronization absl::time
    absl::random_random absl::hash)
  # Match the contribution's x86 baseline; portability beyond this is follow-up.
  # The CPU detector requires this platform macro even when -mavx2 is enabled.
  TARGET_COMPILE_DEFINITIONS(${target} PRIVATE PLATFORM_IS_X86)
  IF(MSVC)
    TARGET_COMPILE_DEFINITIONS(${target} PRIVATE PLATFORM_WINDOWS)
    TARGET_COMPILE_OPTIONS(${target} PRIVATE /arch:AVX2 /bigobj /w)
  ELSE()
    TARGET_COMPILE_OPTIONS(${target} PRIVATE
      -mavx2 -mfma -msse4.1 -fpermissive -flax-vector-conversions -w)
  ENDIF()
ENDFOREACH()
IF(TARGET scann_mutators)
  # Name the archive by path so CMake does not expand its transitive link
  # dependencies inside --whole-archive. scann_mysql already supplies them.
  ADD_DEPENDENCIES(scann_mysql scann_mutators)
  TARGET_LINK_LIBRARIES(scann_mysql INTERFACE
    "-Wl,--push-state,--whole-archive" "$<TARGET_FILE:scann_mutators>"
    "-Wl,--pop-state")
ENDIF()
TARGET_COMPILE_OPTIONS(scann_proto_lib PRIVATE ${SCANN_QUIET})

ADD_EXECUTABLE(scann_mysql_smoke EXCLUDE_FROM_ALL mysql_smoke.cc)
TARGET_LINK_LIBRARIES(scann_mysql_smoke PRIVATE scann_mysql scann_hwy_sort)
TARGET_INCLUDE_DIRECTORIES(scann_mysql_smoke SYSTEM PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_SOURCE_DIR}/extra/eigen
  ${CMAKE_SOURCE_DIR}/extra/googletest/googletest-1.17.0/googletest/include)
TARGET_COMPILE_DEFINITIONS(scann_mysql_smoke PRIVATE PLATFORM_IS_X86)
IF(MSVC)
  TARGET_COMPILE_OPTIONS(scann_mysql_smoke PRIVATE /arch:AVX2 /bigobj /w)
ELSE()
  # The artifact layout checks include the same SIMD headers as scann_mysql.
  TARGET_COMPILE_OPTIONS(scann_mysql_smoke PRIVATE
    -mavx2 -mfma -msse4.1 -fpermissive -flax-vector-conversions
    -Wno-deprecated-declarations)
ENDIF()
