# 0008. Local-only CI, no GitHub Actions

- **Status:** Accepted
- **Date:** 2026-11-17

## Context

[ADR-0002](0002-repo-layout-container-ci.md) put CI on GitHub Actions on the Free plan (2,000
minutes a month); [ADR-0003](0003-github-repository-settings.md) made its job ids required status
checks behind branch protection. The monthly quota ran out and a $0 Actions budget was set. On
2026-11-08 the owner decided that GitHub Actions is never used for anything, disabled the CI
workflow on GitHub and removed branch protection on `main`. Dependabot version updates were
removed earlier (ADR-0001). The workflow files stayed in the repository until 2026-11-17. Every
job already runs from `scripts/ci/<job>.sh` inside the dev container, so nothing depended on them.

## Decision

- All checks run locally. `scripts/dev.sh ci` runs `scripts/ci/run-all.sh`, which has nine jobs:
  `toolchain-report`, `schemas`, `pr-size`, `secrets`, `python`, `desktop`, `cpp-gcc`,
  `cpp-sanitizers` and `cpp-lint`. `pr-size` runs only when `TP_PR_BASE=<base ref>` is set, e.g.
  `TP_PR_BASE=origin/main scripts/ci/pr-size.sh`. The container runtime is Podman (see the
  2026-12-18 update below).
- Every PR passes the full local run on its exact head; results go in the PR body.
- No server-side required checks or branch protection. The rules: PR-only changes to `main`,
  owner approval for every merge, squash merge, and the local `pre-push` hook
  (`scripts/hooks/install.sh`) as the only guard against direct pushes to `main`.
- `.github/workflows/ci.yml`, `.github/actions/dev-image/action.yml` and `.github/actionlint.yaml`
  are deleted; `CODEOWNERS`, `pull_request_template.md` and `pr-size-exclude.txt` stay.
- This supersedes ADR-0003's branch protection and required checks; the repository itself
  (private `aadi005/TradingPlatform`, default branch `main`) is unchanged. It also supersedes the
  GitHub-specific parts of ADR-0002: the `image` job and Actions cache, the `ubuntu-26.04` runners
  and actionlint, job ids as required status checks, and `ci-ok`. ADR-0002's repository layout, dev
  container and PR-size gate (counting rule, 300 warn, 500 hard cap, exclusion list) still stand,
  enforced by the local `pr-size` job.

## Consequences

- No CI minutes, quota or Actions billing risk.
- Nothing stops a push to `main` on the server: the per-clone `pre-push` hook is bypassed by a
  clone without it or by `--no-verify`.
- A green result exists only as the author's local run in the PR body; reviewers can re-run
  `scripts/dev.sh ci` on the PR head. Re-enabling hosted CI needs a new ADR.

## Sources

- GitHub Docs, disabling and enabling a workflow: https://docs.github.com/en/actions/managing-workflow-runs-and-deployments/managing-workflow-runs/disabling-and-enabling-a-workflow
- GitHub Docs, about billing for GitHub Actions: https://docs.github.com/en/billing/managing-billing-for-your-products/managing-billing-for-github-actions/about-billing-for-github-actions

## Update 2026-12-18: development branch and server-side protection

The repository is now public (`OpenTraders/TradingPlatform`). Work integrates on `development`;
`main` takes one PR per release. Both branches have a GitHub ruleset: a PR with an approving
code-owner review is required, stale approvals are dismissed, review threads must be resolved, and
force pushes and deletion are blocked. Checks still run only locally: there are no required status
checks and GitHub Actions stays disabled. The local `pre-push` hook refuses direct pushes to both
branches. See [CONTRIBUTING.md](../../CONTRIBUTING.md).

## Update 2026-12-18: Podman

`scripts/dev.sh` runs the dev image with Podman (`podman build`, `podman run --userns=keep-id`)
instead of Docker with BuildKit. `TP_PODMAN` replaces `TP_BUILDX`. The Dockerfile and
`.dockerignore` keep their names; Podman reads them as they are.
