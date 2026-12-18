#!/usr/bin/env bash
# CI job "cpp-gcc": GCC Release build + CTest.
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
cd "${TP_ROOT}"
cmake --preset gcc-release
cmake --build --preset gcc-release
ctest --preset gcc-release
