/* Copyright (c) 2026, Percona and/or its affiliates.
   Copyright (c) 2026, Oracle and/or its affiliates.

   Modified by Oracle on 2026-11-10: use double-only arithmetic, preserve
   SQL vector semantics, and adapt CPU dispatch and portability handling.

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

/**
  @file vector-common/vector_distance.cc

  Euclidean, cosine and dot-product distance for VECTOR columns
  (float32).

  Public entry points — vector_distance_euclidean_squared(),
  vector_distance_cosine() and vector_distance_dot()
  — are declared in vector-common/vector_distance.h.  Call
  init_vector_distance_functions() once before first use so the dispatch
  pointers are set to the best kernel for the host CPU.

  Same result on every tier
  -------------------------
  Keep sixteen logical accumulators in double, adding dimensions l, l+16,
  l+32, ... to lane l in that order. SIMD only changes how many independent
  lanes execute in one instruction. Reduce the sixteen lanes with the same
  binary tree on every CPU: pair lanes at distances 8, 4, 2, then 1. Finally
  add the remaining dims % 16 dimensions in order, also in double.

  This changes the addition order from the old sequential SQL loop; it does
  not promise its exact bits. It preserves double accumulation and gives
  every supported CPU tier the same arithmetic graph. Compile this file
  with floating-point contraction disabled so an FMA cannot change rounding.

  Why always double?
  ------------------
  The original Percona kernel starts with float accumulators and recomputes
  in double for tiny/nonfinite sums. Ordinary finite sums can still lose
  significant accuracy: for nearly parallel vectors the cosine distance is
  the small difference between one and a quotient close to one. Float-lane
  rounding can reverse the order of distinct distances in our high-dimensional
  SQL ranking test without triggering that fallback. Accumulating in double
  retains the SQL function's existing precision and removes both the fallback
  decision and the possibility of scanning the inputs twice.

  All kernels accept const char * and any byte alignment: loads use memcpy,
  which compiles to an unaligned load.

  Tiers
  -----
  +----------+---------------------------------+---------------------------+
  | Tier     | Platform                        | Double lanes per register |
  +----------+---------------------------------+---------------------------+
  | Scalar   | any (the only one on _WIN32)    | 1                         |
  | Sse42    | x86_64 with SSE4.2              | 2                         |
  | Avx2     | x86_64 with AVX2                | 4                         |
  | Avx512f  | x86_64 with AVX-512F            | 8                         |
  | Neon     | aarch64 (baseline)              | 2                         |
  +----------+---------------------------------+---------------------------+

  The SIMD tiers use GCC/Clang vector extensions; the kernel templates are
  inlined into one function per tier with the tier's target attribute, so this
  translation unit stays at the baseline ISA.  SVE2 hosts use NEON: a fixed
  lane layout does not map onto SVE's runtime vector length.

  Euclidean kernels return sum((a[i]-b[i])²) without sqrt.  SQL applies
  std::sqrt for L2/EUCLIDEAN. Squared distance is an internal helper.

  Cosine distance returns +Inf as a sentinel when either vector has zero norm
  (undefined cosine); the SQL layer (Item_func_vector_distance::val_real)
  detects it via std::isinf and maps it to NULL.  Other results are clamped to
  [0, 2], the range of 1 - cos.
*/

#include "vector-common/vector_distance.h"

#if defined(__GNUC__) && __GNUC__ < 15 && !defined(__clang__) && \
    defined(__x86_64__) && !defined(_WIN32)
#include <immintrin.h>
#endif

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#include "mysql/attribute.h"  // MY_ATTRIBUTE

// Preserve separate multiply/add rounding even when the target enables
// FMA. The Clang pragma also covers clang-cl, which does not receive the
// GCC-style CMake flag. MSVC may contract under /fp:precise.
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

// Platform guards — mirror ut0crc32.h:53-69
//
// On _WIN32 (x64 and ARM64) SIMD tiers are not wired up; scalar-only,
// same pragmatic approach as CRC32_DEFAULT in ut0crc32.h.
#if !defined(_WIN32)
#if defined(__x86_64__) || defined(_M_X64)
#define VECTOR_DISTANCE_x86_64
#elif defined(__aarch64__) || defined(_M_ARM64)
#define VECTOR_DISTANCE_AARCH64
#endif
#endif

