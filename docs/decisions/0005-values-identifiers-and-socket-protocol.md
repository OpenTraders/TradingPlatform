# 0005. Values, identifiers, socket protocol, engine checks and error codes

- **Status:** Accepted (refined by [0006](0006-order-command-refinements.md), [0007](0007-session-and-control-refinements.md))
- **Date:** 2026-11-03

## Context

Phase 2 connects a Python strategy to the C++ engine over a Unix socket and enforces the order
rules from [docs/roadmap.md](../roadmap.md). Both languages must agree exactly on how prices are
written, how messages are framed and which request is rejected with which code. This ADR fixes
those contracts. Durability, order states, crash handling and controls are in
[ADR-0004](0004-engine-durability-and-order-state.md). User-facing explanations live in
`docs/user-manual/`.

## Decision

### Exact values

- `tp::domain::Decimal` is an `int64` count of ten-thousandths (fixed scale 10⁻⁴). This covers
  the 0.05 equity/F&O tick and the 0.0025 currency tick.
- Parsing is strict: `-?\d+(\.\d{1,4})?`. More than four decimal places, exponents, `NaN`, spaces
  and a leading `+` are errors. Nothing is ever rounded. Overflow in parsing or in checked
  add/subtract/multiply-by-integer is an error.
- The canonical text form drops trailing zeros (`"100"`, `"100.05"`) and writes `-0` as `"0"`.
- On the wire a decimal is `tp.v1.Decimal { string value = 1; }` in canonical form. An absent
  message means "not given", which is different from zero. Python maps it to `decimal.Decimal`
  with the same grammar.
- Shared vectors in `tests/vectors/decimal.tsv` are run by both GoogleTest and pytest, so the two
  languages cannot drift apart.
- Quantity is an `int64` count of units (shares or contracts, never lots): positive in requests,
  signed in positions. Money is a `Decimal`; quantity × price fits up to about ₹9.2 × 10¹⁴.

### Identifiers

- Instrument: canonical `EXCHANGE:SYMBOL`, e.g. `NSE:INFY`, `NFO:NIFTY26NOVFUT`.
- Product: `INTRADAY | DELIVERY | NORMAL`. The mapping to Kite's MIS/CNC/NRML belongs to the
  Phase 3 adapter.
- Bucket: (account, instrument, product). Positions and ambiguity are tracked per bucket.
- Each instrument has `InstrumentSpec { id, tick_size, lot_size }`, looked up by its exact id.
  Each futures or options expiry is its own instrument. A price must be a multiple of the tick
  size and a quantity a multiple of the lot size. An unknown instrument is rejected. Phase 2 uses
  a small static registry for the fake broker.
- Request key: `[A-Za-z0-9._:-]{1,64}`. Scope and reuse rules are in ADR-0004.
- Broker tag: `tp` + a 6-character base36 database instance id (random, stored at creation) + the
  base36 engine order id, at most 20 characters. It is correlation evidence; the recorded engine
  order id is primary. The journal builds the tag (`Journal::tag`) and stores it with the order;
  the adapter sends it unchanged (amended 2026-11-08, owner: replaces "encoded by the adapter").
  Phase 3 can still change the format after verifying Kite's tag rules without a schema change.

### Sockets and framing

- Two `SOCK_STREAM` Unix sockets in the runtime directory: `strategy.sock` (mode 0660) and
  `control.sock` (mode 0600). The socket fixes the role, so a strategy connection can never send an
  operator command, and Phase 4 can run the worker and the operator as different OS users. Socket
  paths must fit Linux's `sun_path` (at most 107 bytes plus the terminator).
- Frame: a 4-byte big-endian unsigned length, then a serialized `tp.v1.Envelope`. The maximum
  payload is 1,048,576 bytes; a larger frame gets an error frame and the connection is closed.
- The first frame must be `Hello { protocol_version, role, strategy_id, deployment_id }` within
  5 seconds. Compatibility follows ADR-0002: equal, non-zero majors. Otherwise
  `HelloAck { ok = false }` and close.
- `Envelope.correlation_id` (uint64) is chosen by the client per request and echoed in exactly one
  reply. Replies can arrive in any order. Bus events carry correlation 0 and a per-connection
  `seq`. Correlation ids are unrelated to request keys.
- Messages use Protobuf edition 2023, where fields have explicit presence by default, so a missing
  field is distinguishable from zero.

