#!/usr/bin/env bash
# CI job "desktop": npm ci (no Electron binary), versions.env pin drift check, eslint, tsc --noEmit, vitest.
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
require_in_container
cd "${TP_ROOT}/apps/desktop"

export ELECTRON_SKIP_BINARY_DOWNLOAD=1
npm ci --no-audit --no-fund

load_versions
# versions.env must match package.json's exact pins and what npm installed.
for pkg in electron typescript; do
  key=${pkg^^}_VERSION; want=${!key}
  declared=$(node -p "require('./package.json').devDependencies['${pkg}']")
  installed=$(node -p "require('${pkg}/package.json').version")
  [[ "$declared" == "$want" && "$installed" == "$want" ]] || die \
    "${pkg} drift: versions.env=${want} package.json=${declared} installed=${installed}; update packaging/dev/versions.env, apps/desktop/package.json and package-lock.json together"
done
npm run lint
npm run typecheck
npm run test
