<!-- Copyright (c) 2026, Oracle and/or its affiliates. -->

# ScaNN integration

MySQL's CMake build compiles the bundled `extra/ScaNN` sources into the static
`scann_mysql` target. `scann_interface.cc` adapts ScaNN for the IVF_AUX_TABLE backend.
No Bazel build, prebuilt
`libscann.so` or dependency download is needed.

## Configuration

The integration supports Linux and Windows x86-64 and requires
`WITH_PROTOBUF=bundled`. Linux builds use an SSE4.1 baseline and select AVX
kernels at runtime. Windows builds use the default MSVC x64 instruction set
for ScaNN. The settings are declared in
[storage/innobase/CMakeLists.txt](../storage/innobase/CMakeLists.txt).

| CMake option | Controls | Default for a fresh build directory |
| --- | --- | --- |
| `WITH_IVF_AUX_TABLE` | Auxiliary-table vector backend | ON on Linux and Windows x86-64; OFF elsewhere. |

Existing CMake cache values are preserved;
changing a default does not reset an already configured build directory.

For example, add the following to the normal MySQL CMake configuration:

```text
-DWITH_IVF_AUX_TABLE=ON -DWITH_PROTOBUF=bundled
```

## Dependencies and smoke test

See [extra/ScaNN/README.mysql](../extra/ScaNN/README.mysql) for provenance and
local integration details. Eigen and Highway are bundled under `extra/`;
protobuf and Abseil use MySQL's bundled copies. CMake generates protobuf
sources and SIMD template instantiations in the build directory.

The `scann_mysql_smoke` target exercises dot products, quantization, centroid
training, serialization/reload and partition selection. Build it using
`cmake --build <build-directory> --target scann_mysql_smoke` and run the
resulting executable in `extra/ScaNN` under that build directory (under the
configuration subdirectory when using a multi-configuration generator).
