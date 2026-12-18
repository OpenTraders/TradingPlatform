# 0004. Engine durability, order state, crash points and controls

- **Status:** Accepted
- **Date:** 2026-11-03

## Context

Phase 2 builds the core engine against a deterministic fake broker (REQ-201..208 in the Phase 2
plan). The engine must never place an order twice, never lose or double-count a fill, and survive
a crash at any point in order handling. These rules have to be fixed before any engine code is
written, because every later task depends on them. Values, identifiers and the socket protocol are
in ADR-0005. User-facing explanations live in `docs/user-manual/`, written by the tasks that build
each behaviour.

The owner's first-release decisions are in [docs/roadmap.md](../roadmap.md). Where this ADR
describes a control or an ambiguity rule, it implements those decisions.

## Decision

### Process and threading

- `tp-engine` runs **one thread**: a `poll()` loop over the two listening sockets, client
  connections and one timer deadline (the next fake-broker event or dispatch deadline). All order,
  fill and position state, SQLite writes and socket writes happen on that thread. There are no
  locks and no data races, and tests are deterministic.
- The spec (§2) describes separate persistence workers. Phase 2 commits on the loop thread instead.
  That is enough for fake-broker volumes. A test prints commit latency for information only. The
  `Journal` interface hides the choice, so a persistence thread can be added before Phase 3 if
  latency requires it.
- Broker adapters are **asynchronous by contract**. `submit`, `modify` and `cancel` return at once;
  results arrive later as `BrokerEvent`s that the loop drains with `adapter.poll(now)`. The Phase 3
  Kite adapter can then do network I/O off the loop thread without changing the engine.
- Time comes only from a `Clock`: `SystemClock` in the binary, `ManualClock` in tests. The fake
  broker uses the same clock. Tests never sleep.

### Storage

| Setting | Value |
| --- | --- |
| `journal_mode` | `WAL`, read back and checked to be `wal` |
| `synchronous` | `FULL` (2), also the compiled-in WAL default; read back and checked at open |
| `foreign_keys` | `ON`, also the compiled-in default |
| Tables | `STRICT` |
| `journal_size_limit` | 67108864 (64 MiB); default auto-checkpoint |
| Single writer | exclusive `flock` on `<db>.lock`; a second engine exits with LOCKED |
| Other tools | open the journal read-only (`sqlite3 -readonly`); the flock does not stop them writing, and `SQLITE_BUSY` is a fatal engine fault, never retried |
| Migrations | forward-only by `PRAGMA user_version`, each in one transaction; a newer schema is refused |

SQLite 3.54.1 is vendored as source and compiled with `SQLITE_DQS=0 SQLITE_THREADSAFE=0
SQLITE_DEFAULT_MEMSTATUS=0 SQLITE_DEFAULT_WAL_SYNCHRONOUS=2 SQLITE_DEFAULT_FOREIGN_KEYS=1
SQLITE_OMIT_DEPRECATED SQLITE_OMIT_SHARED_CACHE SQLITE_OMIT_LOAD_EXTENSION
SQLITE_LIKE_DOESNT_MATCH_BLOBS SQLITE_DEFAULT_FILE_PERMISSIONS=0600`.

`SQLITE_DEFAULT_FILE_PERMISSIONS=0600` was added after this ADR was accepted, an approved deviation
from the option list above (owner, 2026-11-05): the database and its `-wal` and `-shm` files are
created owner-only whatever the umask, like `<db>.lock`.

Why `FULL` and not `NORMAL`: in WAL mode, `NORMAL` keeps the database consistent, but the last
commits may roll back after a power loss or OS crash. `FULL` adds a sync after each commit and is
durable across power loss. Both are durable across an application crash. An acknowledged order
must not disappear after a power cut, so the engine pays for `FULL`.

### Commit before effect

**Every state change is committed before any effect outside the engine**: an adapter call, a socket
reply or a bus event. There is one transaction per command and one per drained broker event.
Commits are always explicit: `Db` and `Transaction` destructors only roll back, never commit.

### Order state

- States: `PENDING_SUBMIT → WORKING → PARTIALLY_FILLED → FILLED`; final states `REJECTED`,
  `CANCELLED`, `EXPIRED`; and `UNKNOWN`, which means the order may have reached the broker.
- Final states never revert. A status update never moves an order backwards and never changes its
  filled quantity. Filled quantity and positions come **only from fills**, deduplicated by broker
  fill id.
- `UNKNOWN` is resolved only by broker evidence: an order update or fill that carries our tag or
  broker order id. It is never treated as failed and never resent.
