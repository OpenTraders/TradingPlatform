#!/usr/bin/env bash
# Use the repository's hooks (scripts/hooks/) for this clone.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
git config core.hooksPath scripts/hooks
echo "git hooks installed: core.hooksPath=$(git config core.hooksPath)"
