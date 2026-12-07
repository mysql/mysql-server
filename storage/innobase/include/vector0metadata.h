/*****************************************************************************

Copyright (c) 2026, Oracle and/or its affiliates.

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU General Public License, version 2.0, as published by the
Free Software Foundation.

This program is designed to work with certain software (including
but not limited to OpenSSL) that is licensed under separate terms,
as designated in a particular file or component or in included license
documentation. The authors of MySQL hereby grant you an additional
permission to link your derivative works with the separately licensed
software that they have either included with the program or referenced in the
documentation.

This program is distributed in the hope that it will be useful, but WITHOUT
ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with
this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA

*****************************************************************************/

#pragma once

#include <cstdint>
#include <optional>
#include <type_traits>

#include "vector-common/vector_index_types.h"

/** Stable InnoDB backend identifiers, independent of ha_key_alg. */
enum enum_vector_index_algorithm : uint32_t {
  VECTOR_INDEX_ALGORITHM_NONE = 0,
  VECTOR_INDEX_ALGORITHM_IVF_AUX_TABLE = 2
};

/** Validated vector definition using the current SQL/DD option representation.
This is not a promise that future algorithms share IVF's option set.
SQL/DD parsing constructs
this value before creating the owned index instance. It is copied into that
instance and never stored on ordinary dictionary indexes. Dimensions come from
the indexed SQL column/key definition, not from B-tree prefix metadata. This
in-memory value does not introduce a new persisted metadata representation. */
struct innobase_vector_metadata {
  uint32_t version{0};
  enum_vector_index_algorithm algorithm{VECTOR_INDEX_ALGORITHM_NONE};
  enum_vector_index_distance distance{VECTOR_INDEX_DISTANCE_NONE};
  /** Backend-specific options. Each backend defines absence/defaults. */
  std::optional<Vector_index_encoding> encoding;
  std::optional<uint64_t> lists;
  uint32_t dimensions{0};

  uint32_t byte_length() const { return dimensions * sizeof(float); }
};

static_assert(std::is_trivially_copyable_v<innobase_vector_metadata>);
