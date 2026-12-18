# Coding Agent Context — Trading Platform V1

Baseline: 11 October 2026. Companion specification: **[trading-platform-v1-architecture_FINAL.md](trading-platform-v1-architecture_FINAL.md), version 0.4**.

> **Release scoping update (22 October 2026):** the first launch-ready release is a smaller Zerodha-only free beta defined in [docs/roadmap.md](docs/roadmap.md). For that release, roadmap.md overrides this document's milestone and scope; the full "V1" here is the long-term target reached through smaller releases.

## Start here

You are implementing a desktop-managed, customer-hosted algorithmic trading platform. Read this file first, then the companion specification. This file is the compact implementation brief; the specification contains the full agreed behavior. Keep both files in the repository root. `FINAL` means the current agreed architecture baseline, not production certification or an immutable design.

The architecture discussion is complete enough to start building. Do not reopen settled choices or ask the founder to approve each internal function. Make reversible engineering decisions, record rationale and tests, and proceed in small complete milestones. Ask one focused question only when missing information materially changes a product policy or an irreversible action. Explicit subsequent user decisions supersede these documents; update both when behavior changes. If the two documents disagree, follow the full specification and record the discrepancy rather than quietly inventing a compromise.

**Current implementation status:** these documents define requirements; this conversation has not implemented or validated the application. Inspect the actual repository before assuming it is empty or complete. Preserve existing work and follow applicable repository instructions. Do not claim broker compliance, live readiness, measured latency or tests that have not been established.

**First task:** implement the fake-broker vertical slice described below. Do not start by implementing every Electron screen, both brokers, all history features or a production licensing service. No real credentials or live order submission are needed for this milestone.

## Product and fixed scope

The founder's original pain was switching from TrueData to Groww: different symbols, data shapes and streaming code forced substantial infrastructure work. The product lets individual Indian traders, including those using coding agents with little coding knowledge, focus on Python strategy logic. Portability applies only where provider capabilities and data semantics match; identical SDK calls do not guarantee identical feeds or execution results.

| Area | Selected V1 decision |
| --- | --- |
| Desktop | Electron + React + TypeScript; macOS, Windows, Linux |
| Execution | Linux x86-64; customer VPS or customer Linux machine with configured static outbound IP |
| Supported host baseline | Select and pin one Ubuntu LTS, Python version and measured resource profile during engineering |
| Native components | C++ engine, built-in C++ broker adapters, separate C++ control agent and CLI |
| User strategies | Python; multiple saved projects/strategies, one live strategy per deployment |
| Assets | Indian equity cash, equity futures, options; intraday and overnight |
| Providers | Groww and Zerodha; selected broker supplies both market data and execution in V1 |
| ML | CPU inference and packaged model assets; external training; no GPU |
| Strategy execution style | Pull snapshots/ticks through SDK; tick-driven and broker-candle decisions |
| Persistent state | SQLite journal and engine records; current views in RAM |
| IPC | Unix-domain socket + Protobuf for commands/trading snapshots; read-only shared memory for market data |
| Packaging | Versioned app-managed Linux package with private engine and isolated Python worker environment |
| Builds | Customer machine using a supported Linux container/VM image; no company compilation servers |
| Cloud | Small company licensing service required; no company strategy hosting or order routing |
| Commercial/alerts | Recurring subscription; email/Telegram; optional paid third-party heartbeat |

Do not implement C++ user strategies, GPU support, a backtesting product, independent live data-provider selection, arbitrary adapter plugins or custom historical-dataset ingestion for V1. History comes from the selected broker. NautilusTrader inspired component boundaries only; do not copy its implementation or introduce it as a dependency without a separate decision.

## Component boundaries

- **Desktop:** project generation, local builds, release selection, SSH transfer, operational UI, dashboards and backups. It is not the live source of truth and may disconnect without stopping VPS execution.
- **Control agent:** persistent operator modes/operations, lifecycle, deployment fencing and worker retry policy. It stays reachable after Stop everything stops the engine. Use a narrow privileged helper for setup, not arbitrary shell execution.
- **Engine:** broker credentials, adapters, data, order lifecycle, reconciliation, aggregate ownership, risk, persistent workflows, licensing gates and structured telemetry.
- **Strategy worker:** user Python, indicators/inference, explicit SDK calls and explicitly saved user state. No engine database writes or access to our broker-secret store.
- **Adapters:** provider authentication, networking, instruments, capabilities and typed translations. They never mutate authoritative state directly or fabricate provider features.

