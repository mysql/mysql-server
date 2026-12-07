/* Copyright (c) 2026, Oracle and/or its affiliates.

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

#pragma once

#include <utility>

/** Logical vector-index options shared by SQL/DD and storage engines.
These identifiers describe the user-visible definition. Each backend validates
its supported subset and maps these values to its private storage/runtime
representations; their numeric values are not an on-disk encoding contract. */
enum enum_vector_index_distance : unsigned char {
  VECTOR_INDEX_DISTANCE_NONE = 0,
  VECTOR_INDEX_DISTANCE_EUCLIDEAN = 1,
  VECTOR_INDEX_DISTANCE_COSINE = 2,
  VECTOR_INDEX_DISTANCE_DOT = 3,
  VECTOR_INDEX_DISTANCE_MANHATTAN = 4,
  VECTOR_INDEX_DISTANCE_EUCLIDEAN_SQUARED = 5
};

/** Encodings recognized by SQL. Each backend validates its supported subset. */
enum class Vector_index_encoding : unsigned char { FLAT, SQ8 };

/** Canonical names shared by SQL validation, DD serialization and SHOW.
Callers decide whether input is case-insensitive SQL or strict canonical DD. */
inline constexpr std::pair<enum_vector_index_distance, const char *>
    vector_index_distance_names[] = {
        {VECTOR_INDEX_DISTANCE_EUCLIDEAN, "EUCLIDEAN"},
        {VECTOR_INDEX_DISTANCE_COSINE, "COSINE"},
        {VECTOR_INDEX_DISTANCE_DOT, "DOT"},
        {VECTOR_INDEX_DISTANCE_MANHATTAN, "MANHATTAN"},
        {VECTOR_INDEX_DISTANCE_EUCLIDEAN_SQUARED, "EUCLIDEAN_SQUARED"}};

struct Vector_index_encoding_name {
  Vector_index_encoding value;
  const char *canonical;
  const char *sql;
};

// DD uses uppercase names; SHOW retains the lowercase SQL spelling.
inline constexpr Vector_index_encoding_name vector_index_encoding_names[] = {
    {Vector_index_encoding::FLAT, "FLAT", "flat"},
    {Vector_index_encoding::SQ8, "SQ8", "sq8"}};

/** Return nullptr for an invalid value, including the absent-distance marker.
 */
inline constexpr const char *vector_index_distance_name(
    enum_vector_index_distance distance) {
  for (const auto &[value, name] : vector_index_distance_names) {
    if (value == distance) return name;
  }
  return nullptr;
}

/** Return nullptr for an invalid encoding. */
inline constexpr const Vector_index_encoding_name *vector_index_encoding_name(
    Vector_index_encoding encoding) {
  for (const auto &name : vector_index_encoding_names) {
    if (name.value == encoding) return &name;
  }
  return nullptr;
}