- Flags kept separate from fill progress: `cancel_pending`, `cancel_unconfirmed`,
  `modify_pending`.
- **Dispatch deadline** (default 10 s): no broker result for a submit by then → `UNKNOWN`. The same
  deadline bounds cancel and modify. An unconfirmed cancel keeps `cancel_pending` and gets
  `cancel_unconfirmed`. An unconfirmed modify becomes a modify action in state `UNKNOWN`; the order
  keeps its last confirmed values. Neither is ever resent.
- A fill larger than the order's remaining quantity is still recorded and counted, because it is
  real. The bucket becomes ambiguous with reason `OVERFILL`.

### Idempotency

- Request keys are scoped to `(strategy_id, key)`; operator workflows use scope `operator`. The
  engine stores a fingerprint of the request as sent (an omitted quantity is fingerprinted as
  "omitted", not as its resolved size).
- Same key and same parameters → the existing order in whatever state it is in, including
  `REJECTED` and `UNKNOWN`. Same key with different parameters → `KEY_CONFLICT`, nothing recorded.
  Keys are kept for the life of the database; a key used by a rejected order cannot be reused.
- Modify has its own request key in a separate namespace (`order_actions`). Cancel needs no key:
  it is idempotent by engine order id, and a repeated cancel while one is pending makes no second
  broker call.

### Crash points

| Point | Durable state after restart | Same-key retry |
| --- | --- | --- |
| C1 before the intent commit | nothing | creates the order (nothing had been sent) |
| C2 intent committed, adapter not called | `PENDING_SUBMIT`, set to `UNKNOWN` at recovery | returns the `UNKNOWN` order; not resent |
| C3 adapter called, result not committed | `UNKNOWN`; broker evidence from resync or a later update resolves it | returns the existing order; not resent |
| C4 result committed | `WORKING` or `REJECTED` | returns the existing result |
| C5 fill received, not committed | fill absent; resync redelivers it and it is counted once | not applicable |

Without a second commit per submit, C2 cannot be told apart from C3 after a restart. Both are
treated as `UNKNOWN`: an order that was sent is never sent again.

**Recorded limitation: `UNKNOWN` has no exit in Phase 2.** An order caught at C2 never reached the
broker, so no evidence will ever arrive for it. It stays `UNKNOWN`. The user can check the broker's
order book, query or retry with the same key, and place explicit-quantity exits. The user cannot
cancel it or have the engine mark it failed. In an ambiguous bucket its remaining quantity counts
as a resting exit, and Square off reports its bucket `SKIPPED_AMBIGUOUS` with the unknown count
(amended 2026-11-08; a clear bucket is `INCOMPLETE_UNKNOWN`). A Phase 3 candidate is
to resolve "not found at the broker after resync"; that needs its own ADR on how long the broker
keeps order history.

### Recovery

On start the engine loads orders, fills, bucket flags, deployments and operations; recomputes
platform positions from fills; sets `PENDING_SUBMIT` to `UNKNOWN`; calls `adapter.resync()`, which
replays orders, fills and the latest account position per bucket, and applies them with dedup; and
resumes a running Square off. The broker position is held in memory only. Until a position report
arrives after a restart, it is unknown.

### Controls

- **Start:** strategy commands are accepted only for a deployment the operator started
  deliberately (`tpctl start --deployment ID`). Only one deployment can be `ACTIVE`. A strategy
  connecting for any other deployment gets `NOT_STARTED`.
- **Stop algo:** saves `STOPPED` (reason `OPERATOR_STOP`), notifies the strategy, rejects further
  strategy commands with `ALGO_STOPPED` and closes its connections. It cancels and closes nothing.
  It survives a restart, and a deliberate start is needed again.
