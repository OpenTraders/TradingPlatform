#!/usr/bin/env bash
# CI job "cpp-lint": clang-format (no diffs allowed) + clang-tidy (warnings are errors).
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
cd "${TP_ROOT}"

mapfile -t sources < <(git ls-files --cached --others --exclude-standard 'native/*.cpp' 'native/*.hpp')
[[ ${#sources[@]} -gt 0 ]] || die "no C++ sources found under native/"

log "clang-format --dry-run -Werror (${#sources[@]} files)"
clang-format --dry-run -Werror "${sources[@]}"

log "clang-tidy"
cmake --preset clang-tidy >/dev/null
# Generated protobuf headers must exist before tidy can parse sources that include them.
cmake --build --preset clang-tidy --target tp_proto tp_adapters_fake_proto >/dev/null
run-clang-tidy -p build/clang-tidy -quiet -j "$(nproc)" "^${TP_ROOT}/native/"
log "cpp-lint OK"