// GCC and Clang (which also defines __GNUC__); MSVC takes the #else branch.
#if defined(__GNUC__)
#define VECTOR_DISTANCE_UNROLL _Pragma("GCC unroll 16")
// Converts a float vector to the double vector type T, lane by lane.
#define VECTOR_DISTANCE_TO_DOUBLE(v, T) __builtin_convertvector(v, T)
#else
#define VECTOR_DISTANCE_UNROLL
// Only the scalar tier is built here and never instantiates the conversion,
// but MSVC parses template bodies, and __builtin_convertvector takes a type.
#define VECTOR_DISTANCE_TO_DOUBLE(v, T) static_cast<T>(v)
#endif

namespace {

enum class Metric { Euclidean, Cosine, Dot };

// SQL operands contain native float32 values: TO_VECTOR writes native floats,
// and Field_vector::val_str() converts the on-disk little-endian format on
// big-endian hosts. Do not apply that storage conversion a second time here.
// memcpy also supports operands that are not aligned for a scalar/SIMD load.
template <class V>
MY_ATTRIBUTE((always_inline))
inline void load_floats(V &value, const char *bytes) {
  memcpy(&value, bytes, sizeof(value));
}

// Sums per metric: cosine needs ab, |a|² and |b|².
template <Metric M>
constexpr uint32_t kSums = M == Metric::Cosine ? 3 : 1;

// Number of lanes; see the file comment.
constexpr uint32_t kLanes = 16;

// A tier uses H to load packed float32 inputs and D for double arithmetic.
struct ScalarLanes {
  static constexpr uint32_t double_width = 1;
  using H = float;
  using D = double;
};

#if defined(VECTOR_DISTANCE_x86_64) || defined(VECTOR_DISTANCE_AARCH64)
template <uint32_t N>
struct VectorLanes {
  static constexpr uint32_t double_width = N / 2;
  typedef float H __attribute__((vector_size(N / 2 * sizeof(float))));
  typedef double D __attribute__((vector_size(N / 2 * sizeof(double))));
};
#endif

// acc[s][r] += term s of the elements x and y (s = 0 for one-sum metrics;
// ab, |a|^2, |b|^2 for cosine).  V is the register type the lanes are held
// in (L::D), and R is the number of V registers that hold
// the kLanes lanes, so r selects the register.
template <Metric M, class V, uint32_t R>
MY_ATTRIBUTE((always_inline))
inline void accumulate(V (&acc)[kSums<M>][R], uint32_t r, const V &x,
                       const V &y) {
  if constexpr (M == Metric::Euclidean) {
    const V d = x - y;
    acc[0][r] += d * d;
  } else if constexpr (M == Metric::Cosine) {
    acc[0][r] += x * y;
    acc[1][r] += x * x;
    acc[2][r] += y * y;
  } else if constexpr (M == Metric::Dot) {
    acc[0][r] += x * y;
  }
}

// Reduce double lanes with the same tree on all tiers. Tree steps spanning
// whole registers run in SIMD; the remaining steps run on a scalar copy of
// the first register. Only the instruction grouping differs between CPUs.
template <class L, class V, uint32_t S, uint32_t R>
MY_ATTRIBUTE((always_inline))
inline void reduce_lanes(const V (&acc)[S][R], double (&sum)[S]) {
  using D = typename L::D;
  constexpr uint32_t W = L::double_width;
  constexpr uint32_t RD = kLanes / W;
  for (uint32_t s = 0; s < S; s++) {
    D d[RD];  // the lanes in double, in order
    static_assert(sizeof(V) * R == sizeof(d));
    memcpy(d, acc[s], sizeof(d));
    VECTOR_DISTANCE_UNROLL
    for (uint32_t w = RD / 2; w > 0; w /= 2) {
      VECTOR_DISTANCE_UNROLL
      for (uint32_t r = 0; r < w; r++) d[r] += d[r + w];
    }
    double lane[W];
    memcpy(lane, &d[0], sizeof(lane));
    // Scalar registers already contain one reduced lane.
    if constexpr (W > 1) {
      VECTOR_DISTANCE_UNROLL
      for (uint32_t w = W / 2; w > 0; w /= 2) {
        VECTOR_DISTANCE_UNROLL
        for (uint32_t l = 0; l < w; l++) lane[l] += lane[l + w];
      }
    }
    sum[s] = lane[0];
  }
}

// Adds elements [i, dims) to sum in order, in double, and returns the result.
template <Metric M>
inline double finish(double (&sum)[kSums<M>], const char *a_raw,
                     const char *b_raw, uint32_t i, uint32_t dims) {
  for (; i < dims; i++) {
    float af, bf;
    load_floats(af, a_raw + i * sizeof(float));
    load_floats(bf, b_raw + i * sizeof(float));
    const double x = af, y = bf;
    if constexpr (M == Metric::Euclidean) {
      const double d = x - y;
      sum[0] += d * d;
    } else if constexpr (M == Metric::Cosine) {
      sum[0] += x * y;
      sum[1] += x * x;
      sum[2] += y * y;
    } else if constexpr (M == Metric::Dot) {
      sum[0] += x * y;
    }
  }

  if constexpr (M == Metric::Cosine) {
    // Preserve SQL's zero-vector rule even when the other norm is NaN:
    // multiplying the norms first would turn 0 * NaN into NaN instead of
    // identifying the undefined cosine. SQL maps the +Inf sentinel to NULL.
    if (sum[1] == 0.0 || sum[2] == 0.0)
      return std::numeric_limits<double>::infinity();
    const double cosine = sum[0] / std::sqrt(sum[1] * sum[2]);
    return 1.0 - std::clamp(cosine, -1.0, 1.0);
  } else {
    return sum[0];
  }
}

// GCC before 15 can split AVX widening into smaller conversions and shuffles.
// Use native-width intrinsics there; GCC 15 and newer use the generic path.
// References avoid passing wide SIMD values across a target-dependent ABI.
// Leave inlining optional until the caller is in the matching target context:
// forcing it in the baseline-ISA template would require incompatible ISAs.
#if defined(VECTOR_DISTANCE_x86_64) && defined(__GNUC__) && __GNUC__ < 15 && \
    !defined(__clang__)
template <class L>
void widen_avx_input(typename L::D &out, const typename L::H &value);

template <>
MY_ATTRIBUTE((target("avx2")))
inline void widen_avx_input<VectorLanes<8>>(VectorLanes<8>::D &out,
                                            const VectorLanes<8>::H &value) {
  out = _mm256_cvtps_pd(value);
}

template <>
MY_ATTRIBUTE((target("avx512f")))
inline void widen_avx_input<VectorLanes<16>>(VectorLanes<16>::D &out,
                                             const VectorLanes<16>::H &value) {
  out = _mm512_cvtps_pd(value);
}
#endif

// Double accumulation. always_inline: the
// vector code must be generated in the caller, which has the tier's target
// attribute.

template <class L, Metric M>
MY_ATTRIBUTE((always_inline))
inline double double_lanes_kernel(const char *a_raw, const char *b_raw,
                                  uint32_t dims) {
  using D = typename L::D;
  constexpr uint32_t W = L::double_width;
  constexpr uint32_t R = kLanes / W;
  D acc[kSums<M>][R] = {};
  uint32_t i = 0;
  for (; i + kLanes <= dims; i += kLanes) {
    VECTOR_DISTANCE_UNROLL
    for (uint32_t r = 0; r < R; r++) {
      typename L::H af, bf;
      load_floats(af, a_raw + (i + r * W) * sizeof(float));
      load_floats(bf, b_raw + (i + r * W) * sizeof(float));
      D x, y;
      if constexpr (W == 1) {
        x = af;
        y = bf;
      }
#if defined(VECTOR_DISTANCE_x86_64) && defined(__GNUC__) && __GNUC__ < 15 && \
    !defined(__clang__)
      else if constexpr (W == 4 || W == 8) {
        widen_avx_input<L>(x, af);
        widen_avx_input<L>(y, bf);
      }
#endif
      else {
        x = VECTOR_DISTANCE_TO_DOUBLE(af, D);
        y = VECTOR_DISTANCE_TO_DOUBLE(bf, D);
      }
      accumulate<M>(acc, r, x, y);
    }
  }
  double sum[kSums<M>] = {};
  // Without a block the lanes are all +0.0: skip reducing them.
  if (i > 0) reduce_lanes<L>(acc, sum);
  return finish<M>(sum, a_raw, b_raw, i, dims);
}

}  // namespace

