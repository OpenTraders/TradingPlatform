## Summary

<!-- What changes and why, in a few lines. -->

Cut input handling: <!-- `none`, or the guards the review found cut and that were restored -->

## Links

<!-- REQ-/IMPL- ids, issue, ADR. -->

## Size

Changed lines (excluding `.github/pr-size-exclude.txt` paths) must stay **<= 500 (hard cap)**;
split PRs over **300** lines. Check with `TP_PR_BASE=origin/<base branch> scripts/ci/pr-size.sh` (usually `origin/development`).

## Checklist

- [ ] `scripts/dev.sh ci` passed locally
- [ ] Tests added or updated at risk boundaries
- [ ] No secrets, credentials, Kite API keys or access tokens (the local `secrets` job runs gitleaks)
- [ ] `docs/progress.md` and/or an ADR updated if behaviour or a decision changed
- [ ] User manual (`docs/user-manual/`) updated in this PR, with examples matching tests (or: no user-visible change)
- [ ] No production-readiness, latency or compliance claims that are not demonstrated
