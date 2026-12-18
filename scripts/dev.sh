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
#              TP_IMAGE (default tp-dev:local), TP_BUILDX (default "docker buildx").
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${TP_IMAGE:-tp-dev:local}"
read -r -a BUILDX <<<"${TP_BUILDX:-docker buildx}"

die() { echo "dev.sh: $*" >&2; exit 1; }

check_docker() {
  docker info >/dev/null 2>&1 ||
    die "Docker daemon not reachable. With Colima: 'colima start --cpu 4 --memory 8' (>= 4 CPU / 8 GiB recommended)."
}

check_buildx() {
  "${BUILDX[@]}" version >/dev/null 2>&1 ||
    die "BuildKit (buildx) not found. Install it (macOS: 'brew install docker-buildx' and follow its caveats) or set TP_BUILDX to a buildx binary."
}

platform_args=()
[[ -n "${TP_PLATFORM:-}" ]] && platform_args=(--platform "${TP_PLATFORM}")

cmd_build() {
  check_docker
  check_buildx
  local start=${SECONDS}
  "${BUILDX[@]}" build --load ${platform_args[@]+"${platform_args[@]}"} \
    -f "${ROOT}/packaging/dev/Dockerfile" \
    -t "${IMAGE}" "${ROOT}"
  echo "dev.sh: built ${IMAGE} in $((SECONDS - start))s"
}

docker_run() {
  check_docker
  local tty=()
  [[ -t 0 && -t 1 ]] && tty=(-it)
  docker run --rm ${tty[@]+"${tty[@]}"} ${platform_args[@]+"${platform_args[@]}"} \
    -v "${ROOT}:/work" -w /work \
    --user "$(id -u):$(id -g)" \
    -v tp-uv-cache:/home/dev/.cache/uv \
    -v tp-npm-cache:/home/dev/.npm \
    -e CI="${CI:-}" -e TP_PR_BASE="${TP_PR_BASE:-}" \
    "${IMAGE}" "$@"
}

case "${1:-}" in
  build) cmd_build ;;
  shell) docker_run bash ;;
  run)
    shift
    [[ $# -gt 0 ]] || die "usage: scripts/dev.sh run <command...>"
    docker_run "$@"
    ;;
  ci)
    cmd_build
    docker_run bash scripts/ci/run-all.sh
    ;;
  *)
    sed -n '2,13p' "$0"
    exit 2
    ;;
esac