Use one authoritative C++ state writer for orders/fills/positions/risk revisions. Network and persistence workers report results to it; Python and long I/O never block it. Durable admission must complete before normal broker dispatch. Bounded queues and reserved execution/control capacity are mandatory. SQLite settings, transaction boundaries and shared-memory synchronization require explicit engineering designs and failure tests.

The broker is authoritative for accepted orders, executed fills and account positions. The engine is authoritative for its own recorded intent, ownership evidence and workflow state. Reconcile disagreements instead of overwriting either blindly. Logs are not the trading database.

## Critical order and ownership invariants

1. Separate operation (`SUBMIT`, `MODIFY`, `CANCEL`) from purpose (`ENTRY`, `EXIT`, `STOP_LOSS`, `TAKE_PROFIT`). Purpose labels do not bypass safety gates.
2. Persistent request keys identify actions, not transport attempts. Identical key/parameters returns the existing action; changed parameters with the same key is an error. Lost acknowledgment means uncertainty, not permission for a fresh order. Store engine/broker order IDs and deduplicated fill identities.
3. Acknowledgment is not a fill. Track working/partial/filled/rejected/cancelled/expired and unknown outcomes; pending cancel/modify state is separate. Cancellation is not complete until confirmed and late fills reconciled.
4. Polling and streaming merge using evidence, not last-response-wins. Reconcile periodically at a configurable bounded rate and immediately after reconnect/restart. New ordinary commands during broker unavailability or required reconciliation are rejected, never replayed later silently.
5. Known broker-rate exhaustion returns `RATE_LIMITED`; local admission saturation returns `BUSY` before acceptance. Unknown send results remain unknown. A persistent, explicitly authorized Square Off workflow may wait across rate windows; ordinary signals do not.
6. **Aggregate positions only.** Key by broker/account, canonical instrument/contract/exchange/segment and product. No virtual entry ledger, entry-specific exit IDs, allocation settlement or entry-level P&L.
7. Maintain separate **engine-owned aggregate** (confirmed engine fills plus evidenced adjustments) and **broker-account aggregate**. Preserve ownership across restarts, overnight carry and strategy releases. Do not reset it with user state or claim all API trades are ours. Tags/reference IDs aid recovery but are not sufficient proof alone.
8. `exit(instrument, product, quantity=None, request_key=...)` closes verified engine exposure; omitted quantity means eligible remaining aggregate. Recheck ownership, actual broker exposure, pending exit reservations and late fills before dispatch. Never blindly reverse or adopt external quantities.
9. Full close resolves engine working entries and conflicting engine protection first. Partial close resolves conflicting protection; user strategy replaces protection for the remainder. Do not invent stop prices or automatically resize it. Ordinary exits do not impose a blanket entry block, but reservations and independent gates still apply.
10. **Square Off touches only verified engine-owned positions/orders.** A watched/subscribed symbol is not owned. Include carried overnight engine exposure. This applies to manual Square Off, daily-loss shutdown and crash-exhaustion shutdown. External orders remain untouched.
11. Mixed external activity may destroy clear attribution. Example: engine buys 100, external sell 40 leaves broker +60; do not sell 100, guess ownership from the net, or pretend clamping resolves it. Skip ambiguous buckets, report Square Off incomplete, alert and block new entries for that account/instrument/product. Unaffected verified buckets can continue. Reconciliation evidence, not acknowledgment alone, clears ownership.
12. Unexplained external changes to engine order quantity/price trigger conflict and reconciliation; never overwrite the change automatically. Compare with our own pending modification intents before classifying it as external.
13. Unexpected cancellation of an engine stop-loss creates a persistent **protection acknowledgment latch**: urgent notification, affected new entries blocked, no automatic recreation. Otherwise-valid exits remain allowed without acknowledgment. Only the user can acknowledge restored protection or intentional acceptance of missing protection; Python cannot. Restoring protection alone does not clear the latch; acknowledgment clears no other fault. Expected cancellation inside our exit workflow is distinct.
14. Zero exposure can display Closed without final price/cost evidence. P&L remains provisional/unavailable where evidence is missing; Square Off remains incomplete if ownership or reopening orders are unresolved. Engine flat does not mean account flat.

Broker mapping references and exact ownership rules are in architecture §§6–10. Verify official APIs before implementing real adapters, including order-history retention and ambiguous submission recovery. No universal manual/API flag or exactly-once broker guarantee is assumed.

