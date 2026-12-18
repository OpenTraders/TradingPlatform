#!/usr/bin/env bash
# CI job "cpp-sanitizers": Clang Debug build with ASan + UBSan, then CTest.
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
cd "${TP_ROOT}"
cmake --preset clang-asan-ubsan
cmake --build --preset clang-asan-ubsan
ctest --preset clang-asan-ubsan
