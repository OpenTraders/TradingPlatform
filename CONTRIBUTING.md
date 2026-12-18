# Contributing

Thanks for helping. These rules apply to people and AI agents alike.

## Before you start

Check the open issues and PRs. If someone already has the work in an open PR, pick something else or
comment to agree an order. For a large change, open an issue first.

## Workflow

- `main` changes only through pull requests. Branch names: `<type>/<short-topic>`, for example
  `feat/protocol-handshake`, `fix/tpctl-usage`, `docs/...`, `chore/...`.
- Install the local guard once per clone: `scripts/hooks/install.sh`. Its `pre-push` hook refuses
  direct pushes to `main` (deliberate exception: `TP_ALLOW_MAIN_PUSH=1`, used only for the
  initial repository push).
- Outside contributors: fork, branch, and open the PR from your fork to `main`.
- Run `scripts/dev.sh ci` before opening a PR. It builds the dev image and runs the job scripts
  `scripts/ci/<job>.sh`. See the README "Development" section. GitHub Actions is never used
  (ADR-0008).

## Local checks

Every PR must pass the full local run (`scripts/dev.sh ci`, with `TP_PR_BASE=origin/main` for the
`pr-size` job) on its exact head commit. Record the results in the PR body. There are no
server-side checks and GitHub Actions is never used (ADR-0008). The jobs:

<!-- required-checks:start -->
- `toolchain-report`
- `schemas`
- `cpp-gcc`
- `cpp-sanitizers`
- `cpp-lint`
- `python`
- `desktop`
- `secrets`
- `pr-size`
<!-- required-checks:end -->

## PR size

A PR's changed lines (additions + deletions against the merge base) are counted by the
`pr-size` job (run locally: `TP_PR_BASE=origin/main scripts/ci/pr-size.sh`), excluding
lockfiles, generated code, vendored code, test fixtures/vectors and
standard config boilerplate listed in `.github/pr-size-exclude.txt`.

- **Over 300 lines: split the PR.** The job passes with a warning.
- **500 lines is a hard cap.** The job fails; there is no override label.

The exclusion list is itself counted when changed, so edits to it are visible in review.

## User manual

`docs/user-manual/` describes what the platform does for strategy authors and operators.

- A PR that adds or changes user-visible behaviour (order rules, purpose tags, full-position
  exits, the per-order cap, request keys and unknown outcomes, ambiguity, Square off, Stop algo,
  crash and restart behaviour, setup) updates the relevant manual page **in the same PR**.
- Every example in the manual must match a test in that PR. Reviewers and verifiers check this.
- Create a page only when its first behaviour lands; no empty stubs. Mark a page "Engine-only"
  while its behaviour cannot be reached from the SDK or `tpctl`, and update its status in
  `docs/user-manual/README.md`.

## Decisions and progress

- Significant or hard-to-reverse decisions get an ADR in `docs/decisions/` (see its README).
- Update `docs/progress.md` when behaviour, commands or known limitations change.

## Every PR

1. **One topic, small** (see PR size below). Split larger work into stacked PRs. Never drop tests to fit.
2. **Tests** for new non-trivial logic, and doc updates in the same PR.
3. **Review** by someone who did not write it. The review checks correctness, tests, docs, and a mandatory
   **Cut input handling** section: no validation, guard or error path was removed or weakened to shorten the
   code. A guard that looks dead is flagged, never deleted.
4. **Run every check locally** on the exact head commit and paste the result into the PR.

## No GitHub Actions

This repository does not use GitHub Actions or any hosted CI, and PRs that add workflows will not be merged.
Every check runs locally before pushing (ADR-0008).

## Secrets

Never commit credentials: no Kite API keys, API secrets, access tokens, `.env` files or private
keys. Kite secrets live only on the VPS engine side (docs/roadmap.md). `.gitignore` blocks common
secret file patterns, and the `secrets` job runs gitleaks locally over the full
history before each merge.
If a secret is committed, treat it as leaked: revoke and rotate it, then remove it from history.

## Branch rules

There is no server-side branch protection and there are no required status checks. The rules are:

- PR-only changes to `main`.
- The full local run is green on the exact head commit.
- The owner approves every merge.
- Squash merge (`gh pr merge N --squash`).
- The local `pre-push` hook is installed; it is the only guard against direct pushes to `main`.

## Third-party code

Vendored third-party code must keep its license file, with its source and version noted. Only copy code
whose license is compatible with MIT.

## License

By contributing you agree that your contributions are licensed under the [MIT License](LICENSE).
