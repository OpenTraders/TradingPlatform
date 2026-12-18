# 0007. Session and control refinements

- **Status:** Accepted
- **Date:** 2026-11-03

## Context

The IMPL-209 session, bus and control protos showed gaps in ADR-0005 and ADR-0004 "Controls". This ADR
refines both. Owner decisions 2026-11-03; the engineering rules are coordinator decisions.

## Decision

- **New error codes.** `DEPLOYMENT_ACTIVE` (23): StartAlgo while another deployment is ACTIVE.
  `SQUARE_OFF_RUNNING` (24): StartAlgo while a Square off is RUNNING, so Start is refused during a square
  off (refines ADR-0004).
- **Strategy event scope.** OrderEvent and FillEvent are sent for the strategy's own orders only.
  PositionEvent and Snapshot positions cover every bucket. Operator orders are visible only in EngineStatus,
  but they still count in the ambiguous-bucket exit limit (the R term of ADR-0005).
- **Identifiers.** `strategy_id` and `deployment_id` match `[A-Za-z0-9._:-]{1,64}`. `operator` is
  reserved as a strategy id (it is the operator request-key scope); a Hello with it is `INVALID_ARGUMENT`.
- **Engineering rules.**
  - A required field that is absent or UNSPECIFIED is `INVALID_ARGUMENT` in every tp.v1 request.
  - `SquareOff.wait_ms` is at most 300 000, else `INVALID_ARGUMENT`. A client's SquareOff reply timeout
    is `wait_ms` plus a margin. Progress is watched with `EngineStatus.last_square_off`; SquareOff is never
    resent to poll, because one sent after the operation ended starts a new operation.
  - StopAlgo is idempotent. `HelloAck` has no `ok`: present `error` means refused; it always carries
    the engine's `protocol_version`.

## Consequences

- Start conflicts get their own codes; a strategy sees only its own orders; polling cannot re-run square off.

## Sources

- [ADR-0004](0004-engine-durability-and-order-state.md), [ADR-0005](0005-values-identifiers-and-socket-protocol.md)
