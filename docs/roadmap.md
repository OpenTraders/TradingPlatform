# Release Roadmap

Decision date: 22 October 2026. This file supersedes the release sequencing in `trading-platform-v1-architecture_FINAL.md` §19 and `context.md` "First implementation milestone". The architecture spec remains the long-term target; the "V1" it describes is now a later destination reached through smaller releases. Each next release is chosen along the way, not fixed in advance.

Where this file and the spec disagree **for the first release**, this file wins. Spec behavior not listed here is deferred, not rejected.

## First launch-ready release — Zerodha only (free beta)

### In scope

| # | Feature | Notes |
| --- | --- | --- |
| 1 | Market data from Zerodha | Kite WebSocket ticks, quote polling, historical candles; normalized into one SDK format. Missing values stay missing; no candle synthesis |
| 2 | Order placement on Zerodha | Place / modify / cancel via Kite Connect. Every order carries a platform `tag` and a persistent request key |
| 3 | Common bus | One SDK stream for ticks, order updates, fills and positions. Reconciliation, slippage handling, retries and repricing are **user-code responsibility** |
| 4 | Three buttons | **Deploy**, **Stop algo**, **Square off** (details below) |
| 5 | VPS setup from desktop | User supplies an existing Ubuntu VPS (IP + SSH login); the desktop installs and configures everything (SSH key + host fingerprint, OS users, engine package, systemd, firewall) and shows the outbound IP for Zerodha static-IP registration. Creating the VPS via a cloud provider is out of scope |
| 6 | Documentation | SDK reference, setup (VPS, static IP, Kite app), daily login, risk/responsibility disclosures |
| 7 | Platform login | Free, but desktop and engine require a valid account login with our service; no anonymous use |

### Fixed decisions

| Area | Decision |
| --- | --- |
| Broker | Zerodha (Kite Connect) only; broker supplies both data and execution |
| Topology | Electron + React + TypeScript desktop → SSH → user's Linux VPS (static IP) |
| Engine | C++ engine on the VPS, Python strategy worker, as in spec §2 |
| Square off scope | Only platform-placed orders/positions: cancel our open orders, close net quantity from our recorded fills. Manual trades are untouched. If a manual trade in the same instrument/product makes our quantity ambiguous, cancel our own open orders there but send no close, and report the bucket rather than guess (spec §8.3 example) |
| Square off + stop | Square off also stops the algo; it stays stopped until a deliberate Deploy/Start. Every step has a time limit: an unconfirmed cancel or an order with an unknown outcome ends the run as incomplete (reported, never retried or corrected automatically), and square off can be run again. Closes are uncapped MARKET orders, so there is no wait for a price (amended 2026-11-08, owner). A second request while one is running shows the running one |
| Ambiguous buckets | Any mismatch between broker and platform position in an instrument/product (including pre-existing manual holdings) marks the bucket ambiguous. Full-position close is rejected and square off sends no close there (it only cancels the platform's own open orders). An explicit-quantity close/stoploss/target, new or modified, is allowed only if the broker's actual position is on the same side as the platform's and the quantity plus the platform's other resting exits in that bucket is no larger than both the platform's position and the broker's position, so the account can never flip. No way to clear ambiguity in the first engine milestone |
| Stop algo | Stops the Python worker. Does not cancel or close anything implicitly |
| Deploy | Package strategy, transfer over SSH, start worker. Refuse while a previous deployment is still running |
| Licensing | Free beta. Login required to use desktop and to deploy/start. No paid subscription, no expiry-driven trading stop yet |

### Absolutely required (beyond the five features)

- **Daily Kite login flow.** Kite access tokens expire daily and need interactive login; the desktop must make this a guided daily step.
- **Static IP / API registration guidance.** Verify current Zerodha/SEBI rules for API order placement before launch and document setup.
- **Secret handling.** Kite API secret and access token stored only on the VPS engine side; never in desktop settings, logs or strategy code.
- **Order identity.** Platform `tag` on every order plus a small durable local log (SQLite) of orders we placed and fills received. Required for Square off scope and to avoid duplicate orders on retry/timeout.
- **Lost-reply handling.** A timed-out order request is "unknown", not "failed"; the SDK must not silently resend with a new key.
- **Logs and status view.** Structured engine events visible in the desktop; enough to diagnose what happened.
- **Minimal process management.** Engine keeps running if the desktop disconnects. Worker crash policy below.
- **Per-order sanity cap.** User-configured max quantity and max value per order, set at deploy; the engine rejects orders above it.

### Resolved release decisions (22 October 2026)

| Question | Decision |
| --- | --- |
| Login service unreachable while an algo runs | Keep trading. Login is checked at app start and at deploy/start only, never mid-session |
| Worker crash | Auto-restart up to 3 times; reset the count after a configurable stable period; then stay stopped and show the error. No automatic Square off; positions/orders left as they are |
| Order sanity cap | Yes, user-configured max quantity and value per order, enforced by the engine |
| Market data transport | Ticks stream over the same Unix socket + Protobuf channel as commands. Shared memory (spec §2.2) is deferred to a later release |
| Signal purpose tags | Every order signal carries one purpose: `order` (entry), `close` (exit), `stoploss`, `target` (take profit). Maps to spec `ENTRY`/`EXIT`/`STOP_LOSS`/`TAKE_PROFIT`. Shown in logs, dashboard and on the bus. Light engine check: `close`/`stoploss`/`target` are rejected if they would increase or flip the platform's own position in that instrument/product. `order` is not restricted beyond the order cap. Purpose is stored with the order in the journal, not in the Kite order `tag` (the tag is correlation evidence only, ADR-0005) |
| Full-position quantity | `close`, `stoploss` and `target` may omit quantity to mean the platform's own full net position in that instrument/product (never the whole account). Quantity and side are resolved from the platform's recorded fills when the order is placed and stay fixed afterwards; the engine does not resize resting orders when the position changes. Rejected if the platform holds nothing there. If the platform's quantity is ambiguous because of manual trades in the same instrument/product, reject instead of guessing |

### Engineering rules

- PR size: every PR ≤ 500 changed lines (hard cap, the local `pr-size` job fails), ideally ≤ 300 (the job warns; see ADR-0008). Lockfiles, generated code, *.d.ts, vendored code, test fixtures and pure config boilerplate are excluded (list in `.github/pr-size-exclude.txt`). Planners must split each phase's work into PR-sized tasks.
- User manual: every user-visible behaviour (order rules, purpose tags, full-position, cap, request keys/unknown outcomes, ambiguity, square off, stop, crash/restart behaviour, setup) is documented in `docs/user-manual/`, updated in the same PR that changes the behaviour.

### Deferred to later releases

Groww; separate control agent and full operator-mode set (pause modes, shutdown review, Stop everything); engine-side reconciliation and ownership-conflict gates; protection-cancellation latch; risk engine and daily-loss shutdown; shared-memory market-data transport; persistent historical jobs/cache; backfill; tick-buffer overflow semantics; paid licensing and expiry policy; alerts (email/Telegram); backups; signed release/upgrade path; read-only recovery utility.

## Later releases

To be decided one at a time after the first release. Candidates: alerts, Groww, risk limits, engine reconciliation, pause modes, history jobs, paid licensing.
