// Oracle CMake PoC integration check: exercise the adapter and native linkage.
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include "scann_interface.h"
#include "scann/proto/scann.pb.h"
#include "scann/oss_wrappers/scann_cpu_info.h"
#include "scann/utils/intrinsics/flags.h"
#include "scann/utils/fast_top_neighbors.h"
#include "scann/tree_x_hybrid/mutator.h"

namespace {
void require(bool ok, const char *message) {
  if (!ok) throw std::runtime_error(message);
}


// Exercise both specializations even if a training workload does not use AVQ.
struct ArtifactSearcher { using DataType = float; };
using ArtifactCommon = research_scann::tree_x_hybrid_internal::MutationArtifactsCommon;
using PlainArtifact = research_scann::tree_x_hybrid_internal::MutationArtifacts<ArtifactSearcher>;
using ResidualArtifact = research_scann::tree_x_hybrid_internal::MutationArtifacts<ArtifactSearcher, true>;
struct OriginalResidualLayout
    : research_scann::UntypedSingleMachineSearcherBase::PrecomputedMutationArtifacts {
  std::vector<int32_t> tokens;
  std::vector<std::unique_ptr<research_scann::UntypedSingleMachineSearcherBase::PrecomputedMutationArtifacts>> leaf_precomputed_artifacts;
  std::unique_ptr<float[]> residual_storage[1];
  uint32_t residual_dimensionality[1];
};
static_assert(sizeof(PlainArtifact) == sizeof(ArtifactCommon));
static_assert(alignof(PlainArtifact) == alignof(ArtifactCommon));
static_assert(sizeof(ResidualArtifact) == sizeof(OriginalResidualLayout));
static_assert(alignof(ResidualArtifact) == alignof(OriginalResidualLayout));

void CheckMutationArtifacts() {
  const float values[] = {1.0f, 2.0f};
  const auto input = research_scann::MakeDatapointPtr<float>(values, 2);
  PlainArtifact plain;
  plain.tokens.push_back(7);
  PlainArtifact moved_plain(std::move(plain));
  require(moved_plain.tokens[0] == 7 &&
              moved_plain.GetMaybeResidual(input, 0).values() == values,
          "non-residual artifact move and original datapoint");
  ResidualArtifact residual;
  residual.tokens = {3, 5};
  residual.residual_storage[0] = std::make_unique<float[]>(4);
  residual.residual_dimensionality[0] = 2;
  residual.residual_storage[0][2] = 9.0f;
  residual.residual_storage[0][3] = 10.0f;
  const float* stored = residual.residual_storage[0].get();
  ResidualArtifact moved_residual(std::move(residual));
  const auto result = moved_residual.GetMaybeResidual(input, 1);
  require(moved_residual.tokens.size() == 2 &&
              result.values() == stored + 2 && result.dimensionality() == 2 &&
              result.values()[0] == 9.0f && result.values()[1] == 10.0f,
          "residual artifact move and token offset");
}

template <typename DistT, typename IndexT>
void CheckCollectorLayout(const char* name) {
  using State = research_scann::fast_top_neighbors_internal::State<DistT, IndexT>;
  using Empty = research_scann::FastTopNeighbors<DistT, IndexT, 0>;
  using Fixed = research_scann::FastTopNeighbors<DistT, IndexT, 64>;
  using FixedStorage =
      research_scann::fast_top_neighbors_internal::Storage<DistT, IndexT, 64>;
  static_assert(sizeof(Empty) == sizeof(State));
  static_assert(alignof(Empty) == alignof(State));
  static_assert(alignof(Empty) >= alignof(IndexT));
  static_assert(sizeof(Fixed) == sizeof(FixedStorage));
  static_assert(alignof(Fixed) == alignof(FixedStorage));
  std::cout << "Collector layout " << name << ": dynamic=" << sizeof(Empty)
            << " state=" << sizeof(State) << " fixed=" << sizeof(Fixed)
            << " alignment=" << alignof(Empty) << '\n';
}

template <size_t FixedCapacity>
void CheckCollectorGrowth() {
  using Collector = research_scann::FastTopNeighbors<
      float, research_scann::DatapointIndex, FixedCapacity>;
  // A finite epsilon starts at capacity 256, then grows to 512 and 800.
  // Capacity 128 initially uses inline indices/distances and must preserve
  // their contents when those buffers become dynamic.
  Collector collector(400, 10000.0f);
  require(collector.capacity() == 256, "collector initial growth capacity");
  {
    typename Collector::Mutator mutator;
    collector.AcquireMutator(&mutator);
    for (uint32_t i = 0; i < 600; ++i) {
      if (mutator.Push(i, static_cast<float>(i))) mutator.GarbageCollect();
    }
  }
  require(collector.capacity() == 800, "collector grew twice");
  Collector assigned;
  assigned = std::move(collector);
  auto copy = assigned.Clone();
  require(copy.ok(), "grown collector clone");
  for (auto* c : {&assigned, &*copy}) {
    const auto best = c->FinishSorted(400);
    require(best.first.size() == 400, "grown collector result count");
    for (size_t i = 0; i < 400; ++i) {
      require(best.first[i] == i && best.second[i] == static_cast<float>(i),
              "grown collector preserved candidates");
    }
  }
}

template <size_t FixedCapacity>
void CheckCollector(size_t limit) {
  using Collector = research_scann::FastTopNeighbors<
      float, research_scann::DatapointIndex, FixedCapacity>;
  Collector collector(limit);
  auto storage = collector.GetRawStorage(32);
  for (size_t i = 0; i < 32; ++i) {
    storage.first[i] = static_cast<research_scann::DatapointIndex>(i);
    storage.second[i] = static_cast<float>(31 - i);
  }
  const auto diagnostic = research_scann::FTN_DebugLogArrayContents(
      storage.first.data(), storage.second.data(), nullptr, 32);
  require(diagnostic.find("Array Contents:") != std::string::npos &&
              diagnostic.find("sz=32") != std::string::npos,
          "collector diagnostic template linkage and output");
  Collector moved(std::move(collector));
  auto copy = moved.Clone();
  require(copy.ok(), "collector clone");
  for (auto *c : {&moved, &*copy}) {
    auto best = c->FinishSorted(5);
    require(best.first.size() == 5, "collector result count");
    for (size_t i = 0; i < 5; ++i) {
      require(best.first[i] == 31 - i && best.second[i] == i,
              "collector move/clone/sort");
    }
  }
  Collector empty;
  Collector moved_empty(std::move(empty));
  moved_empty.Init(5);
  require(moved_empty.GetAllRawIndices().empty(), "empty collector move");
}

absl::StatusOr<int> StatusError() {
  return research_scann::StatusBuilder(absl::StatusCode::kInvalidArgument);
}

absl::StatusOr<int> StatusMessage() {
  research_scann::StatusBuilder error(absl::StatusCode::kInternal);
  error << "portability check";
  return error;
}
}

