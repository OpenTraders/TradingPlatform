#!/usr/bin/env bash
# The local CI job set: runs every scripts/ci/<job>.sh that exists, in order (cheap jobs first).
# pr-size runs only when TP_PR_BASE names a base ref (pr-size needs a base ref).
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
cd "${TP_ROOT}"

JOBS=(toolchain-report schemas pr-size secrets python desktop cpp-gcc cpp-sanitizers cpp-lint)

declare -A result
overall=0
for job in "${JOBS[@]}"; do
  script="scripts/ci/${job}.sh"
  if [[ "${job}" == pr-size && -z "${TP_PR_BASE:-}" ]]; then
    result[${job}]="SKIP (set TP_PR_BASE=<base ref> to run)"
    continue
  fi
  if [[ ! -f "${script}" ]]; then
    result[${job}]="MISSING"
    continue
  fi
  echo "================================================================ ${job}"
  start=${SECONDS}
  if bash "${script}"; then
    result[${job}]="PASS ($((SECONDS - start))s)"
  else
    result[${job}]="FAIL ($((SECONDS - start))s)"
    overall=1
  fi
done

echo "================================================================ summary"
for job in "${JOBS[@]}"; do
  printf '  %-18s %s\n' "${job}" "${result[${job}]}"
done
exit ${overall}
