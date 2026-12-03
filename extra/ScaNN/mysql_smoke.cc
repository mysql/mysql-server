// Oracle CMake PoC integration check: exercise the adapter and native linkage.
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "scann_interface.h"
#include "scann/proto/scann.pb.h"
#include "scann/oss_wrappers/scann_cpu_info.h"
#include "scann/utils/intrinsics/flags.h"

namespace {
void require(bool ok, const char *message) {
  if (!ok) throw std::runtime_error(message);
}
}

int main() {
  try {
    // Compare with an independent detector: a missing platform define used to
    // make ScaNN silently report every CPU feature as unavailable.
    __builtin_cpu_init();
    const bool avx2 = __builtin_cpu_supports("avx2");
    const bool fma = __builtin_cpu_supports("fma");
    const bool avx512 = __builtin_cpu_supports("avx512f") &&
                        __builtin_cpu_supports("avx512dq") &&
                        __builtin_cpu_supports("avx512bw");
    require(research_scann::port::IsX86CPU(), "ScaNN platform configuration");
    require(research_scann::port::TestCPUFeature(research_scann::port::AVX2) == avx2,
            "ScaNN AVX2 detection");
    require(research_scann::port::TestCPUFeature(research_scann::port::FMA) == fma,
            "ScaNN FMA detection");
    require(research_scann::RuntimeSupportsAvx2() == avx2,
            "ScaNN AVX2 dispatch initialization");
    require(research_scann::RuntimeSupportsAvx512() == avx512,
            "ScaNN AVX512 dispatch initialization");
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
