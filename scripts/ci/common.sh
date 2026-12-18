#!/usr/bin/env bash
# Shared helpers for scripts/ci/*.sh. Source it; do not execute it.
set -euo pipefail

TP_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
export TP_ROOT

log() { printf '[%s] %s\n' "$(basename "$0")" "$*"; }
err() { printf '[%s] ERROR: %s\n' "$(basename "$0")" "$*" >&2; }
die() { err "$*"; exit 1; }

# CI job scripts must run inside the dev image (scripts/dev.sh run ...), never on the host.
require_in_container() {
  [[ -f /opt/tp-toolchain.txt ]] ||
    die "run this inside the dev container: scripts/dev.sh run $0"
}

# Load pins (TP_VERSIONS_FILE overrides the path; used by negative tests).
load_versions() {
  local f="${TP_VERSIONS_FILE:-${TP_ROOT}/packaging/dev/versions.env}"
  [[ -f "$f" ]] || die "versions file not found: $f"
  set -a
  # shellcheck disable=SC1090
  . "$f"
  set +a
}