## Data and SDK requirements

- Normalize structure, identifiers, timestamps and documented units while preserving broker values/precision. Missing values are not zero. Cumulative volume is not interval volume. No silent candle resampling, synthesis or semantic substitution.
- Core serves broker candles. An optional strategy-invoked tick-to-candle helper is separate, with documented rules.
- One common bounded, user-sized retained tick buffer across instruments. Reads do not consume records; live arrival evicts oldest. Separate latest-value store retains each instrument's latest data.
- SDK provides `latest_tick`, coherent `latest_ticks`, cursor-based `read_ticks`, optional filtered `wait_for_update`, and both sync/async interfaces with equivalent semantics. Coherence is an engine publication view, not equal market event times; return source/receipt times per instrument and snapshot revision/time.
- Slow-reader overflow auto-advances to oldest retained tick and reports skipped local range/count. Engine restart creates an empty new generation; SDK reattaches/resets and reports it, without pretending cross-generation loss count is known. No lost wakeups, torn reads or reuse of obsolete mappings.
- Shared memory is read-only to Python through SDK functions, versioned, bounded and free of raw process pointers/secrets. A native reader may be required. Prove publication/reclamation correctness; do not assume a sequence counter makes ordinary C++ data races legal.
- Subscription capacity is broker entitlement plus measured host budget. Reject excessive batches, preserve existing subscriptions/buffer sizes, log and notify. Repeated consumers share subscriptions; reclaim worker handles without leaking counts. Partial provider acceptance needs rollback/uncertainty handling.
- Reconnect refreshes broker execution/account state immediately. Matching-format/meaning backfill runs where provider/plan supports it. Trading can resume after readiness gates while backfill continues; strategy judges data sufficiency. Backfill uses only spare live-buffer capacity, preserves sequence order/provenance and never replaces newer latest values.
- Historical jobs are persistent/idempotent by request key, read incrementally in multiple representations, use separate bounded RAM and disk cache, and expose gaps/current availability. Pin active chunks; capacity exhaustion pauses history instead of stealing execution resources. Worker exit releases pins; no hang timeout. Cache eviction may remove old unpinned history; logs are different.
- History continues through worker restart/Stop strategy, with separate pause/resume/cancel controls. Explicit paused/cancelled jobs and Stop everything override restart resumption.

Strategy stale-signal handling remains user logic. Separately, unavailable/unreliable mandatory risk P&L blocks new entries and alerts while permitted exits/reconciliation continue.

## Modes, failures and licensing

Keep desired operator mode, process health, blockers, operation progress and acknowledgments separate. Never implement Resume as clearing every flag. Persist modes across reconnect and reboot.

| Mode/condition | Required behavior |
| --- | --- |
| Pause new entries | Block ENTRY; cancel engine unfilled entries; valid exits/protection/reconciliation continue |
| Pause all trading commands | No automatic place/modify/cancel, even risk actions; explicit Square Off transition permits only that workflow |
| Stop strategy | Stop Python, cancel engine unfilled entries; engine monitoring/protection/history continue |
| Shutdown review | Hold new strategy commands, engine protection/reconciliation remain active; save truthful report with top warning; disconnect leaves review active |
| Stop everything | Explicit Stop anyway allowed with exposure; save reviewed/final observations, stop worker/engine/history/feeds; keep agent; no implicit flatten/cancel or reboot restart |
| Square Off and stop | Engine-only workflow, reconcile every unknown action, remain strategy-stopped; incomplete if ambiguous/residual |
| Python crash | Up to three restart attempts, reset budget after configurable stable survival; then attempt scoped Square Off only if gates permit and remain stopped |
| Slow/hung Python | No automatic execution timeout/hang square-off; user responsibility |
| Agent crash | Healthy engine/worker continue; systemd restarts agent; verify ownership before lifecycle actions |
| Uncertain process ownership | Block duplicate launch/redeploy/ambiguous targeted controls; no automatic kill |
| Ordinary VPS reboot | Mode-aware engine recovery; manual strategy Resume; existing authorized Square Off may recover under its gates |
| Daily loss | Latch breach and attempt permitted scoped Square Off; explicit same-day increase override, preserve P&L/audit |
| Mandatory storage failure | Block new exposure; limited verified reducing actions/engine entry cancellations; protective cancellation only inside explicit exit/Square Off; no blind retry |

