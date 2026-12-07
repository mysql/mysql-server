// Copyright 2026 Google LLC
// Copyright (c) 2026, Oracle and/or its affiliates.

/** @file include/vector0types.h
 Wrapper class to package vector related types */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "absl/types/span.h"

#include "ut0dbg.h"
#include "vector0tab_service.h"

namespace ib_vector {

/** Private Google search controls, adapted from the common query controls by
IVF_AUX_TABLE. They are not part of the server handler API. */
struct VectorSearchOptions {
  int num_leaves_to_search;
  uint64_t candidate_capacity = 500;
  bool parallel_search = false;
  uint32_t parallel_read_threads = 0;
};

/** Crude vector data (per dimension) */
using VectorDataT = float;

/** Vector data after (scalar) quantization */
using QuantizedDataT = int8_t;

/** Data type (precision) used to measure distance between vectors */
using VectorDistT = float;

/** A vector with its original values */
using Vector = std::vector<VectorDataT>;

/** A quantized vector (using scalar - FP8 - quantization) */
using QuantizedVector = std::vector<QuantizedDataT>;

/** A vector using absl::Span representation, i.e., no ownership */
using VectorSpan = absl::Span<VectorDataT>;

/** A const (immutable members) vector span */
using ConstVectorSpan = absl::Span<const VectorDataT>;

/** A span of a quantized vector */
using QuantizedSpan = absl::Span<QuantizedDataT>;

/** A const span of a quantized vector */
using ConstQuantizedSpan = absl::Span<const QuantizedDataT>;

/** Nearest neighbor query result, as a list of PK-dist pairs */
using Neighbors = std::vector<std::pair<std::string, VectorDistT>>;

/** Supported KMeans index types */
enum class IndexType : uint8_t {
  /* Partition the data and quantize (compress) is using FP8 (4 bytes float gets
  compressed to int_8). This is default. It is a KMeans Tree of two levels (root
  and leafs). Persistence will be supported. */
  TREE_SQ
};

/** Convert an IndexType to a string
@param[in]          index_type    the index type to convert
@return a string representation of the index type */
inline const char *IndexTypeToString(IndexType index_type) {
  switch (index_type) {
    case IndexType::TREE_SQ:
      return "TREE_SQ";
    default:
      return "UNKNOWN";
  }
}

/** Convert a string to an IndexType
@param[in]          str           the string to convert
@return the IndexType representation of the string */
inline IndexType StringToIndexType(std::string str) {
  if (str == "TREE_SQ") {
    return IndexType::TREE_SQ;
  } else {
    // TODO: add an UNKNOWN value to the enum and let the caller decide.
    ut_error;
  }
}

/** Supported KMeans distance measurement algorithms */
enum class DistMeasure : uint8_t {
  DOT,
  COSINE,
  L2_SQUARED,
};

/** Convert a DistMeasure to a string
@param[in]          dist_measure  the distance measure to convert
@return a string representation of the distance measure understanble by the
         KMeans library.
@remarks These strings are !NOT! to be changed, since they are going to be used
         in a proto message consued by the KMeans library. */
inline const char *DistMeasureToString(DistMeasure dist_measure) {
  switch (dist_measure) {
    case DistMeasure::DOT:
      return "DotProductDistance";
    case DistMeasure::COSINE:
      return "CosineDistance";
    case DistMeasure::L2_SQUARED:
      return "SquaredL2Distance";
    default:
      return "UNKNOWN";
  }
}

/** Convert a DistMeasure to a string as provided by the user.
@param[in]          dist_measure  the distance measure to convert
@return a string representation of the distance measure */
inline const char *DistMeasureToUserString(DistMeasure dist_measure) {
  switch (dist_measure) {
    case DistMeasure::DOT:
      return "DOT";
    case DistMeasure::COSINE:
      return "COSINE";
    case DistMeasure::L2_SQUARED:
      return "L2_SQUARED";
    default:
      return "UNKNOWN";
  }
}

/** Convert a string to a DistMeasure
@param[in]          str           the string to convert
@return the DistMeasure representation of the string
@remarks These strings are !NOT! to be changed, since they are going to be used
         in a proto message consued by the KMeans library. */
inline DistMeasure StringToDistMeasure(std::string str) {
  if (str == "DotProductDistance") {
    return DistMeasure::DOT;
  } else if (str == "CosineDistance") {
    return DistMeasure::COSINE;
  } else if (str == "SquaredL2Distance") {
    return DistMeasure::L2_SQUARED;
  } else {
    // TODO: add an UNKNOWN value to the enum and let the caller decide.
    ut_error;
  }
}

/** Index states. */
enum IndexState : uint8_t {
  INDEX_READY_TO_USE,
  INDEX_PENDING_TRAIN,
  INDEX_PENDING_BUILD,
  INDEX_PENDING_LOAD,
  INDEX_NOT_USABLE,
};

inline const char *IndexStateToString(IndexState index_state) {
  switch (index_state) {
    case IndexState::INDEX_READY_TO_USE:
      return "INDEX_READY_TO_USE";
    case IndexState::INDEX_PENDING_TRAIN:
      return "INDEX_PENDING_TRAIN";
    case IndexState::INDEX_PENDING_BUILD:
      return "INDEX_PENDING_BUILD";
    case IndexState::INDEX_PENDING_LOAD:
      return "INDEX_PENDING_LOAD";
    case IndexState::INDEX_NOT_USABLE:
      return "INDEX_NOT_USABLE";
    default:
      return "UNKNOWN";
  }
}

/** Return codes from index calls. */
enum index_err_t : uint8_t {
  SUCCESS,
  NOT_PERMITTED,
  NOT_FOUND,
  ALREADY_EXISTS,
  INDEX_EMPTY,
  NOT_ENOUGH_DATA_POINTS,
  NOT_ENOUGH_MEMORY,
  NOT_IMPLEMENTED,
  KMEANS_ERROR,
};

inline const char *IndexErrToString(index_err_t index_err) {
  switch (index_err) {
    case index_err_t::SUCCESS:
      return "SUCCESS";
    case index_err_t::NOT_PERMITTED:
      return "operation not permitted";
    case index_err_t::NOT_FOUND:
      return "entry not found";
    case index_err_t::ALREADY_EXISTS:
      return "entry already exists";
    case index_err_t::INDEX_EMPTY:
      return "index is empty";
    case index_err_t::NOT_ENOUGH_DATA_POINTS:
      return "not enough data points";
    case index_err_t::NOT_ENOUGH_MEMORY:
      return "not enough memory";
    case index_err_t::NOT_IMPLEMENTED:
      return "not implemented";
    case index_err_t::KMEANS_ERROR:
      return "KMeans internal error";
    default:
      return "UNKNOWN";
  }
}

} /* namespace ib_vector */