// Defines the three SQL metric kernels for one tier.
#define VECTOR_DISTANCE_KERNELS(tier, attributes, lanes)                    \
  attributes static double euclidean_##tier(const char *a, const char *b,   \
                                            uint32_t dims) {                \
    return double_lanes_kernel<lanes, Metric::Euclidean>(a, b, dims);       \
  }                                                                         \
  attributes static double cosine_##tier(const char *a, const char *b,      \
                                         uint32_t dims) {                   \
    return double_lanes_kernel<lanes, Metric::Cosine>(a, b, dims);          \
  }                                                                         \
  attributes static double dot_product_##tier(const char *a, const char *b, \
                                              uint32_t dims) {              \
    return double_lanes_kernel<lanes, Metric::Dot>(a, b, dims);             \
  }

VECTOR_DISTANCE_KERNELS(scalar, , ScalarLanes)

#ifdef VECTOR_DISTANCE_x86_64
VECTOR_DISTANCE_KERNELS(sse, MY_ATTRIBUTE((target("sse4.2"))), VectorLanes<4>)
VECTOR_DISTANCE_KERNELS(avx2, MY_ATTRIBUTE((target("avx2"))), VectorLanes<8>)
VECTOR_DISTANCE_KERNELS(avx512, MY_ATTRIBUTE((target("avx512f"))),
                        VectorLanes<16>)

