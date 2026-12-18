#!/usr/bin/env bash
# One entry point for the dev container. The container is the supported build environment;
# The local CI jobs (scripts/ci/<job>.sh) run inside the same image.
#
#   scripts/dev.sh build            build the image (tag tp-dev:local)
#   scripts/dev.sh shell            interactive shell in the image, repo mounted at /work
#   scripts/dev.sh run <cmd...>     run one command in the image
#   scripts/dev.sh ci               build + scripts/ci/run-all.sh (= the local CI job set)
#
# Environment: TP_PLATFORM (e.g. linux/amd64 for amd64 parity; slow under emulation),
#              TP_IMAGE (default tp-dev:local), TP_PODMAN (default "podman"),
#              TP_PR_BASE (pr-size base), TP_TIDY_FULL=1 (full clang-tidy run, before merge).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${TP_IMAGE:-tp-dev:local}"
read -r -a PODMAN <<<"${TP_PODMAN:-podman}"

die() { echo "dev.sh: $*" >&2; exit 1; }

check_podman() {
  "${PODMAN[@]}" info >/dev/null 2>&1 ||
    die "Podman not reachable. On macOS: 'podman machine init --cpus 4 --memory 8192' then 'podman machine start' (>= 4 CPU / 8 GiB recommended)."
}

platform_args=()
[[ -n "${TP_PLATFORM:-}" ]] && platform_args=(--platform "${TP_PLATFORM}")

cmd_build() {
  check_podman
  local start=${SECONDS}
  "${PODMAN[@]}" build ${platform_args[@]+"${platform_args[@]}"} \
    -f "${ROOT}/packaging/dev/Dockerfile" \
    -t "${IMAGE}" "${ROOT}"
  echo "dev.sh: built ${IMAGE} in $((SECONDS - start))s"
}

podman_run() {
  check_podman
  local tty=()
  [[ -t 0 && -t 1 ]] && tty=(-it)
  # --userns=keep-id maps the host user to the same uid/gid inside the container (rootless podman).
  "${PODMAN[@]}" run --rm ${tty[@]+"${tty[@]}"} ${platform_args[@]+"${platform_args[@]}"} \
    -v "${ROOT}:/work" -w /work \
    --userns=keep-id --user "$(id -u):$(id -g)" \
    -v tp-uv-cache:/home/dev/.cache/uv \
    -v tp-npm-cache:/home/dev/.npm \
    -e CI="${CI:-}" -e TP_PR_BASE="${TP_PR_BASE:-}" -e TP_TIDY_FULL="${TP_TIDY_FULL:-}" \
    "${IMAGE}" "$@"
}

case "${1:-}" in
  build) cmd_build ;;
  shell) podman_run bash ;;
  run)
    shift
    [[ $# -gt 0 ]] || die "usage: scripts/dev.sh run <command...>"
    podman_run "$@"
    ;;
  ci)
    cmd_build
    podman_run bash scripts/ci/run-all.sh
    ;;
  *)
    sed -n '2,13p' "$0"
    exit 2
    ;;
esac
