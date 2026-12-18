# 0003. GitHub repository and branch protection settings

- **Status:** Superseded by [0008](0008-local-only-ci.md)
- **Date:** 2026-10-22

## Context

Phase 1 (REQ-101, REQ-106) needs a private GitHub repository whose `main` branch only changes
through pull requests that pass every CI job in [ADR-0002](0002-repo-layout-container-ci.md).
The repository is owned by a personal account on the GitHub Free plan. The phase 1 plan treated
branch protection on a private Free-plan repository as possibly unavailable; the owner reported
already using it, so it was attempted rather than assumed.

## Decision

- Repository: `aadi005/TradingPlatform`, private, default branch `main`. Created with
  `gh repo create` and the initial 9 phase 1 commits pushed directly to `main` before protection
  was enabled. That bootstrap push was not a pull request, so the PR-size cap did not apply to it.
- Classic branch protection on `main`, applied with
  `gh api -X PUT repos/aadi005/TradingPlatform/branches/main/protection`. GitHub accepted it on
  this account; the settings were read back from the same endpoint:

| Setting | Value | Reason |
| --- | --- | --- |
| Pull request required | yes, 0 approvals | Single developer; GitHub does not let an author approve their own PR |
| Required status checks | `image`, `schemas`, `cpp-gcc`, `cpp-sanitizers`, `cpp-lint`, `python`, `desktop`, `secrets`, `pr-size`, `ci-ok` | Every ADR-0002 job, including the PR-size cap |
| Require branch up to date (`strict`) | no | Avoids forced re-runs that cost Actions minutes; `ci-ok` still gates each PR head |
| Conversation resolution | required | Review comments must be resolved before merge |
| Force push / deletion | blocked | Protects history |
| Enforce for admins | no | Owner keeps an emergency bypass; the local `pre-push` hook still refuses direct pushes |

## Consequences

- Renaming a CI job id breaks merging until the required-check list is updated (ADR-0002).
- The first GitHub CI run (push of the bootstrap commits) passed every job. The cold `image`
  build took 35 minutes on the hosted amd64 runner; the other jobs took 1-2 minutes each.
  Whether the Actions cache makes later runs fast is checked by the first pull request.
- With no admin enforcement, protection relies on the owner not bypassing it casually.

## Sources

- GitHub REST API, branch protection:
  https://docs.github.com/en/rest/branches/branch-protection
- GitHub plans: https://docs.github.com/en/get-started/learning-about-github/githubs-plans