### Flow control

| Limit | Default | When exceeded |
| --- | --- | --- |
| Requests in flight per connection | 64 | `BUSY`, before the request is accepted; nothing recorded |
| Outbound buffer per connection | 4 MiB | Ticks are dropped and `TicksDropped { count }` is sent when space returns. Order, fill and position events are never dropped: if they would overflow, the connection is closed and the client reconnects and takes a `Snapshot` |
| Frame size | 1 MiB | Error frame, then close |

### SDK timeouts and defaults

- The SDK's default request timeout is **15 s**, deliberately longer than the engine's 10 s
  dispatch deadline, so the engine normally answers `UNKNOWN` before the SDK gives up.
- If the timeout expires or the connection drops before a reply, order commands raise
  `OutcomeUnknown`. The SDK never resends; the caller retries with the same key or calls
  `get_order(request_key)`.
- `connect()` takes its defaults from `TP_STRATEGY_SOCKET`, `TP_STRATEGY_ID` and
  `TP_DEPLOYMENT_ID`. The Phase 4 worker launcher sets them.

### Engine checks on submit and modify

Checks run before anything is recorded. Any failure is a "not accepted" answer.

1. **Validation:** price and trigger as required by the order type (LIMIT needs a price, MARKET
   must not have one, SL needs both, SL_M needs only a trigger); tick and lot multiples; quantity
   omitted only for `close`, `stoploss` and `target`.
2. **Per-order cap:** `max_quantity` and `max_value` from engine flags. Value is quantity × the
   limit price, or the trigger price for SL_M, or the **last tick** for MARKET. No reference price →
   `NO_REFERENCE_PRICE`. The cap applies to every strategy order purpose,
   including full-position exits. Square off closes are not capped (amended 2026-11-07, owner: the cap is user-set; an explicit Square off overrides it).
3. **Purpose:** `order` is limited only by the cap. `close`, `stoploss` and `target` with a quantity
   are checked against the filled platform position: net 0 → `NO_PLATFORM_POSITION`; same side as
   the position → `PURPOSE_WOULD_INCREASE`; larger than the position → `PURPOSE_WOULD_FLIP`. In a
   clear bucket, resting orders do not reserve quantity, so a full-size stop-loss and a full-size
   target can rest together.
4. **Omitted quantity:** resolves to |platform net| on the opposite side when accepted, is stored,
   and is never resized. Net 0 → `NO_PLATFORM_POSITION`; ambiguous bucket → `AMBIGUOUS_BUCKET`. The
   resolved quantity is checked against the lot size again → `INVALID_ARGUMENT` if it is not a
   whole number of lots.
5. **Ambiguous bucket, explicit quantity.** Let R be the remaining quantity of all non-final
   opposite-side platform orders in the bucket, counting `UNKNOWN` and `PENDING_SUBMIT` at their full
   remaining quantity; for a modify, the order being modified is left out of R. The exit is allowed
   only if qty + R ≤ |platform net|, the broker's latest position has the same sign as the platform
   position, and qty + R ≤ |broker net|. So the account can never flip. Checks run in this order:
   the normal purpose check; broker position unknown → `BROKER_POSITION_UNKNOWN`; broker position zero,
   opposite in sign, or smaller than qty + R → `AMBIGUOUS_EXCEEDS_BROKER_POSITION`; qty + R larger than
   the platform position → `PURPOSE_WOULD_FLIP`.

Worked example: the platform bought 100 and a manual trade sold 40, so the broker shows +60. SELL 60
is accepted; SELL 61 and SELL 100 are rejected `AMBIGUOUS_EXCEEDS_BROKER_POSITION`; a full close is
rejected `AMBIGUOUS_BUCKET`. While that first SELL 60 rests, a second SELL 60 is rejected
`AMBIGUOUS_EXCEEDS_BROKER_POSITION`; after the first is cancelled, a new SELL 60 is accepted. With a
pre-existing manual +50 and the platform's +100 (broker +150), SELL 100 is accepted and a full close
is rejected.

The broker position is kept in memory only. After a restart, until a position report arrives,
ambiguous explicit exits return `BROKER_POSITION_UNKNOWN`.

### Modify

- Modify has its own request key, stored in `order_actions` in its own `(scope, key)` namespace,
  separate from order keys.
- The new quantity must be at least the filled quantity, else `INVALID_ARGUMENT`. The cap,
  purpose and ambiguity checks apply to the remaining quantity (new quantity − filled).
