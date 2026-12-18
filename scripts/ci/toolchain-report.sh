#!/usr/bin/env bash
# Prints installed tool versions and fails if any pinned version in versions.env drifts.
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
load_versions

fail=0
check() { # check NAME EXPECTED ACTUAL
  if [[ "$2" == "$3" ]]; then
    printf '  %-14s %-12s OK\n' "$1" "$3"
  else
    printf '  %-14s %-12s MISMATCH (expected %s)\n' "$1" "$3" "$2"
    fail=1
  fi
}
major() { grep -oE '[0-9]+(\.[0-9]+)*' <<<"$1" | head -1 | cut -d. -f1; }
major_minor() { grep -oE '[0-9]+\.[0-9]+' <<<"$1" | head -1; }

gcc_v="$(g++ -dumpfullversion)"
clang_v="$(clang --version | head -1)"
fmt_v="$(clang-format --version)"
tidy_v="$(clang-tidy --version | grep -m1 'LLVM version')"
cmake_v="$(cmake --version | head -1)"
py_v="$(python"${PYTHON_MINOR}" --version 2>&1)"
uv_v="$(uv --version)"
node_v="$(node --version)"
protoc_v="$(protoc --version)"
gl_v="$(gitleaks version)"

echo "Installed toolchain:"
printf '  %s\n' "g++ ${gcc_v}" "${clang_v}" "${fmt_v}" "clang-tidy ${tidy_v}" "${cmake_v}" \
  "ninja $(ninja --version)" "${py_v}" "${uv_v}" "node ${node_v}" "npm $(npm --version)" \
  "${protoc_v}" "gitleaks ${gl_v}"
echo "Checks against versions.env:"
check gcc "${GCC_MAJOR}" "$(major "${gcc_v}")"
check clang "${LLVM_MAJOR}" "$(major "${clang_v#*version }")"
check clang-format "${LLVM_MAJOR}" "$(major "${fmt_v#*version }")"
check clang-tidy "${LLVM_MAJOR}" "$(major "${tidy_v#*version }")"
check cmake "${CMAKE_EXPECTED_MAJOR_MINOR}" "$(major_minor "${cmake_v}")"
check python "${PYTHON_MINOR}" "$(major_minor "${py_v}")"
check uv "${UV_VERSION}" "$(grep -oE '[0-9]+\.[0-9]+\.[0-9]+' <<<"${uv_v}" | head -1)"
check node "v${NODE_VERSION}" "${node_v}"
check protoc "libprotoc ${PROTOBUF_VERSION}" "${protoc_v}"
check gitleaks "${GITLEAKS_VERSION}" "${gl_v#v}"
base_from="$(sed -n 's/^FROM \(ubuntu:[^ ]*\) AS base$/\1/p' "${TP_ROOT}/packaging/dev/Dockerfile")"
check base-image "${UBUNTU_IMAGE}" "${base_from}"

if [[ ${fail} -ne 0 ]]; then
  die "toolchain drift detected (rebuild the image or update versions.env + ADR-0001)"
fi
log "toolchain matches versions.env"
