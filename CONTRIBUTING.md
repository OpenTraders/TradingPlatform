# Contributing

Thanks for helping. These rules apply to people and AI agents alike.

## Before you start

Check the open issues and PRs. If someone already has the work in an open PR, pick something else or
comment to agree an order. For a large change, open an issue first.

## Branches

| Branch | Purpose | Changes by | Merged into |
| --- | --- | --- | --- |
| `main` | Released, tested code | PR from `development` only, owner approves | — |
| `development` | Integration branch | PRs from feature branches only | `main`, one PR per release (merge commit) |
| `<type>/<topic>` | One piece of work: `feat/`, `fix/`, `docs/`, `chore/`, `test/` | its author | `development` (squash), then deleted |

- Branch from the latest `development` and open your PR against `development`. Never open a
  feature PR against `main`.
- Rebase onto `origin/development` before opening or updating a PR, and re-run the checks if the
  tree changed. A stacked PR targets the PR below it.
- `main` and `development` are protected on GitHub: a PR with an approving review from the code
  owner is required; no direct pushes, no force pushes, no deletion.
- Install the local hook once per clone: `scripts/hooks/install.sh`. Its `pre-push` hook also
  refuses direct pushes to `main` and `development`.
- Outside contributors: fork, branch, and open the PR from your fork to `development`.

## Workflow

- Run `scripts/dev.sh ci` before opening a PR. It builds the dev image and runs the job scripts
  `scripts/ci/<job>.sh`. See the README "Development" section. GitHub Actions is never used
  (ADR-0008).

## Local checks

Every PR must pass the full local run (`scripts/dev.sh ci`, with `TP_PR_BASE=origin/development`, or the
base of a stacked PR, for the `pr-size` job) on its exact head commit. Record the results in the PR body. There are no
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
`pr-size` job (run locally: `TP_PR_BASE=origin/development scripts/ci/pr-size.sh`), excluding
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

## Merging

There are no required status checks (no hosted CI). The rules are:

- The full local run is green on the exact head commit.
- The code owner approves every merge; a new push dismisses an earlier approval, and review
  threads must be resolved.
- Feature PRs are squash-merged into `development` (`gh pr merge N --squash --delete-branch`).
- `development` → `main` is one PR per release, merged with a merge commit, approved by the owner.

## Third-party code

Vendored third-party code must keep its license file, with its source and version noted. Only copy code
whose license is compatible with MIT.

## License

By contributing you agree that your contributions are licensed under the [MIT License](LICENSE).
