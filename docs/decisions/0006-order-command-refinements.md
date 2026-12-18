# 0006. Order command refinements

- **Status:** Accepted
- **Date:** 2026-11-03

## Context

Writing the order protos (IMPL-208) showed gaps in [ADR-0005](0005-values-identifiers-and-socket-protocol.md):
the side of a full-position exit, how cancel and modify block each other, and who placed an order. This
ADR refines ADR-0005 and does not replace it. Owner decisions A–C are dated 2026-11-03.

## Decision

- **A. Side is always required.** With quantity omitted, the engine checks that `side` opposes the
  platform net position, else `PURPOSE_WOULD_INCREASE`. It resolves only the quantity. The request-key
  fingerprint uses the side as sent.
- **B. `ACTION_PENDING`** blocks a cancel only while a modify is `PENDING`, and blocks a modify while a
  cancel or another modify is `PENDING`. Once a modify is `UNKNOWN`, cancel is allowed, including from
  Square off.
- **C. Order scope.** Every order view carries `STRATEGY` or `OPERATOR`; Square off orders are
  `OPERATOR`.
- **`NOT_MODIFIABLE`** (new code): modify of a final, `PENDING_SUBMIT` or `UNKNOWN` order. Nothing is
  recorded.
- **Cancel of a final order** is idempotent: it returns the order unchanged, not an error.
- **Decimal input:** any text matching the ADR-0005 grammar is accepted (`"100.0500"`). Fingerprints and
  all output use the canonical form. A present `Decimal` with an empty `value` is `INVALID_ARGUMENT`.
- **No `OK` error code.** `Error` only appears in a reply's error arm, so its number is reserved.
- **Modify replies** carry that request key's own action (status and requested values) next to the
  order, so a replayed modify key gets its own outcome. Each order view has a revision that increases on
  every change; the newest revision wins.

## Consequences

- A full-position exit with the wrong side is refused rather than silently corrected.
- A cancel is never stuck behind a modify whose outcome is unknown.
- Clients can tell operator orders apart and order views that arrive out of order.

## Sources

- [ADR-0004](0004-engine-durability-and-order-state.md), [ADR-0005](0005-values-identifiers-and-socket-protocol.md)