No guaranteed square-off is possible through broker outages, closed markets, ambiguity or unavailable authorization. Protection-cancellation entry latch does not prohibit otherwise-valid exits, but licensing/operator/ownership gates still apply.

**Preserve the accepted licensing policy:** startup/daily signed authorization, renewal reminders starting 48 hours before expiry. Failed check may use an existing still-valid trading-day authorization, never beyond expiry. At an unresolved session end the app must obtain server-signed permission; it cannot mint permission offline. Confirmed expiry stops **all automated trading actions, including exits/cancels/Square Off**, even with overnight exposure; monitoring/alerts may remain. Do not silently add an emergency grace period. Exact overnight/holiday/time boundaries and clock defense are launch gates. Mock licensing only in clearly isolated simulation; no production bypass switch.

## Deployment, desktop and security

- Build immutable releases from code/config/dependency lock/model hashes. Generated strategy folders include `strategies/`, `common/`, `models/`, documentation, validation scenarios, manifest and lockfile. No private engine source or live secrets shipped with the strategy SDK.
- Simulated strategy validation can be explicitly bypassed with audit and Unvalidated label. Operational gates—identity, signatures, capability, state, licensing, resources—cannot.
- Redeploy/switch/engine maintenance requires stopped strategy, verified flat engine ownership, no engine working/unknown outcomes and resolved interference. Ask user to close first; never implicitly flatten. Stage/checksum the new release before activation; do not delete the old executable first.
- Keep engine alive during worker updates. Migrate copied explicitly saved user state or request deliberate reset. Failed pre-trading activation may roll back and leave stopped; after trading, never restore an old trading database and lose fills.
- Same-account credential renewal may retain exposure; different account is a switch. Validate read-only on execution host; no automatic test trade. Store secrets only in engine host boundary, not desktop settings/logs/backups. Authentication does not prove all capabilities; missing required permission blocks, genuinely unverified trading requires separate acknowledgment.
- SSH keys, verified host fingerprint, tunnels and a narrow Electron bridge; no public control API or arbitrary renderer shell. Reconnect queries durable operation IDs rather than replaying commands.
- systemd provides service/resource mechanics; agent owns trading retry policy. Prevent a second copy of the same deployment. No claim of excluding unrelated applications on the account.
- App/CLI share controls, including user acknowledgment, stop reports and operation status. CLI deployment/config editing is out of V1.
- UI starts with a fresh snapshot on reconnect then missed durable history; avoid replaying stale market data/duplicate alerts. Bounded/coalesced UI telemetry cannot stall the engine. Desktop update requires confirmation and no pending/unknown operation; never implicitly upgrades engine.
- Sign engine/releases and validate protocol ranges. Adapter code ships with engine; incompatible API blocks unsafe actions. A signed read-only recovery utility may reconcile for flatness/upgrade but cannot trade or waive uncertainty.
- Separate worker/engine OS accounts and reserve resources. Host-owner reverse engineering cannot be prevented; stripped/obfuscated native code raises effort only. No deceptive secrecy guarantee.
- Preserve old logs; user chooses optional categories. Warn before disk exhaustion, offer verified desktop download, explicit deletion of eligible inactive logs only. Mandatory audit cannot be disabled; optional logging may pause. Historical cache eviction is separately allowed.
- Encrypted desktop backups exclude SSH/broker secrets; OS credential store holds key, no separate recovery key in V1. Restore requires reconciliation/user review/manual Resume; missing ownership history remains a blocker.

## Suggested repository organization (engineering proposal)

| Path | Purpose |
| --- | --- |
| `context.md`, `trading-platform-v1-architecture_FINAL.md` | Requirements baseline |
| `docs/decisions/` | Short engineering decisions and evidence |
| `docs/progress.md` | Implemented/pending status, reproducible commands, next task |
| `schemas/` | Protobuf and versioned domain/wire contracts |
| `native/domain/` | Typed IDs, instruments, exact quantities/prices, pure invariants |
| `native/engine/` | State owner, journal, reconciliation, ownership, risk, workflows |
| `native/adapters/fake/` | Deterministic broker and failure injection |
| `native/adapters/zerodha/`, `native/adapters/groww/` | Real integration milestones, not mandatory empty scaffolding now |
| `native/agent/`, `native/cli/` | Independent operational lifecycle/controls |
| `sdk/python/` | User-facing sync/async SDK and native reader integration |
| `apps/desktop/` | Electron main/bridge and React UI |
| `examples/` | Minimal strategies, restart-safe state examples, generated boilerplate |
| `tests/` | Domain, crash-boundary, protocol, simulation and integration evidence |
| `packaging/` | Pinned Linux builds, systemd units, signed release manifests |

