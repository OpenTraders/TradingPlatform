# Desktop app (Electron)

Electron 44 + TypeScript 6 main process and preload. No renderer UI yet (React arrives in
Phase 5, ADR-0001). The main process applies a tested security baseline
(`src/main/security.ts`: context isolation, sandbox, no Node.js integration, web security) and
blocks pop-ups and navigation.

## Checks (CI job `desktop`)

```sh
scripts/dev.sh run scripts/ci/desktop.sh   # npm ci, eslint, tsc --noEmit, vitest
```

`package-lock.json` is generated inside the dev container (Linux) and committed.

## Manual smoke run on the macOS host (optional, not part of CI)

```sh
cd apps/desktop
npm ci && npx tsc -p . && npx electron dist/main/main.js
```

The preload is `src/preload/preload.cts` (compiled to `preload.cjs`) because sandboxed preload
scripts cannot be ES modules.