int main() {
  try {
    require(StatusError().status().code() == absl::StatusCode::kInvalidArgument,
            "StatusBuilder bare error propagation");
    auto message = StatusMessage();
    require(message.status().code() == absl::StatusCode::kInternal &&
                message.status().message() == "; portability check",
            "StatusBuilder streamed message propagation");
    CheckCollectorLayout<int16_t, uint32_t>("i16/u32");
    CheckCollectorLayout<float, uint32_t>("f32/u32");
    CheckCollectorLayout<int16_t, uint64_t>("i16/u64");
    CheckCollectorLayout<float, uint64_t>("f32/u64");
    CheckCollectorLayout<int16_t, absl::uint128>("i16/u128");
    CheckCollectorLayout<float, absl::uint128>("f32/u128");
    CheckCollectorLayout<float, research_scann::VectorDBDatapointIndexT>(
        "f32/pair");
    CheckCollectorLayout<float, std::shared_ptr<std::string>>("f32/shared_ptr");
    CheckCollectorGrowth<0>();
    CheckCollectorGrowth<128>();
    CheckMutationArtifacts();
    CheckCollector<0>(5);    // Dynamic-only storage.
    CheckCollector<64>(5);   // Fixed storage.
    CheckCollector<4>(64);   // Capacity exceeding fixed storage.
    // Compare with an independent detector: a missing platform define used to
    // make ScaNN silently report every CPU feature as unavailable.
#if defined(_MSC_VER)
    int cpu[4];
    __cpuidex(cpu, 1, 0);
    const bool osxsave = (cpu[2] & (1 << 27)) != 0;
    const auto xcr0 = osxsave ? _xgetbv(0) : 0;
    const bool avx_state = (xcr0 & 6) == 6;
    const bool fma = avx_state && (cpu[2] & (1 << 12)) != 0;
    __cpuidex(cpu, 7, 0);
    const bool avx2 = avx_state && (cpu[1] & (1 << 5)) != 0;
    const bool avx512 = (xcr0 & 0xe6) == 0xe6 &&
                        (cpu[1] & (1 << 16)) &&
                        (cpu[1] & (1 << 17)) &&
                        (cpu[1] & (1 << 30));
#else
    __builtin_cpu_init();
    const bool avx2 = __builtin_cpu_supports("avx2");
    const bool fma = __builtin_cpu_supports("fma");
    const bool avx512 = __builtin_cpu_supports("avx512f") &&
                        __builtin_cpu_supports("avx512dq") &&
                        __builtin_cpu_supports("avx512bw");
#endif
    require(research_scann::port::IsX86CPU(), "ScaNN platform configuration");
    require(research_scann::port::TestCPUFeature(research_scann::port::AVX2) == avx2,
            "ScaNN AVX2 detection");
    require(research_scann::port::TestCPUFeature(research_scann::port::FMA) == fma,
            "ScaNN FMA detection");
#ifdef __x86_64__
    require(research_scann::RuntimeSupportsAvx1() == bool(__builtin_cpu_supports("avx")),
            "ScaNN AVX dispatch initialization");
    require(research_scann::RuntimeSupportsAvx2() == (avx2 && fma),
            "ScaNN AVX2 dispatch initialization");
    require(research_scann::RuntimeSupportsAvx512() == (avx2 && fma && avx512),
            "ScaNN AVX512 dispatch initialization");
#else
    // MSVC uses ScaNN's portable/Highway paths, not its GNU target kernels.
    require(!research_scann::RuntimeSupportsAvx2() &&
                !research_scann::RuntimeSupportsAvx512(),
            "uncompiled GNU kernels must not be selected");
#endif
    std::cout << "ScaNN CPU detection: AVX2=" << avx2 << " FMA=" << fma
              << " AVX512=" << avx512 << '\n';
    using namespace kmeans_wrapper;
    const float values[] = {3, 4};
    auto point = CreateDatapointFromPtr(values, 2);
    require(std::fabs(SquaredL2Norm(point.get()) - 25) < 1e-5, "norm");
    const int8_t candidate[] = {2, -1};
    require(std::fabs(DenseDotProductRaw(point.get(), candidate, 2) - 2) < 1e-5,
            "float/int8 dot product");
    NormalizeUnitL2(point.get());
    require(std::fabs(SquaredL2Norm(point.get()) - 1) < 1e-5, "normalize");
    const float scales[] = {2, 3};
    int8_t quantized[2];
    ScalarQuantizeFloatDatapoint(values, 2, scales, quantized);
    require(quantized[0] == 6 && quantized[1] == 12, "quantize");

    auto dataset = CreateDataset();
    dataset->set_dimensionality(2);
    for (int i = 0; i < 200; ++i) {
      const float v[] = {float(i % 4) * 10 + float(i / 4) * .001f,
                         float(i % 4) * 5};
      auto d = CreateDatapointFromPtr(v, 2);
      require(dataset->Append(d.get()), "append");
    }
    require(ComputeMaxQuantizationMultipliers(dataset.get()).size() == 2,
            "multipliers");
    research_scann::ScannConfig config;
    auto *p = config.mutable_partitioning();
    p->set_num_children(4);
    p->set_max_num_levels(1);
    p->set_min_cluster_size(1);
    p->set_max_clustering_iterations(10);
    p->mutable_partitioning_distance()->set_distance_measure("SquaredL2Distance");
    p->set_partitioning_type(research_scann::PartitioningConfig::GENERIC);
    p->set_query_tokenization_type(research_scann::PartitioningConfig::FLOAT);
    p->mutable_query_spilling()->set_spilling_type(
        research_scann::QuerySpillingConfig::FIXED_NUMBER_OF_CENTERS);
    p->mutable_query_spilling()->set_max_spill_centers(2);
    auto bytes = config.SerializeAsString();
    auto cfg = ParseKMeansConfigBinary(
        reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
    auto pool = CreateThreadPool(2);
    auto partitioner = TrainPartitioner(dataset.get(), cfg.get(), pool.get());
    require(bool(partitioner), "train");
    partitioner->set_tokenization_mode(PartitionerWrapper::QUERY);
    std::vector<int32_t> before;
    partitioner->tokenize(point.get(), &before);
    require(before.size() == 2, "query partition count");
    std::string saved;
    partitioner->SerializeToString(&saved);
    auto restored = CreatePartitioner(
        reinterpret_cast<const uint8_t *>(saved.data()), saved.size(), cfg.get());
    require(bool(restored), "deserialize");
    restored->set_tokenization_mode(PartitionerWrapper::QUERY);
    std::vector<int32_t> after;
    restored->tokenize(point.get(), &after);
    require(before == after, "partition IDs changed after reload");
    auto *top = p->mutable_bottom_up_top_level_partitioner();
    top->set_enabled(true);
    top->set_num_centroids(2);
    top->set_num_centroids_to_search(2);
    auto top_bytes = p->SerializeAsString();
    require(MaybeAddTopLevelPartitioner(
                restored.get(), reinterpret_cast<const uint8_t *>(top_bytes.data()),
                top_bytes.size()), "top-level partitioner");
    restored->set_tokenization_mode(PartitionerWrapper::QUERY);
    after.clear();
    restored->tokenize(point.get(), &after);
    require(after == before, "top-level partition selection");
    std::cout << "ScaNN native CMake smoke test passed\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
