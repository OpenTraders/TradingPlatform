# User manual

This manual is for people who write strategies for the platform and people who operate it. It
describes what the platform does, in the order you meet it: running the demo, placing orders,
reading positions, using the controls, and what happens when something goes wrong.

It covers only behaviour that exists. A page is added by the pull request that first introduces
its behaviour, so some pages below do not exist yet.

## Page status

| Status | Meaning |
| --- | --- |
| Available | You can use this today through the Python SDK or `tpctl`. |
| Engine-only | The engine enforces this rule, but the SDK or `tpctl` cannot reach it yet. |
| Planned | Not written yet. The task that writes it is listed below. |

## Pages

| Page | Covers | Written by | Status |
| --- | --- | --- | --- |
| getting-started.md | Running the demo step by step | IMPL-227 | Planned |
| orders.md | Order fields, prices and quantities, order statuses, per-order cap, purpose tags, full-position exits, what happens on submit, request keys and unknown outcomes, cancel, modify | IMPL-202, 240, 203, 230, 204, 205, 213, 248, 232, 215, 234, 251 | Engine-only |
| positions-and-ambiguity.md | Platform position and broker position, fills and duplicates, when a bucket becomes ambiguous, exits in an ambiguous bucket with worked examples | IMPL-231, 247, 233, 250, 249 | Engine-only |
| controls.md | The square-off report (engine flat is not account flat); Start and Stop algo; later Square off + stop | IMPL-217, 218, 236, 252 | Engine-only (Square off has no deadlines yet) |
| reliability.md | How an unknown order gets resolved, crash and restart behaviour, what is kept across restarts, what to do after an unknown outcome | IMPL-214, 216, 235, 239 | Engine-only |
| sdk.md | Python values (prices, enums, value types), errors and what to do | IMPL-224 (complete) | Available |
| cli.md | `tpctl` reference: status, start, stop-algo, square-off, fake inject-fill | IMPL-223, 237 | Planned |
| engine.md | Running `tp-engine`, flags, the fake broker, files it creates, exit codes, logs | IMPL-222, 255 | Planned |

The task ids refer to the Phase 2 plan. When the last Phase 2 task (IMPL-228) lands, every page
listed here exists and its status is correct.

## Keeping the manual current

Any pull request that adds or changes user-visible behaviour updates the relevant page in the
same pull request. Examples in the manual must match tests in that pull request. See
[CONTRIBUTING.md](../../CONTRIBUTING.md#user-manual).