- Modify while a cancel is pending, and cancel while a modify is pending, return `ACTION_PENDING`.
- No broker answer by the dispatch deadline makes the modify action `UNKNOWN`. The order keeps its
  last confirmed values and `modify_pending` stays visible. Nothing is resent.

### Ambiguity

A bucket becomes ambiguous, and stays so in Phase 2, for one of three reasons:

| Reason | Trigger |
| --- | --- |
| `EXTERNAL_FILL` | A fill without our order identity, including one before any platform order in that bucket |
| `OVERFILL` | A platform fill larger than the order's remaining quantity. The fill is recorded and counted, never dropped |
| `POSITION_MISMATCH` | Any difference between the broker's position and the platform position, including holdings from before the platform started |

**Settle rule.** The position comparison runs only when every platform order in the bucket is final,
with filled quantity matching its state, and the position report is newer than the bucket's last
platform fill. This prevents false alarms when a position report arrives before the fill that caused
it.

**Recorded limitation.** While a platform order is open in the bucket, for example a resting
stop-loss, the comparison does not run there. A manual trade made meanwhile is found once that order
is final, or at once if the broker reports it as a fill.

**Amendment (2026-11-16, IMPL-250).** "Filled quantity matching its state" means: a FILLED order has
fills for all its quantity, and every final order has at least the cumulative filled quantity of its
latest final broker update. That update quantity and the broker position are kept in memory only and
come back with the adapter's resync replay; until then an order counts as complete. The check runs
on each position report, when an update finds an order final and after each counted platform fill.

The adapter's replay order is part of the contract (`BrokerAdapter::resync`): a bucket's replayed
position comes after every replayed final order update and fill of the bucket, and no position of a
bucket is returned between `resync()` and its replay. Otherwise a restart that lost a final order's
last fill would mark a false `POSITION_MISMATCH`. A position's `provider_ns` is in the fills' clock
(see `AccountPosition`).

### Error codes

| Code | Meaning | Recorded? |
| --- | --- | --- |
| `INVALID_ARGUMENT` | Bad key, value, order fields, lot multiple, or modify below filled | No |
| `CAP_QUANTITY` / `CAP_VALUE` | Above the per-order cap | No |
| `NO_REFERENCE_PRICE` | MARKET order with no tick received yet (not Square off closes) | No |
| `PURPOSE_WOULD_INCREASE` / `PURPOSE_WOULD_FLIP` | Exit on the wrong side or too large | No |
| `NO_PLATFORM_POSITION` | Exit with no platform position | No |
| `AMBIGUOUS_BUCKET` | Full-position exit in an ambiguous bucket | No |
| `AMBIGUOUS_EXCEEDS_BROKER_POSITION` | Ambiguous-bucket exit beyond the broker position | No |
| `BROKER_POSITION_UNKNOWN` | Ambiguous-bucket exit with no broker position yet | No |
| `KEY_CONFLICT` | Key reused with different parameters | No |
| `BUSY` | Too many requests in flight | No |
| `ACTION_PENDING` | Modify during cancel, or cancel during modify | No |
| `ALGO_STOPPED` / `NOT_STARTED` | Deployment stopped, or never started | No |
| `UNKNOWN_ORDER` / `NOT_CANCELLABLE` | No such order, or `PENDING_SUBMIT`/`UNKNOWN` cannot be cancelled | No |
| `PROTOCOL_INCOMPATIBLE` | Handshake failed | No |
| `RATE_LIMITED` | Reserved for Phase 3 | n/a |
| `INTERNAL` | Engine bug; reported, never hidden | Depends |

A broker rejection is not an error code: it is a recorded order in state `REJECTED`.

## Consequences

- Prices are never rounded; the strategy must send valid tick multiples.
- Rules shared by C++ and Python are proven by the same TSV vectors.
- In an ambiguous bucket an exit can be refused until a broker position report arrives, and the
  account can never be flipped by stacked exits.
- A real manual trade can go unnoticed as a position mismatch while a platform order rests in that
  bucket, unless the broker reports it as a fill.
- Kite's tag length and character set are not yet verified; Phase 3 verifies them in its own ADR.

## Sources

- https://protobuf.dev/editions/features/
- https://man7.org/linux/man-pages/man7/unix.7.html
- https://docs.python.org/3.14/library/asyncio-stream.html
