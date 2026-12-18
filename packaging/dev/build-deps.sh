#!/usr/bin/env bash
# Build Abseil, Protobuf and GoogleTest (C++23) from verified sources in /src into a prefix.
# Used by packaging/dev/Dockerfile for two variants:
#   build-deps.sh /opt/tp-deps      gcc-15   g++-15                 (default toolchain)
#   build-deps.sh /opt/tp-deps-asan clang-21 clang++-21 asan-ubsan  (sanitizer job: protobuf's
#     headers change behaviour under ASan, so the library must be instrumented too)
set -euxo pipefail
prefix="$1" cc="$2" cxx="$3" variant="${4:-}"

flags=""
proto_extra=()
if [[ "${variant}" == asan-ubsan ]]; then
  flags="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
  # protoc comes from the default variant; this one only provides instrumented libraries.
  proto_extra=(-Dprotobuf_BUILD_PROTOC_BINARIES=OFF -Dprotobuf_BUILD_LIBUPB=OFF)
  export ASAN_OPTIONS=detect_leaks=0
fi

work="$(mktemp -d)"
for f in absl protobuf gtest; do
  mkdir "${work}/${f}"
  tar -xzf "/src/${f}.tgz" -C "${work}/${f}" --strip-components=1
done

common=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="${prefix}"
  -DCMAKE_PREFIX_PATH="${prefix}" -DCMAKE_C_COMPILER="${cc}" -DCMAKE_CXX_COMPILER="${cxx}"
  -DCMAKE_CXX_STANDARD=23 -DCMAKE_POSITION_INDEPENDENT_CODE=ON
  "-DCMAKE_C_FLAGS=${flags}" "-DCMAKE_CXX_FLAGS=${flags}"
  "-DCMAKE_EXE_LINKER_FLAGS=${flags}" "-DCMAKE_SHARED_LINKER_FLAGS=${flags}")

cmake -S "${work}/absl" -B "${work}/absl/b" "${common[@]}" -DABSL_PROPAGATE_CXX_STD=ON -DABSL_BUILD_TESTING=OFF
cmake --build "${work}/absl/b"
cmake --install "${work}/absl/b"
cmake -S "${work}/protobuf" -B "${work}/protobuf/b" "${common[@]}" -Dprotobuf_BUILD_TESTS=OFF \
  -Dprotobuf_ABSL_PROVIDER=package -Dprotobuf_LOCAL_DEPENDENCIES_ONLY=ON "${proto_extra[@]}"
cmake --build "${work}/protobuf/b"
cmake --install "${work}/protobuf/b"
cmake -S "${work}/gtest" -B "${work}/gtest/b" "${common[@]}"
cmake --build "${work}/gtest/b"
cmake --install "${work}/gtest/b"
rm -rf "${work}"
