# 0002. Repository layout, container-first CI and PR gates

- **Status:** Accepted (CI-on-GitHub parts superseded by [0008](0008-local-only-ci.md))
- **Date:** 2026-10-22

## Context

Phase 1 (REQ-101..106) needs a monorepo with real but minimal skeletons, CI that gates every
pull request, and a local command that reproduces CI exactly. The repository is a private
repository owned by a personal account on the GitHub Free plan: 2,000 Actions minutes a month,
500 MB of Packages storage, and no GitHub secret scanning for this kind of repository.
Toolchain pins are in [ADR-0001](0001-toolchain-baseline.md).

## Decision

### Layout

| Path | Contents now |
| --- | --- |
| `schemas/tp/v1/` | Protobuf wire contracts (`ProtocolVersion` handshake) |
| `native/{proto,domain,cli}/` | C++23: generated protobuf target, pure domain rules (protocol compatibility), `tpctl` |
| `sdk/python/` | Python SDK `tradingplatform` (distribution `tradingplatform-sdk`; both names provisional) |
| `apps/desktop/` | Electron main process + preload in TypeScript, with a tested security baseline |
| `tests/vectors/` | Cross-language test vectors used by both GoogleTest and pytest |
| `packaging/dev/` | Dev/CI image (`Dockerfile`) and the pin manifest `versions.env` |
| `scripts/` | `dev.sh` (container entry point), `ci/<job>.sh` (CI jobs), `gen-proto.sh`, `hooks/` |
| `docs/` | `roadmap.md`, `progress.md`, `decisions/` |

`native/engine/` and `native/adapters/fake/` are created in Phase 2 together with their code
(listed in `native/README.md`). Git does not track empty directories, and a placeholder file
would be a meaningless stub (REQ-102).

### Container-first CI

- One image, `packaging/dev/Dockerfile` (Ubuntu 26.04 by digest), is the only supported build
  environment, locally and in CI. Every CI job runs `scripts/ci/<job>.sh` inside it.
  `scripts/dev.sh ci` builds the image and runs `scripts/ci/run-all.sh`, which runs the same
  scripts in CI order. That makes "reproduce CI locally" one command.
- `packaging/dev/versions.env` is the single pin source. The Dockerfile sources it during the
  build. The base image `FROM` line is literal, so Dependabot can propose digest updates, and
  `scripts/ci/toolchain-report.sh` fails if it differs from `UBUNTU_IMAGE` or if any installed
  tool drifts from its pin. A Dependabot base-image PR therefore stays red until versions.env
  (and ADR-0001 where relevant) is updated in the same PR. That is deliberate. The same applies to the desktop npm pins
  `ELECTRON_VERSION` and `TYPESCRIPT_VERSION`, which `scripts/ci/desktop.sh` checks against
  `apps/desktop/package.json` and the installed modules.
- The image is **not pushed to GHCR**: it is well over the Free plan's 500 MB Packages quota.
  The `image` job builds it with Buildx and writes the GitHub Actions cache (`type=gha`,
  `mode=max`). Downstream jobs rebuild from that cache (`load: true`), which is a cache hit once
  `image` has finished. Only `image` writes the cache.
- All jobs use `runs-on: ubuntu-26.04`, never `ubuntu-latest`. Every third-party action is pinned
  by full commit SHA with a version comment. `actionlint` 1.7.12 does not yet know the
  `ubuntu-26.04` label, so `.github/actionlint.yaml` declares it.

### Required checks

The CI job ids are the required status checks: `image`, `schemas`, `cpp-gcc`, `cpp-sanitizers`,
`cpp-lint`, `python`, `desktop`, `secrets`, `pr-size`, `ci-ok`. `ci-ok` depends on every other
job, runs `if: always()` and fails unless all of them succeeded. The only exception is
`pr-size`, which may be `skipped` on non-PR events. **Never rename a job without updating branch
protection in the same change**, or merges deadlock. CONTRIBUTING.md mirrors this list.

### PR-size gate (user requirement, 2026-10-22)

- The `pr-size` job runs on `pull_request` only. It counts additions + deletions of the PR
  against the merge base (`git diff --numstat --no-renames <merge-base> HEAD`).
- **More than 500 counted lines fails the job (hard cap, no override label). More than 300
  passes with a warning annotation ("ideally <= 300").**
- Excluded from the count (one reviewed list, `.github/pr-size-exclude.txt`, gitignore-style
  globs): lockfiles, generated code (protobuf output, `generated/`, `*.d.ts`), vendored code
  (`third_party/`), test fixtures and vectors (`tests/fixtures/`, `testdata/`, `*.tsv`), pure
  config boilerplate (tsconfig, ESLint/Prettier/Vite/Vitest configs, `.editorconfig`,
  `.gitignore`, `.gitattributes`, `.clang-format`, `.clang-tidy`, `CMakePresets.json`), and
  GitHub templates (PR/issue templates, CODEOWNERS, dependabot.yml). Workflows, scripts,
  `pyproject.toml`, `package.json` and all hand-written source and docs count. Binary files
  count as 0 but are listed. Changes to the exclusion list itself count.
- It runs on the host runner with git + Python, not in the dev image: it needs neither the
  toolchain nor the 10+ minute cold image build. Its logic (`scripts/ci/pr_size.py`) is
  unit-tested in the `python` job.
- The initial bootstrap of `main` is a direct push, not a PR, so it is not subject to the cap.

### Code rules

- **Protocol compatibility (provisional):** two peers are compatible if and only if their
  protocol majors are equal and non-zero. A minor difference is compatible and reported. Major 0
  means "unset" and is rejected, with the local side checked first. Implemented in
  `native/domain` and `sdk/python`. Both are tested against `tests/vectors/protocol_compat.tsv`,
  so the two languages cannot diverge. Current protocol version: 1.0.
- **C++ style:** clang-format `BasedOnStyle: LLVM`, `ColumnLimit: 100`. clang-tidy runs with
  `WarningsAsErrors: '*'` on `native/` sources (generated code excluded). The build uses
  `-Wall -Wextra -Wpedantic -Wconversion ... -Werror` on our targets only.
- **Secret scanning:** GitHub secret scanning is not available for this repository, so the
  `secrets` job runs gitleaks 8.30.1 over the full history. It uses the default rules plus a
  Kite Connect credential rule (`.gitleaks.toml`).

## Consequences

- A cold image build compiles Abseil, Protobuf and GoogleTest. Expect about 10-20 minutes on
  a 4-vCPU runner. Cache eviction (7 days unused, 10 GB per repository) triggers it again.
- About 10 jobs per run use the Actions minutes budget. `concurrency` cancels superseded runs.
- Developers need a container runtime; Podman since 2026-12-18 ([ADR-0008](0008-local-only-ci.md)). Native macOS builds are unsupported.
- Large features must land as a series of PRs of at most 500 counted lines, ideally 300 or fewer.

## Sources

- https://docs.github.com/en/get-started/learning-about-github/githubs-plans
- https://docs.github.com/en/code-security/secret-scanning/introduction/about-secret-scanning
- https://docs.docker.com/build/cache/backends/gha/
- https://docs.github.com/en/actions/writing-workflows/choosing-what-your-workflow-does/using-jobs-in-a-workflow
- https://docs.github.com/en/code-security/dependabot/working-with-dependabot/dependabot-options-reference
- https://github.com/rhysd/actionlint/blob/v1.7.12/docs/config.md
- https://github.com/actions/runner-images/issues/14747
