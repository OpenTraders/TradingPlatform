#!/usr/bin/env bash
# CI job "cpp-lint": clang-format (no diffs allowed) + clang-tidy (warnings are errors).
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
cd "${TP_ROOT}"

mapfile -t sources < <(git ls-files --cached --others --exclude-standard 'native/*.cpp' 'native/*.hpp')
[[ ${#sources[@]} -gt 0 ]] || die "no C++ sources found under native/"

log "clang-format --dry-run -Werror (${#sources[@]} files)"
clang-format --dry-run -Werror "${sources[@]}"

# clang-tidy runs per TU in the preset build: ninja re-checks only changed TUs, and a failed TU
# writes no new object so it stays dirty. A .clang-tidy/toolchain change or TP_TIDY_FULL=1
# (the pre-merge run) starts from an empty build dir.
stamp="$(cat .clang-tidy /opt/tp-toolchain.txt | sha256sum)"
if [[ "${TP_TIDY_FULL:-}" == 1 || "$(cat build/clang-tidy/tidy.stamp 2>/dev/null)" != "${stamp}" ]]; then
  log "clang-tidy: full run"
  rm -rf build/clang-tidy
fi
log "clang-tidy"
cmake --preset clang-tidy >/dev/null
echo "${stamp}" >build/clang-tidy/tidy.stamp
cmake --build --preset clang-tidy -- -k 0
log "cpp-lint OK"