- **Square off + stop:** a saved, resumable operation. It first stops the algo (reason
  `SQUARE_OFF`), and the deployment stays stopped afterwards.
  - It handles only buckets where the platform has a position, working orders, or an order
    with fills missing. Buckets with only manual trades never appear.
  - In a clear bucket it cancels the platform's working orders, waits for them to be final (late
    fills applied), then sends one MARKET `close` for the remaining platform position with key
    `sq:<op>:<bucket>`. The per-order cap does not apply to this close
    (amended 2026-11-07, owner: the cap is user-set; an explicit Square off overrides it).
  - In an ambiguous bucket it cancels only the platform's own working orders and sends no close.
    The bucket is reported `SKIPPED_AMBIGUOUS` with the number of orders cancelled.
  - A clear bucket with an `UNKNOWN` platform order is `INCOMPLETE_UNKNOWN`; an ambiguous one is
    `SKIPPED_AMBIGUOUS` with the unknown count (amended 2026-11-08).
  - **Every phase has a deadline:** the cancels share one and the close has its own (default: the
    dispatch deadline; a phase re-entered after a restart gets a fresh one). An unconfirmed cancel
    is never resent; its bucket becomes `INCOMPLETE_UNKNOWN`. The close does not wait for a
    reference price, and Square off never fails with `NO_REFERENCE_PRICE` (amended 2026-11-08,
    owner: closes are uncapped MARKET orders, so no price is needed). A late fill that over-closes
    after the close was sent is reported as `INCOMPLETE_RESIDUAL` and never corrected automatically.
    A final close is decided at once only when it is filled with all its fills received at platform
    position 0 (`CLOSED`); any other final close waits for fills until the close deadline. Then a
    close with fills missing (reported filled short of its quantity, or the broker's highest
    reported cumulative filled above the fills received) is `INCOMPLETE_UNKNOWN`
    (`CLOSE_FILLS_MISSING`) at any position; otherwise position 0 is `CLOSED` if the close filled
    some, else (rejected, expired or cancelled with nothing filled) `NOTHING_TO_DO`; otherwise a
    close rejected, expired or cancelled with nothing filled is `FAILED`, and a partial close or
    over-close leaves `INCOMPLETE_RESIDUAL` (amended 2026-11-08, owner). Another platform order
    with fills missing (reported filled short of its quantity, or final with the broker's highest
    reported cumulative filled above the fills received; amended 2026-11-09, owner) holds up
    the close within the cancel deadline and, after it, decides nothing until its fills land;
    at either deadline it is `INCOMPLETE_UNKNOWN` (`ORDER_FILLS_MISSING`).
  - The report gives each bucket's state, `algo_stopped` and `engine_flat`, never "account flat".
    It is `COMPLETE` only if every touched bucket is `CLOSED` or `NOTHING_TO_DO` (amended
    2026-11-08, owner: replaces "reached platform position 0 with no working or unknown platform
    orders", so an ambiguous bucket at position 0 is not complete). Otherwise it is `INCOMPLETE`,
    and Square off can be run again as a new operation. A request while one is running returns the
    running operation's report.

### Testing

- Engine tests drive `Engine` directly with `ManualClock`, `FakeBroker` and a temporary SQLite
  file: no sockets, sleeps or threads.
- Crash tests call a `FaultHook` at named points. In unit tests it throws `SimulatedCrash`; the
  engine is dropped without shutdown and rebuilt on the same file with the same fake broker. In the
  binary, `TP_FAULT=<point>` exits the process with code 86.
- The fake broker keeps its state in `--fake-state` (default `<runtime-dir>/fake-state.json`),
  written atomically (temporary file, fsync, rename, directory fsync) on every change and loaded at
  start, so it behaves like a broker that outlives an engine restart.

## Consequences

- Each order costs one `FULL` commit on the loop thread before it is sent.
- An order caught by a crash between commit and send stays `UNKNOWN` until a later release adds a
  resolution rule.
- Square off can end `INCOMPLETE`. Every step is bounded, so it never hangs, and the report says
  exactly what was left.
- Tests can reproduce every crash point and broker fault deterministically.
- Power-loss durability relies on SQLite's documented `FULL` guarantee. Phase 2 tests application
  crashes and process exits, not power loss.

## Owner decisions implemented here

All recorded in [docs/roadmap.md](../roadmap.md); no questions remain open.

- Square off also stops the algo, which stays stopped until a deliberate start (2026-10-22).
- Any broker/platform mismatch, including pre-existing holdings, makes a bucket ambiguous; it
  cannot be cleared in Phase 2 (2026-10-22).
- In an ambiguous bucket, full-position exits are rejected and explicit exits must fit within both
  the platform and the broker position (2026-10-22), counting the platform's other resting exits
  (2026-10-25). The full rule is in ADR-0005.
- In an ambiguous bucket, Square off cancels the platform's own working orders and sends no close
  (2026-10-25).

## Sources

- https://sqlite.org/pragma.html#pragma_synchronous
- https://sqlite.org/pragma.html#pragma_journal_mode
- https://sqlite.org/pragma.html#pragma_foreign_keys
- https://sqlite.org/wal.html
- https://sqlite.org/compile.html
- https://sqlite.org/download.html