Adapt layout to an existing repository; do not create meaningless stubs for every eventual module. Pin dependencies after checking current primary documentation and compatibility. Use exact numeric representations for prices/quantities/money; decide encoding/rounding explicitly, not binary floating-point equality for accounting. Document versioned database migrations and wire compatibility.

## First implementation milestone — fake-broker vertical slice

Deliver one runnable Linux demonstration:

1. Define IDs, canonical instrument/product, exact values, order events, aggregate ownership, modes and command results. Write a short durability/state-transition design.
2. Build C++ authoritative state loop and SQLite durable admission/recovery. Implement keyed submit/cancel/aggregate exit with reservations and unknown outcomes.
3. Implement deterministic fake broker with partial fills, lost acknowledgments, delayed/stale updates, manual/external fills, order modification/cancellation and controllable time. No network live trading.
4. Expose socket/Protobuf commands and coherent trading snapshots to a Python SDK. An example strategy reads simulated market data, submits one keyed entry and exits the aggregate. Begin with a clearly labeled temporary test market-data path if necessary; implement the agreed shared-memory path as the next verified milestone, never silently change the production architecture.
5. Provide a minimal CLI/control harness so Stop strategy, Square Off and status remain independent of Python. Persist relevant faults/operations. Full SSH, systemd installation and Electron UI can follow.
6. Demonstrate restart recovery and report known/unknown/blocked states truthfully. Include deterministic tests and exact build/run commands without broker credentials.

Minimum milestone acceptance:

- Same request key cannot duplicate an action after timeout/restart; changed parameters reject.
- No normal broker dispatch before durable intent; a crash at send/ack boundary preserves uncertainty.
- Duplicate/stale updates do not duplicate fills or regress verified exposure.
- Partial fill during cancellation does not cause over-close or reversal.
- Engine-owned aggregate survives restart; unrelated manual symbols/orders are untouched.
- Engine +100/manual −40 example blocks ambiguous closure/new entry for that bucket and reports incomplete; another clear bucket can close.
- Unexpected stop-loss cancellation permits valid exit but blocks entries until **user** acknowledgment; Python cannot clear it, and acknowledgment cannot clear ownership faults.
- Engine-only Square Off does not claim account flatness or complete while engine outcomes are unresolved.
- Explicit stops survive restart; worker crash policy does not restart an intentionally stopped worker. No hang watchdog is added.
- Missing risk P&L blocks entries without fabricating valuation; mode/license gates still apply to exits.

Test at boundaries where mistakes can duplicate orders, corrupt accounting or bypass modes. Do not write tests merely mirroring getters or claim production proof from a fake broker. Run relevant compile/tests; report failures and untested platforms explicitly.

## Subsequent milestones and release gates

After the first slice: verified shared-memory generations/coherent reads/overflow/wakeup → real host supervision and minimal Electron controls → one broker integration → deployment/recovery/security → second broker portability → history breadth, licensing service, alerts and measured hardening. The architecture's stage table is a dependency guide; a minimal dashboard can be added once state/control contracts stabilize. All mandatory controls must exist before any live release regardless of milestone order.

Before live adapters: verify current official broker/exchange terms, static-IP/auth/session rules, permitted order types, rate/subscription limits, historical semantics and ownership recovery. This specification is not legal approval. Customer credentials, paid provisioning and live orders require specific authorization; do not perform them just to test the architecture.

Before production: prove overnight holdings/expiry/corporate-action or product-conversion handling for supported products; finalize license session/clock boundaries; test signatures, secret isolation, disk failure, restore, real reconnect/cancel races and user reports. Unsupported lifecycle transitions must block safely and be disclosed, not guessed.

## How to work and hand off

At each milestone, update `docs/progress.md` with what is implemented, exact commands/results, remaining limitations and the next concrete task. Record significant engineering decisions in short ADRs; keep product requirements out of incidental implementation choices. Distinguish implemented, simulated, mocked, proposed and verified. Keep diffs reviewable, avoid unrelated changes, and do not claim “fastest” or “production-ready” without evidence.

When context runs short, leave a concise handoff containing branch/commit if present, changed paths, known failing checks and next command. Do not repeatedly re-question the founder about already agreed behavior. Start by inspecting the repository and completing the first runnable milestone.
