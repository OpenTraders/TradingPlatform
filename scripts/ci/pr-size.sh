#!/usr/bin/env bash
# Job "pr-size" (needs a base ref): changed lines vs the merge base must be <= 500
# (warning above 300). Exclusions: .github/pr-size-exclude.txt. Needs only git + python3,
# so it runs on the host and does not need the dev image.
#   TP_PR_BASE   base ref to compare against (leftover fallback: origin/$GITHUB_BASE_REF)
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "${root}"

base="${TP_PR_BASE:-}"
if [[ -z "${base}" && -n "${GITHUB_BASE_REF:-}" ]]; then
  base="origin/${GITHUB_BASE_REF}"
fi
if [[ -z "${base}" ]]; then
  echo "pr-size: no base ref (set TP_PR_BASE e.g. TP_PR_BASE=origin/main)" >&2
  exit 2
fi

merge_base="$(git merge-base "${base}" HEAD)" || {
  echo "pr-size: cannot find merge base of ${base} and HEAD (fetch more history)" >&2
  exit 2
}
echo "pr-size: diff ${base}...HEAD (merge base ${merge_base})"
git diff --numstat -z --no-renames "${merge_base}" HEAD |
  python3 scripts/ci/pr_size.py .github/pr-size-exclude.txt
