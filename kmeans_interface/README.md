<!-- Copyright (c) 2026, Oracle and/or its affiliates. -->

# ScaNN integration

ScaNN is built from `extra/ScaNN` by the MySQL CMake/Ninja build. No Bazel,
prebuilt `libscann.so`, source rewriting at configure time, or network access
is needed to configure or compile.

`scann_interface.cc` remains a source adapter, compiled into the static
`scann_mysql` target. The adapter can be simplified separately; it is no
longer a shared-library boundary.

See `extra/ScaNN/README.mysql` for provenance. Eigen and Highway are also
vendored under `extra/`; Abseil and protobuf come from MySQL's bundled copies.

The initial PoC targets Linux x86-64 with GCC 14, bundled protobuf, and the
same AVX2/FMA baseline as the contribution. GCC AMX is disabled rather than
using the contribution script's no-op intrinsic stubs. Windows, ARM, a
lower CPU baseline, and a minimal upstream source closure remain follow-up.

CMake generates the protobuf sources and the same batch-size 1--9 SIMD
instantiations as upstream's Bazel rules, all under the binary directory.
The adapter and ScaNN link statically into MySQL; MySQL's existing bundled
protobuf/Abseil shared libraries retain their normal build and packaging.

Example using CMake and Ninja from the MySQL source directory:

```sh
cmake -S . -B build -G Ninja -DWITH_DEBUG=ON -DWITH_PROTOBUF=bundled \
  -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
cmake --build build --parallel 8
```

The optional `scann_mysql_smoke` target tests float/int8 dot products,
quantization, centroid training, serialization/reload, and top-level
partition selection. Build it with
`cmake --build build --parallel 8 --target scann_mysql_smoke` and run
`build/extra/ScaNN/scann_mysql_smoke`.