static bool cpu_has_sse42() { return __builtin_cpu_supports("sse4.2"); }

static bool cpu_has_avx2() { return __builtin_cpu_supports("avx2"); }

static bool cpu_has_avx512f() { return __builtin_cpu_supports("avx512f"); }
#endif

#ifdef VECTOR_DISTANCE_AARCH64
// Advanced SIMD is baseline ARMv8-A.
VECTOR_DISTANCE_KERNELS(neon, , VectorLanes<4>)
#endif

// ---------------------------------------------------------------------------
// Function pointers — initialized to scalar; init_vector_distance_functions()
// may promote.
// ---------------------------------------------------------------------------

using vector_distance_fn_t = double (*)(const char *, const char *, uint32_t);

static vector_distance_fn_t g_euclidean = euclidean_scalar;
static vector_distance_fn_t g_cosine = cosine_scalar;
static vector_distance_fn_t g_dot_product = dot_product_scalar;

static VectorDistanceTier g_tier = VectorDistanceTier::Scalar;

#define VECTOR_DISTANCE_APPLY(tier)     \
  do {                                  \
    g_euclidean = euclidean_##tier;     \
    g_cosine = cosine_##tier;           \
    g_dot_product = dot_product_##tier; \
  } while (0)

bool vector_distance_tier_available(VectorDistanceTier tier) {
  switch (tier) {
    case VectorDistanceTier::Scalar:
      return true;
#ifdef VECTOR_DISTANCE_x86_64
    case VectorDistanceTier::Sse42:
      return cpu_has_sse42();
    case VectorDistanceTier::Avx2:
      return cpu_has_avx2();
    case VectorDistanceTier::Avx512f:
      return cpu_has_avx512f();
#endif
#ifdef VECTOR_DISTANCE_AARCH64
    case VectorDistanceTier::Neon:
      return true;  // mandatory on ARMv8
#endif
    default:
      return false;
  }
}

void init_vector_distance_functions_tier(VectorDistanceTier tier) {
  // Unsupported tier on this build; callers must check
  // vector_distance_tier_available() first.
  assert(vector_distance_tier_available(tier));
  switch (tier) {
#ifdef VECTOR_DISTANCE_x86_64
    case VectorDistanceTier::Sse42:
      VECTOR_DISTANCE_APPLY(sse);
      break;
    case VectorDistanceTier::Avx2:
      VECTOR_DISTANCE_APPLY(avx2);
      break;
    case VectorDistanceTier::Avx512f:
      VECTOR_DISTANCE_APPLY(avx512);
      break;
#endif
#ifdef VECTOR_DISTANCE_AARCH64
    case VectorDistanceTier::Neon:
      VECTOR_DISTANCE_APPLY(neon);
      break;
#endif
    case VectorDistanceTier::Scalar:
    default:
      VECTOR_DISTANCE_APPLY(scalar);
      tier = VectorDistanceTier::Scalar;
      break;
  }
  g_tier = tier;
}

void init_vector_distance_functions() {
  VectorDistanceTier tier = VectorDistanceTier::Scalar;
  for (VectorDistanceTier t :
       {VectorDistanceTier::Avx512f, VectorDistanceTier::Avx2,
        VectorDistanceTier::Sse42, VectorDistanceTier::Neon}) {
    if (vector_distance_tier_available(t)) {
      tier = t;
      break;
    }
  }
  init_vector_distance_functions_tier(tier);
}

VectorDistanceTier vector_distance_tier() { return g_tier; }

// Public wrappers

double vector_distance_euclidean_squared(const char *a, const char *b,
                                         uint32_t dims) {
  return g_euclidean(a, b, dims);
}

double vector_distance_cosine(const char *a, const char *b, uint32_t dims) {
  return g_cosine(a, b, dims);
}

double vector_distance_dot(const char *a, const char *b, uint32_t dims) {
  return g_dot_product(a, b, dims);
}
