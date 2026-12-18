# Trading Platform — V1 Architecture Specification

Version: 0.4 • Decision baseline: 11 October 2026, 10:43 IST • Status: agreed V1 architecture, ready for staged implementation; not an implemented or production-validated system.

This specification consolidates the conversation’s final decisions. Later explicit choices override earlier ones. **Agreed** requirements are product commitments. **Proposed** details are implementation recommendations, not additional user approvals. **Open** items need resolution or evidence before the affected feature is shipped. API names and folder names below are illustrative contracts.

Revision 0.4 updates requirements in place: aggregate positions replace entry-specific virtual allocations; engine-owned fill accounting scopes all exits and Square Off; external-order changes and ownership ambiguity have explicit per-instrument/product gates; unexpected protective cancellation requires user acknowledgment before new entries resume. It also resolves tick-overflow behavior, unavailable P&L policy and storage-failure cancellation rules. Section 18 lists remaining engineering and launch gates; section 19 defines the first build milestone. Read `context.md` alongside this specification for coding-agent instructions. No application code is delivered by this document.

> **Release scoping update (22 October 2026):** the first launch-ready release is a smaller Zerodha-only free beta defined in [docs/roadmap.md](docs/roadmap.md). For that release, roadmap.md overrides this document's milestone and scope; the full "V1" here is the long-term target reached through smaller releases.

## 1. Product objective and scope

Enable individual Indian traders, including people using coding agents with limited programming knowledge, to write strategy logic against a stable SDK while the application manages provider integration, execution state, deployment, and operations. The originating problem was moving from TrueData to Groww: different symbols, data formats, connection code, and streaming infrastructure required strategy-adjacent rewrites.

The promise is **portable strategy interfaces across compatible broker capabilities**, not identical market data, identical execution results, or universal support for every broker feature. Existing broker-specific strategies need a one-time migration to the SDK.

| Area | Agreed V1 scope |
| --- | --- |
| Customers | Individual traders writing their own strategies, often assisted by coding agents |
| Instruments | Indian equity cash, equity futures, and options; supported products validated per adapter |
| Desktop | Electron, React and TypeScript on macOS, Windows and Linux; one desktop instance per OS user |
| Execution | Linux x86-64 on customer VPS or supported customer machine; one tested Ubuntu LTS baseline to select |
| Network | Customer execution host with configured static public outbound IP; actual broker/exchange requirements remain a launch verification item |
| Initial brokers | Groww and Zerodha, using customer API accounts; credentials validated from execution host; integrations and terms not yet validated end to end |
| Market data | Selected broker supplies execution and data; separate internal interfaces preserve future independent data-provider support |
| Strategies | Python first; multiple saved strategies, one live strategy per deployment |
| Decisions | Tick-driven and candle-driven logic; strategy pulls state rather than receiving mandatory continuous callbacks |
| ML | Pretrained CPU inference; training outside the product; no GPU support initially |
| Historical data | Broker-provided history through persistent background jobs, bounded historical RAM and disk cache, matching-format recovery; custom historical dataset ingestion deferred |
| Engine stack | C++ engine and built-in broker adapters; single authoritative state writer; SQLite durable records |
| VPS operations | Separate C++ control agent and CLI; systemd service/resource management; restricted administrative helper |
| SDK transport | Read-only shared market-data memory; Unix-domain socket with Protobuf for commands and trading snapshots; sync and async Python APIs |
| Backtesting | External; a simulated SDK supports validation, not a full backtesting product |
| Packaging | Versioned app-managed deployment package; not a single combined executable |
| Proprietary code | Original engine implementation; architecture inspiration from NautilusTrader, no decision to reuse its source |
| Hosting | Customer strategy and trading execution stay on customer infrastructure; local builds; a small company licensing service is required |
| Business | Recurring subscription; email/Telegram alerts; optional paid third-party heartbeat monitoring |

No performance claim such as “fastest” is established. Define and measure actual latency, throughput, memory, and recovery targets before advertising them. The founder is building with coding agents, with no fixed deadline; correctness and a narrow first complete workflow take priority over broad feature coverage.

## 2. Architecture and process boundaries

Use clear modules without turning every module into a separate service. The three principal customer-side processes are the **control agent/supervisor**, **trading engine**, and **strategy worker**. The desktop is a separate application. The licensing service is the only required company-operated runtime service in this design.

```mermaid
flowchart TD
    D[Electron desktop] -->|SSH tunnel| C[C++ control agent]
    T[C++ operational CLI] --> C
    C -->|Lifecycle and controls| E[Trading engine]
    C -->|Launch and resource limits| W[Python strategy worker]
    W -->|Unix socket and Protobuf| E
    E -->|Publishes| M[Shared market-data memory]
    M -->|Read-only SDK reads| W
    E -->|Durable records| S[SQLite state store]
    E -->|Historical jobs| H[Historical RAM pool and disk cache]
    E -->|Adapters| B[Selected broker]
    E -->|Signed authorization| L[Licensing service]
    C --> A[Alerts and optional heartbeat]
    E --> A
```

| Component | Owns | Must not own |
| --- | --- | --- |
| Desktop | Projects, settings, build orchestration, deployment UI, dashboards, backups | Authoritative live order state or a requirement to stay connected |
| Control agent/supervisor | Idempotent operations, durable operator modes/reports, process lifecycle, release activation, resource limits, CLI endpoint | Strategy decisions or fabricated completion of broker actions |
| Trading engine | Broker credentials, order processing, durable state, reconciliation, risk enforcement, aggregate engine-ownership ledger | Arbitrary strategy computation or ML training |
| Provider adapters | Authentication, network clients, instrument mapping, supported capabilities, translation of provider messages | Arbitrary mutation of shared state or silent semantic substitutions |
| Instrument registry | Canonical instrument identity and provider mapping, lot/tick sizes, supported products | Guessing ambiguous contracts |
| Data engine | Requests/subscriptions, normalized source data, shared-memory publication, historical jobs/cache, freshness/gap metadata, supported backfill | Built-in mandatory candle generation or silently manufactured values |
| Execution/reconciliation modules | Request deduplication, order/fill lifecycle, engine-fill attribution, exit workflows, polling and stream merging | Strategy repricing policies or routine strategy order deadlines |
| Risk controller | Mandatory checks, daily loss policy, permissions to submit commands | Profitability assessment or an assumption that an EXIT label reduces broker exposure |
| Strategy worker | Python logic, indicators, inference, explicit SDK requests and saved user state | Broker secrets, engine database writes, privileged dependency installation |
| Persistence | Durable command journal, events, fills, aggregate ownership, workflow state, audit history | Treating optional application logs as the recovery database |
| Telemetry | Structured dashboard state, diagnostics, audit views, notifications | Inferring authoritative positions by parsing free-text logs |
| Licensing service | Subscription records and signed, bounded authorizations | Strategy hosting, broker credentials, compilation, or ordinary order routing |

**Agreed:** a C++ engine with one authoritative processing loop for changes to orders, fills, positions, risk state, and publication revisions. Network reception, disk operations, historical retrieval, and Python computation run separately. This does not mean the whole engine is single-threaded. Incoming event order alone cannot establish market truth; reconciliation rules still reject stale or inconsistent updates.

Persistence workers return completion messages to the state owner; they do not independently mutate authoritative trading state. The processing loop must not block on Python work or long I/O. Dependent order dispatch waits for the required durable record without freezing unrelated event processing. Exact scheduling and transaction boundaries remain implementation work.

The private engine language, database, SDK transport, and socket serialization are now selected. Electron with React/TypeScript is selected for the desktop; C++ is also selected for adapters, the control agent and CLI. The C++ language standard/toolchain, IPC libraries, native dependency versions and exact supported OS/Python baseline remain open. Modern ownership patterns, sanitizers, failure-injection tests, and bounded work are recommended. Separate processes do not establish a complete sandbox or hard real-time guarantees.

### 2.1 Selected persistence design

SQLite on the execution host stores durable requests, lifecycle/audit events, fills, aggregate ownership balances, reconciliation/workflow records, configuration, saved strategy state, and persistent historical-job metadata. It requires no customer-managed standalone database service. Proposed configuration: WAL mode with appropriately durable commits for critical transactions. Exact settings, checkpoint scheduling, backup integration, and failure behavior must be verified on the supported filesystem; never assume a completed buffered write is durable.

The engine maintains fast current-state views in RAM; the worker does not query SQLite per tick. A dedicated ordered persistence path serves the state owner. Keep high-volume optional logs, model files, historical chunks, and the live tick buffer separate from critical trading transactions. User state writes and historical metadata must not starve the order journal. Whether lower-priority records use separate SQLite files is an implementation decision.

The command journal must distinguish pre-dispatch intent, possible send, and confirmed broker results. A crash between durable intent and broker acknowledgment produces uncertainty that reconciliation resolves. SQLite selection does not provide exactly-once broker execution, solve disk failure, or make arbitrary database-file copies consistent backups.

### 2.2 Hybrid SDK transport

| Path | Agreed transport and access |
| --- | --- |
| Latest market values and retained tick reads | Engine-published shared memory, read-only to the strategy worker, accessed through SDK methods |
| Order/position/account snapshots | Coherent engine-produced responses over a local Unix-domain socket |
| Order commands, subscriptions, state writes and operational requests | Socket request/response with Protobuf |
| Historical retrieval | Engine-owned background jobs with a separate bounded historical memory pool and disk backing; control/status through the SDK |
| Durable recovery | SQLite plus verified persistent chunk files where applicable |

Protobuf uses one schema to generate matching C++ and Python types. Require explicit missing-field representation, IDs, protocol compatibility checks, message bounds and exact decimal encoding. The shared-memory data layout is separately versioned; it is not a dumped C++ object graph or a Protobuf message mutated in place. Do not expose process-local pointers, credentials, or writable trading records.

The SDK validates mapping generation, layout, record bounds and publication consistency. Old mappings after engine restart must not appear current. A native SDK reader may be needed to implement atomic reads and memory-ordering rules correctly; pure Python access alone is not assumed to establish synchronization.

**Open implementation detail:** choose and test a safe publication/reclamation mechanism. A single writer does not make concurrent reads safe; a version counter or double buffer alone is not proof against torn reads, data races, or reuse while a reader is active. Market-data readers must not hold a lock that can indefinitely stall the engine. Copying/retrying coherent bounded records is acceptable; no zero-copy guarantee is made. Historical read leases have a different pinning policy described in §5.4.

### 2.3 Control agent, systemd and privilege boundary

The control agent and operational CLI are separate C++ executables sharing appropriate protocol and operational code with the engine. A stopped engine must not make the control agent unavailable. systemd launches/manages services, applies resource limits and reports exits; the **agent owns trading-specific recovery policy**, including the worker's three-attempt budget, stability-period reset and persisted operator modes.

Configure only one owner for each restart decision. systemd may restart a failed agent; it must not independently keep restarting a worker after the agent's budget is exhausted, bypass Stop everything, or restart an intentionally stopped worker as if it crashed. The exact unit dependencies and process groups must allow the engine and worker to outlive an agent crash.

An agent crash leaves a healthy engine and strategy running. Engine-side risk, authorization and command gates remain active without the agent. On recovery, the agent reloads durable operation/mode records and identifies services before acting. New deployment work is unavailable while recovery is incomplete.

Identify workloads by deployment identity, process generation and service ownership, not PID alone. If ownership cannot be established, enter **SUPERVISION_UNRESOLVED**, alert the user, and block launch/redeploy and controls aimed at the unidentified workload. Do not automatically kill it or create a replacement. Diagnostic evidence may remain accessible. A desktop single-instance rule does not provide remote process fencing.

Use a non-root control agent with a narrowly restricted administrative helper for approved installation, signed upgrades, service setup and resource-limit changes. Administrator authorization is needed at setup; arbitrary strategy code never reaches the helper. **Proposed hardening requirements:** fixed allowlisted operations and executable/service paths, validated arguments, caller verification, no arbitrary shell-command field, and signature verification before privileged activation. Root-owned service/helper configuration must not be writable by the worker. Exact delegation mechanism and agent-to-engine authority reconciliation are engineering decisions.

### 2.4 C++ adapters and compatibility recovery

Groww and Zerodha adapters run inside the engine as C++ modules. They own provider networking and translation; common typed events go through the single state writer. Malformed responses and adapter exceptions need controlled handling; placing adapters in-process does not isolate their crashes from the engine.

Both adapters ship as part of signed engine releases. Selecting an already installed broker is configuration; changing adapter code requires the normal flat/stopped/reconciled engine-maintenance workflow. V1 does not include arbitrary adapter plugins or live hot-swapping of code.

If an integration becomes incompatible, report it, block new entries and direct users to resolve affected positions directly through the broker. Where execution state cannot be trusted, use the broader reconciliation gate rather than pretending exits are safe. Trading resumes only after compatibility and state recovery are verified. Do not assume advance notice eliminates missed-update risk. No emergency live engine upgrade is authorized.

A **signed, read-only compatibility recovery utility** may use the updated broker integration to fetch orders, fills and positions when the installed adapter cannot reconcile. It cannot place/modify/cancel orders, resume trading, bypass discrepancies, or install an unverified trading engine. It runs under a maintenance lock preventing a concurrent deployment start. Its results feed an audited reconciliation path compatible with existing records; read-only refers to broker actions, not a license to overwrite the local journal.

The utility breaks the circular dependency “must prove flat to upgrade, but old adapter cannot read broker state.” Manual broker closure alone is not proof; unresolved orders, missing attribution and absent broker history remain blockers. Version its normalized output and do not let a recovery report masquerade as a broker acknowledgment. Credentials remain in the execution-host trust boundary; details of guarded credential access and safe local import are still to design. This is an explicit narrow exception to distributing updated integration logic only through a full engine update: the utility supplies broker reads, never a replacement live trading path.

## 3. Authority, state, and SDK contracts

The broker is authoritative for externally accepted orders, executed fills, and reported account positions. The engine is authoritative for its recorded command intent, workflow decisions, engine ownership attribution, and user-facing recovery status. Disagreements are recorded and reconciled; neither side is overwritten blindly.

Strategies read **read-only, versioned snapshots** through the SDK. Direct access to mutable engine structures is not exposed. A snapshot is coherent at its engine revision, but can become outdated immediately afterward. Every command is checked again against current engine state.

Illustrative SDK contracts:

| Contract | Purpose |
| --- | --- |
| `snapshot(scope)` | Coherent trading-state snapshot at a revision, delivered over the socket |
| `latest_tick(instrument)` | Latest known tick from the per-instrument shared current-value store; no cursor |
| `latest_ticks(instruments)` | One coherent multi-instrument publication snapshot with individual timestamps |
| `read_ticks(cursor, limit)` | Non-destructive retained-buffer reads, sequence and gap metadata |
| `wait_for_update(instruments=None, timeout=...)` | Wait for any selected instrument to update, then let the strategy explicitly read |
| `subscribe(specifications)` / handle release | Shared provider subscriptions with capacity checks and lifecycle ownership |
| `start_history(..., request_key=...)` | Start or recover a persistent historical job by exact request identity |
| `history_status(dataset_id)` | Progress, available ranges, gaps, capacity and error state |
| `read_history(dataset_id, range, format)` | Read bounded available data in the selected representation |
| `iter_history(dataset_id, batch_size, format)` | Incremental bounded reads from RAM/disk-backed history |
| `pause_history`, `resume_history`, `cancel_history` | Explicit download-job controls |
| `release_history(dataset_id)` | Release worker access/leases; distinct from canceling a download |
| `submit`, `modify`, `cancel` | Explicit operation, purpose, persistent request key, parameters and result |
| `exit(instrument, product, quantity=None, request_key=...)` | Managed exit of verified engine-owned aggregate exposure |
| `state.get` / atomic `state.commit` | Explicit persistent user state independent of trading records |
| `operation.status(operation_id)` | Actual progress of deployment, mode changes, Square Off or recovery |

The SDK offers both blocking and asynchronous methods with equivalent semantics; default boilerplate uses the simpler blocking style. Correlate each socket response to its request rather than relying on completion order. Separate wire correlation IDs from persistent action keys and scope both appropriately.

Allow concurrent requests within bounded budgets. When admission capacity is full, return explicit `BUSY` **before accepting work**; accepted commands retain IDs and outcomes. Use separate budgets for data/history and trading commands, reserving capacity and priority for cancellations/emergency controls. Priority does not bypass provider limits, licensing, operator mode, risk checks, or safe same-order sequencing. Shared-memory reads do not consume the socket command queue but still have bounded batch sizes and CPU/memory costs.

SDK results explicitly distinguish **not accepted** (no command admitted) from **outcome unknown** (admission or broker submission may have occurred). A lost socket reply cannot be classified as a definite rejection. Query/retry by the original persistent request key; do not create a fresh action merely because the response timed out.

Every snapshot exposes engine revision, observation time, connection/reconciliation status, and relevant source timestamps. Market-data freshness and order-reconciliation readiness are separate. A broker outage blocks commands; an old market price alone follows the strategy’s chosen handling policy.

Strategy code is responsible for reading state before new decisions. The engine does not generally block a new entry solely because an ordinary aggregate exit workflow is active. Mandatory risk, licensing, authentication, reconciliation, persistence, and lifecycle gates still apply. Deployment Square Off and risk shutdown block re-entry by definition.

## 4. Instruments, provider capabilities, and normalization

Use canonical instrument IDs with sufficient fields for cash and derivatives: exchange/segment, instrument type, underlying or security identity, expiry, strike, option type, and currency as applicable. Brokers’ symbols and tokens remain adapter details. Refresh metadata and reject missing or ambiguous mappings; do not infer a contract from a display string alone.

Orders declare explicit quantity units, such as shares or lots, and a standardized trading product. The engine resolves current lot size and the adapter’s unit requirements. Invalid quantities and tick-size prices are rejected. Optional helpers let strategy code deliberately round values. There is no silent default trading product or silent order-type substitution.

A strategy manifest declares required instruments/data semantics, broker capabilities, Python dependencies, model assets, compatible engine/SDK version, state version, and configured queue capacity. Unsupported declared requirements block deployment. Runtime checks also reject unsupported requests reached through unpredicted code paths.

The data contract normalizes structure, identifiers, timestamps, and documented units while preserving economic values and precision. It does not fabricate OHLCV, fill data gaps, or recalculate provider values. Missing fields remain unavailable, not zero. Cumulative session volume and interval volume are different fields/semantics; an adapter cannot relabel one as the other. Source provenance and meaningful timestamp distinctions are retained. Capability differences may prevent a strategy from being portable to a given provider.

### 4.1 Broker accounts, credentials and capability checks

V1 focuses on user-owned Groww/Zerodha API accounts and each provider's supported authentication requirements. A general embedded broker-login UI is out of scope. An API key is not assumed to create a permanent valid session; concrete token/refresh/login mechanics must be verified per broker before integration.

The desktop sends newly entered secrets through verified SSH to the execution host. The engine validates with **read-only requests from that host** and returns account identity and structured capability results, never an automatic test trade. Persist broker secrets only in the engine's protected host credential store; the desktop retains account labels and connection metadata. Do not save entry-field values in desktop settings, logs, analytics or backups. For local Linux execution, the protected engine store is on the same physical machine but still behind its account boundary. Transient secret handling and memory lifetime need implementation safeguards; no complete memory-erasure claim is made.

Bind every deployment's trading records to the verified broker/account identity. Switching accounts follows broker-switch rules: stopped strategy, flat attributed positions, no working orders or unresolved outcomes, and validation of the new account. Old history retains its original identity. Renewing credentials for the **same** account does not require closing positions.

Credential updates validate candidate identity/capabilities before replacing active stored configuration. If validation fails, preserve the old configuration without claiming it still works: issuing new credentials may already have invalidated the old session. During activation, block new strategy commands, reconnect affected sessions and reconcile, then restore only the prior permissible operating mode. Existing broker orders may fill throughout; no user pause or new fault is cleared. Log the credential-generation change without secrets.

Report account access, live data, history and trading access separately, with verified, unavailable, failed or unverified results. Evidence and time of check should be visible. Successful login does not prove an order can execute, and a failed read due to connectivity is not definitive proof of missing permission. Confirmed missing required permissions/capabilities block deployment. **Unverified trading access permits deployment only after explicit acknowledgment**, while other mandatory checks still pass. This acknowledgment is separate from bypassing simulated strategy validation. No test order is placed without explicit user action; a future fill confirms that particular execution, not universal order capability.

## 5. Market data, tick retention, and subscriptions

### 5.1 Current values and retained ticks

The engine maintains current values separately from **one shared bounded tick buffer across all subscribed instruments**, published in read-only shared memory. The user sets its common capacity. Reads do not consume records. Live arrival at capacity evicts the oldest record; sequence gaps and overflow counts are exposed. Backfill is admitted only to unused capacity (§5.3). A busy instrument can evict quieter instruments’ ticks, while the current-value store still retains their latest values.

`latest_tick` is cursor-free and returns unavailable before any value exists. `latest_ticks` returns a coherent publication revision and capture time across the requested instruments, together with each instrument’s broker event timestamp where supplied, engine receipt timestamp, availability and connection state. Missing source times remain unavailable. “Coherent” means one engine view; the individual market timestamps need not be equal or recent. User logic decides what is outdated.

On engine restart, initialize an empty new-generation tick buffer before publishing records. The SDK automatically detaches obsolete mappings and resets its cursor to the **oldest retained record of the new generation**, including records received before reattachment. Expose a reset/gap indicator without requiring manual cursor repair. Generation IDs remain internal correctness metadata. Resetting market-data cursors does not authorize strategy trading or clear reboot/manual-stop latches.

`wait_for_update` supports an optional instrument filter and wakes on any selected update; no filter watches all subscriptions. Return distinguishable update, timeout and engine-reset outcomes and identify changed instruments. Notifications are wake-up hints; cursors/revisions determine available data. Prevent a lost wake-up between reading a snapshot and beginning the wait. Blocking and async variants must not silently run strategy callbacks. Wait timeouts are not strategy-execution deadlines.

**Agreed:** when an ordinary cursor falls behind live-buffer eviction, the SDK automatically advances it to the oldest retained record. The result reports the skipped local sequence range and count. Never hide the gap or label local eviction as broker-feed loss. Engine-generation resets are reported separately; do not invent an exact cross-generation lost count when it cannot be known.

**Proposed:** validate total capacity against the VPS resource budget. Distinguish buffer eviction from broker feed loss; eviction is a local retention event and does not prove the provider omitted data. Polling cursors must tolerate a restart and an out-of-range sequence.

The engine does not automatically build candles. It serves broker-provided candle formats through the common schema. Tick-to-candle conversion is an optional strategy helper; its boundary, timestamp, empty-interval, volume, and late-tick rules must be documented before implementation. Earlier decisions about automatic engine-built immutable candles no longer govern the core data engine.

### 5.2 Subscription rules

Provider-plan limits, historical entitlements, and request-rate limits are distinct. Discover limits where supported; otherwise require configuration and treat broker rejection as authoritative. Reject excess subscriptions, preserve existing ones, return an SDK error, log the reason, and notify the user. Group repeated identical alerts.

Reject an entire requested batch when broker-plan capacity or the host's validated resource budget is insufficient. Run this admission check both before deployment and for runtime additions; preserve existing subscriptions and configured buffer sizes and notify/log the rejection. If the provider partially accepts an otherwise valid batch, attempt rollback of only the newly created subscriptions. Mark the batch failed and show rollback uncertainty until confirmed. Provider behavior is not made atomic by this application policy.

Compatible requests for the same instrument/feed share a physical provider subscription. Reference-count logical SDK handles, respecting the provider’s actual capacity accounting. Only the last release unsubscribes. Handles from a crashed worker are reclaimed or invalidated by worker generation; restart must not increment leaked counts.

Keep subscriptions active during the three strategy restart attempts, continuing to fill the bounded buffer. Engine-required monitoring subscriptions are separate from optional worker consumers. Exact subscription retention after Stop strategy or crash exhaustion remains an implementation decision; preserve required monitoring without retaining unbounded abandoned subscriptions. Stop everything explicitly shuts down the trading engine and its live feeds.

### 5.2.1 Host resource admission

The broker's subscription entitlement defines the external ceiling; the product does not choose an arbitrary fixed instrument count as its universal promise. A requested configuration must also fit the execution host's supported resource budget. Block configurations outside the validated budget even when strategy simulation is bypassed, showing engine reservations, allocations and options to reduce demand or upgrade the host.

Benchmark representative rates and bursts rather than treating symbol count alone as a throughput guarantee. Validate fixed RAM allocations, shared buffers, history budgets and reserved engine capacity; arbitrary Python/ML demand cannot be certified from a manifest alone. Enforce worker limits and expose measured load. Runtime requests that exceed capacity reject the entire new batch without silently shrinking other allocations. Exact benchmarks, supported host profiles and safety margins remain engineering work.

### 5.3 Connection recovery and backfill

On broker reconnect, immediately refresh orders, fills, positions, and account balances/margin and restore subscriptions. Broker reconciliation completion gates new strategy commands.

Automatically attempt market-data backfill only when the provider and user plan supply the same data format **and meaning**. Candles do not replace ticks. Respect endpoint budgets and prioritize active live requirements. Mark historical recovery data, expose unavailable/incomplete gaps, and avoid duplicate insertion where identities support it.

**Agreed:** after required broker reconciliation and operational checks pass, trading becomes available while market-data backfill continues. The strategy decides whether its data is sufficient. This never clears user pause/stop, fault, reboot or restore latches.

Backfilled ticks may enter the common buffer in **engine insertion/arrival order**, retaining original source timestamps and an explicit historical-recovery tag. Never reorder records already exposed to a cursor or let old recovered data replace newer current values. Broker event IDs or adapter-specific verified evidence support deduplication; timestamp/price equality alone is insufficient. Exact identity/correction rules remain adapter work.

Backfill must not evict live records. For V1, insert recovered ticks only into unused buffer capacity. Live arrivals retain oldest-record eviction. Overflow history remains available through the historical-data interface only while retained or retrievable from the provider; do not promise permanent cache residency. Expose “history recovered” separately from “ticks retained in live buffer.” Do not use backfill notification alone to imply a new current market value.

### 5.4 Historical jobs, memory and disk lifecycle

Historical retrieval is engine-owned background work. The caller supplies instruments, date/time range and data type; `start_history` returns a stable job/dataset ID. Its persistent request key makes identical retries return the existing job and progress. The same key with different parameters is an error, including after worker restart. Completion metadata does not imply all results remain resident forever.

Use a **separate bounded historical-data RAM pool**, backed by a **configurable disk cache**. Historical data cannot use the live tick buffer as its only storage and cannot consume disk capacity reserved for critical trading records. Store broker/instrument/type/semantic/source-time provenance. Default cache eviction may remove old unpinned historical chunks; this explicitly differs from preserved logs, which still require user-authorized deletion.

Publish complete read-only chunks. Strategies can read available ranges before the entire request completes and iterate bounded batches. Expose progress, available/missing ranges, broker failures and pauses. Representations such as records, arrays and DataFrames preserve values and semantics; conversion is not resampling. Conversions may allocate Python memory and are subject to worker limits. The final format list and dtype/decimal mappings remain implementation decisions.

Pin chunks currently being read against eviction. If neither the historical RAM budget nor disk budget has reclaimable capacity, pause downloads with `WAITING_FOR_CAPACITY`; live trading has priority. Release pins on explicit release and confirmed worker exit. Do not revoke a live reader’s memory unsafely. A hung reader may retain pins and stall history without triggering a hang timeout, consistent with the user's responsibility policy.

Active historical jobs continue during the worker’s three restart attempts and during **Stop strategy**. They have separate Pause, Resume and Cancel controls. The control agent can issue these operational job actions through the CLI as well as the app; code deployment and configuration editing remain desktop-only. Intentional paused/cancelled jobs stay inactive across reconnects/reboots. `release_history` releases access, not a cancel or delete instruction.

Persist job definitions, request identity, checkpoints and explicit desired status. After ordinary engine/VPS restart, verify persistent chunks, recover valid progress and resume previously running jobs when broker access, quotas and subscription entitlements allow. RAM and active reader leases do not survive restart. Fetch missing/evicted chunks again as needed if the provider still supports them. **Stop everything overrides this automatic resumption**: neither engine nor jobs restart until the user explicitly changes that mode. Strategy trading still requires manual Resume after reboot.

Proposed job statuses: queued, running, user-paused, waiting for authentication, waiting for capacity, retrying, completed, failed and cancelled. Persist user intent separately from temporary availability so “waiting” does not become an unintended permanent stop and manual pause is never cleared by infrastructure recovery.

**Open:** canonical range boundaries, cache refresh for provider corrections, deduplication, chunk index/checksum format, request-key lifetime, large one-shot read rejection limits, historical-memory transport details, and whether explicit cancellation retains partial results. The agreed implementation must bound resources, disclose partial availability and never fabricate completion.

## 6. Order commands and state machine

Separate operation from purpose:

| Dimension | Values / requirement |
| --- | --- |
| Operation | `SUBMIT`, `MODIFY`, `CANCEL` |
| Purpose | `ENTRY`, `EXIT`, `STOP_LOSS`, `TAKE_PROFIT` |
| Identity | Persistent request key; engine order ID; broker order ID when known; execution/fill IDs; no virtual entry ID |
| Execution fields | Instrument, side, product, quantity unit, order type, price/trigger where applicable |
| Exit scope | Instrument and product required; omitted quantity means remaining verified engine-owned aggregate exposure |

A repeated request key with identical parameters returns the existing command result/status. Reusing it with different parameters is an error. Keys identify intended actions, not network attempts. Engine-generated child commands derive stable identities from the parent workflow. Scope, retention, and retry-after-definitive-rejection rules must be documented.

Normal submissions are durably recorded and immediately visible as pending before the broker is contacted. Broker acknowledgment is not assumed to mean acceptance or execution. Adapters may skip unavailable intermediate states or receive events out of order.

| Order state | Meaning |
| --- | --- |
| Pending submission | Engine admitted the request; external result not yet established |
| Acknowledged | Provider reports receipt separately, where available |
| Working | Accepted and active |
| Partially filled | Some quantity executed; track remainder separately |
| Filled | Requested quantity executed |
| Rejected | Explicit rejection |
| Cancelled / Expired | Remaining quantity no longer working; existing fills remain valid |
| Outcome unknown | Request may have reached the broker; no definitive result |

Pending modification/cancellation and uncertainty are tracked independently from fill progress. A cancellation request does not establish cancellation. Late fills and corrections remain possible. Maintain source, provider time where present, receipt time, and an audit history. Reconciliation cannot use “last response received wins”; apply adapter-specific identities, sequence evidence, cumulative fills, and correction rules.

Unknown outcomes block automatic resubmission until resolved. New strategy commands are rejected, not queued for later replay, during authentication failure, broker disconnection, and incomplete required reconciliation. Already admitted commands retain their recovery state. Persistent workflows awaiting known prerequisites are distinguished from new unavailable-service requests.

Routine order repricing, strategy cancellation deadlines, responses to partial fills, and rejection handling belong to user logic. **Automatic engine entry repricing and its cancellation deadline were removed from V1.** Transport/reconciliation deadlines still exist as infrastructure diagnostics and must not misclassify unknown outcomes as failed trades.

## 7. Reconciliation and periodic synchronization

Use streaming updates plus periodic configurable reconciliation and immediate reconciliation after reconnect/restart. Enforce a provider-specific minimum interval and a shared request budget across endpoint consumers. Expose last attempt, last success, unresolved items, and reason for blocked trading. Never start overlapping unlimited polling jobs.

Broker recovery does not consume the strategy worker’s three-restart budget. After successful authentication, reconciliation, licensing, and required safety checks, normal trading may resume automatically if no explicit Stop/fault/reboot/restore latch applies.

Manual trades and other systems are not automatically adopted into engine ownership. Terms and one whitelisted IP cannot prevent them. Reconcile orders, confirmed fills and positions to detect external activity, including offsetting activity that leaves the same net quantity. An unresolved ownership conflict blocks new entries for the affected account/instrument/product and prevents ambiguous automated exits; unaffected instruments may continue unless a broader gate applies. See §8 for manual changes and protection cancellation. No cross-machine/account-wide runtime lock is included. Prevent a duplicate copy of the same app-managed deployment.

**Open:** matching ambiguous submissions when a broker lacks dependable client-order IDs or searchable tags. “Exactly once” execution cannot be promised across arbitrary APIs. The adapter must document what evidence resolves uncertainty and when human intervention is needed.

### 7.1 Rate limits and event overload

Separate **local request admission**, **broker rate budget**, **strategy tick retention**, and **engine execution-event health**:

| Condition | Result |
| --- | --- |
| SDK/local admission capacity unavailable before acceptance | `BUSY`; no admission; caller chooses any fresh attempt |
| Known broker trading-rate budget exhausted before dispatch/admission | Immediate `RATE_LIMITED`, retry timing where known; no silent queue for ordinary strategy requests |
| Broker response lost or rejection not definitive | Outcome unknown; resolve the original persistent key, never infer safety from a generic HTTP error |
| Strategy consumes live tick buffer too slowly | Oldest retention eviction and gap metadata; not automatically an execution-state fault |
| Market-data ingress overloaded | Bound memory, prioritize execution events and expose market-data loss/health |
| Execution events can no longer be reliably accepted | Block new strategy trading commands, mark state uncertain/reconciliation required, alert and recover |

Ordinary rate-limited strategy orders are not executed later automatically. The strategy decides whether its signal is still relevant. A known rejection and a network-uncertain broker response are distinct. Existing submitted requests stay tracked. The exact request-key behavior after definitive rate rejection must be documented consistently with other terminal rejection rules.

Use separate bounded ingress queues and give broker acknowledgments/fills and critical order-state work priority over market-data processing. All still pass through the authoritative state owner. Internal drop/backpressure behavior must not label local data loss as provider truth or silently discard a fill while continuing to claim consistent positions. If the execution-event path overloads, reconcile orders/fills/positions once capacity recovers; restore trading readiness only after uncertainty clears and other modes/gates allow it.

Reserve capacity for recovery traffic; queue saturation must not prevent the very reconciliation required to recover. Exact adapters' backpressure/disconnect behavior, overload thresholds, fair scheduling and unresolvable-history fallback are engineering decisions. No promise is made that finite queues can absorb every burst or that reconciliation can recover unavailable broker history.

## 8. Aggregate positions and engine ownership

V1 has **aggregate positions only**, keyed by broker/account, canonical instrument (including exchange/segment and exact derivative contract) and trading product. There are no virtual entry positions, entry-specific exit IDs, opposing-entry allocations, internal settlement prices or entry-level P&L. Strategy logic reads aggregates and decides when/how much to trade.

### 8.1 Two views, one durable source of ownership evidence

Maintain both the broker-reported aggregate and the engine-tracked aggregate for each key. The latter is derived from confirmed fills belonging to this deployment's orders; persist order identities, fills, explicit corrections, provenance and reconciliation evidence across worker releases, engine restarts and overnight sessions. Requested/unfilled quantity is not a position. Start from a verified ownership baseline; pre-existing account holdings/positions are not automatically ours. Retain ownership across strategy redeployment history rather than resetting it with Python user state.

This minimal aggregate ownership ledger is necessary for engine-only Square Off and does not reintroduce entry-specific accounting. Deduplicate fills by verified adapter identities. Expose ownership status, discrepancies, reconciliation time and pending-exit reservations. Do not silently set the engine balance equal to the account balance.

Our own recorded order IDs are primary ownership evidence; broker tags/reference IDs support correlation and recovery. API-originated is not equivalent to engine-originated: other scripts can use the same account. Zerodha documents `order_id` and `tag`; `placed_by` identifies a placing user, not a reliable engine/manual classification. Groww documents `groww_order_id`, `order_reference_id` and trades linked to an order. Tags are correlation aids, not authentication or guaranteed exactly-once execution. Verify support, history retention and ambiguous-submit recovery in integration tests.

Official API references consulted for this design: [Zerodha orders](https://kite.trade/docs/connect/v3/orders/), [Groww orders](https://groww.in/trade-api/docs/curl/orders), [Zerodha positions](https://kite.trade/docs/connect/v3/portfolio/), [Groww portfolio](https://groww.in/trade-api/docs/curl/portfolio). These interfaces do not establish a separately held broker position for each engine tag.

### 8.2 Aggregate exit contract

`exit(instrument, product, quantity=None, request_key=...)` operates on verified engine-owned aggregate exposure in the deployment's account. Omitted quantity closes the remaining eligible aggregate; an explicit quantity requests a partial close. Derive side from current verified exposure. Account for existing pending exit reservations and recheck broker net and ownership immediately before dispatch; never reverse a position by blindly using an old quantity. Reject excess/ambiguous quantity rather than silently assigning external exposure to the engine.

A full close cancels the engine's working entry orders in that bucket, confirms outcomes, reconciles late fills, resolves conflicting engine protective orders and closes the verified remainder. Unknown cancellation outcomes hold the affected workflow and alert. Never cancel external orders just because they share the symbol. External working orders may make the closing quantity unsafe; treat unresolved interference as a blocker.

For a partial exit, cancel conflicting engine protective orders as part of the explicit exit workflow. Strategy logic is responsible for creating replacement protection for remaining exposure. Expose remaining quantity and missing protection; do not invent a stop price or silently resize protection. This expected workflow cancellation is distinct from unexpected external cancellation below.

Ordinary aggregate exits do not create a blanket block on new entries; strategy logic checks status. The engine still revalidates reservations and changing exposure. Square Off, ownership conflict, protection acknowledgment, operator and risk gates can independently block entries. All protective/exit requests require quantity and ownership validation; an EXIT label is not a bypass.

### 8.3 Mixed external activity and ownership conflicts

Example: engine buys 100, user manually sells 40 in the same instrument/product, broker now reports +60 while engine-originated fills total +100. Selling 100 would leave a short 40 position. Never perform that blind close, clamp quantities and pretend ownership was resolved, or use broker zero as proof of complete ownership accounting.

When ownership cannot be established, skip automated closure for that instrument/product, urgently notify the user, mark Square Off incomplete and leave it for user resolution through the broker. Continue clearly attributable buckets if other gates permit. Block new entries only for the affected account/instrument/product unless a broader fault applies. Reconciliation evidence must clear ownership; user acknowledgment alone cannot manufacture it. Detect unexplained manual/external modifications of engine orders (including price/quantity) as conflicts, reconcile and do not automatically overwrite them. Delayed observations must first be compared against our recorded modification intents; do not infer external origin from reception order alone.

### 8.4 Unexpected protective-order cancellation

An unexpected cancellation of an engine stop-loss is a separate protection fault. Notify urgently, expose the event to Python, block new entries for the affected instrument/product, and do not automatically recreate the order. Cancellation alone does not erase ownership of existing fills: valid exits remain allowed automatically, without an additional acknowledgment, when ownership and other execution gates pass. Allowed does not mean the engine must initiate an exit merely because protection was cancelled.

Only an explicit **user acknowledgment** through an authenticated operator control may clear this protection-related entry block. The strategy cannot acknowledge it. The acknowledgment records whether protection was restored or the user accepts continuing without it. Restoring a stop-loss alone does not clear the latch. Acknowledgment never clears unresolved ownership, licensing, risk or other blockers. Persist the fault and acknowledgment across restart; a later distinct unexpected cancellation creates a new fault requiring a new acknowledgment.

## 9. Operator modes, shutdown review, Square Off, and P&L

Pause and Stop are explicit persistent modes, not an ambiguous boolean. Desired operator mode is distinct from observed process health, current blockers, and operation progress.

| Mode | Worker and data | Trading-command behavior | Historical jobs |
| --- | --- | --- | --- |
| Running | Worker/engine active when ready | Normal mandatory gates | Eligible jobs run |
| Pause new entries | Python, data, reconciliation and engine risk controls continue | Block new ENTRY submissions and cancel unfilled entry orders; allow exits/protective management subject to normal checks | Continue |
| Pause all trading commands | Python, data and read-only reconciliation continue | Block all automated submissions, modifications and cancellations, including engine risk actions | Continue |
| Stop strategy | Stop Python; engine/data monitoring and configured risk controls continue | Cancel unfilled entry quantities; retain positions/protective orders; track late fills and unresolved cancels | Continue |
| Shutdown review | Engine reconciles; new strategy commands blocked | Engine risk protections remain active subject to authorization and broker readiness | Continue until shutdown confirmation or separate pause |
| Stop everything | Worker, trading engine, downloads and feeds stopped; control agent remains reachable | No engine action; broker-held orders can still fill | Stop and do not auto-resume |
| Square Off and stop | Strategy commands disabled; engine drives exit workflow | Permit only the required cancellation/reconciliation/exit workflow, then remain stopped | Existing independent job policy applies while engine stays running |

Pause new entries blocks ENTRY commands; checked aggregate exits and protective management remain available. Revalidate ownership, pending quantities and real exposure; an exit must not reverse the position. Cancellation of engine entry orders is best effort until confirmed, so this mode cannot guarantee no further fills. External orders remain untouched.

Pause all trading commands requires an explicit warning and confirmation that automated protection also pauses. Already dispatched orders may still execute; broker-held protective orders remain independent of the software pause. Selecting Square Off from this mode is an explicit transition that enables only its exit workflow, not strategy trading. Valid licensing and broker readiness remain required.

All user-selected modes persist across desktop reconnection, worker restart and VPS reboot. Automatic recovery never clears them. Explicitly stopping the worker is not a crash and must not consume retries or trigger restart-exhaustion Square Off. In Pause all trading commands, automatic crash/loss-triggered order actions are suppressed; retain and surface the fault. After an ordinary reboot, engine monitoring can return if the stored mode allows it, but strategy execution still needs explicit Resume. **Stop everything prevents the supervisor from automatically relaunching the engine.**

**Proposed internal modeling:** store desired mode, previous mode during review, active operation ID, readiness blockers and protective/fault latches separately. A mode change cannot clear unrelated faults; restore the prior mode only if still permitted. Do not implement Resume as “clear every flag.”

### 9.1 Stop everything: review and reporting

Flatness is **not required** for Stop everything. This does not relax the separate flat/no-working/no-unknown requirements for redeployment, broker switch or engine upgrade.

Before confirmation, block new strategy trading commands, keep reconciliation and engine risk controls active, and generate a shutdown report. The report begins with this note:

> **Shutdown review in progress:** New strategy trading commands are temporarily blocked. Broker reconciliation and engine risk controls remain active until shutdown is confirmed and may change orders or positions. Previously submitted orders may still fill. This report does not confirm that orders are cancelled or positions are closed. Cancelling shutdown restores the previous mode, subject to any new faults or safety restrictions. Broker-held orders may continue executing after the engine stops.

The report includes attributed and broker-reported positions with any discrepancy, working entry/exit/protective orders, unknown submission/modify/cancel outcomes, last successful broker reconciliation, timestamps, licensing/auth state, and which automated protections will stop. If the broker is unreachable, use last-known data and label uncertainty. It is an observation at a time, not a guaranteed atomic broker-wide snapshot or proof that trading ceased.

Require one explicit **Stop anyway** confirmation. Capture and preserve a final timestamped snapshot before engine shutdown; preserve the reviewed report and operation identity as well. Confirmation authorizes shutdown with exposure/uncertainty; it does not authorize automatic Square Off or cancel all broker orders. The control agent serves the saved report after shutdown and labels all trading data last known.

A desktop disconnect leaves the VPS in the review hold; no timeout silently confirms or cancels it. The user confirms/cancels through the app or CLI using the same persistent operation ID. Cancellation restores only the previously allowed mode and never clears new risk, license, reboot or recovery restrictions. The control-agent persisted review survives its own reconnect/recovery.

**Open implementation detail:** handling already-admitted commands at the exact review/shutdown boundary, bounded completion of in-flight engine risk workflows, and report persistence when storage is failed. Record possible broker dispatches honestly; never invent cancellation or a final broker acknowledgment. No report can freeze externally executing orders.

### 9.2 Square Off and accounting


**Square Off:** disable strategy re-entry, cancel engine-owned working orders, resolve their unknown outcomes and reconcile fills, then close only verified engine-owned aggregate exposure. The scope is traded instruments/products, including carried overnight exposure; subscribing to data or watching a symbol never authorizes closure. Never flatten the entire broker account or cancel external orders. The same scope applies to user-triggered Square Off, daily-loss shutdown and crash-retry exhaustion.

Ownership-ambiguous instruments are skipped and reported for direct broker resolution. New entries there remain blocked. Other verified engine positions may close; the overall operation is incomplete while unresolved exposure/orders remain. Engine flatness and account flatness are separate displayed states. An external position may remain when engine Square Off completes if ownership is reliably reconciled; do not label the whole account flat.

Square Off is a persisted engine workflow, not an ordinary strategy request queued secretly. It remains active across broker rate-limit windows, schedules required actions when capacity allows, and displays waiting, progress, residual exposure and blockers. Reconcile every uncertain result before retry.

An interrupted Square Off resumes after engine recovery once reconciliation and licensing/operational checks pass, with strategy execution stopped. Use recorded actions and current remaining exposure, never unconditional replay. Explicit Stop everything or Pause all trading commands prevents automatic resumption; choosing Square Off from Pause all explicitly permits only this workflow. Ordinary reboot requires manual Resume for strategy trading, not for this already-authorized recoverable workflow.

Track accepted, cancelling, reconciling, closing, residual exposure, incomplete/blocked and completed states. Dispatch is not completion. Partial fills, closed markets, unavailable auth, risk/product restrictions and broker failures can prevent closure. Exit order type and price protection require adapter validation; market-price intent is not a fill guarantee.

Position exposure status and workflow completion are distinct. A broker bucket with verified zero exposure displays Closed even if final execution valuation is unavailable; retain ownership discrepancies separately. Square Off completes only when engine ownership is resolved, its exposure is zero and no engine working/unknown orders can reopen it. If zero broker net results from external offsets while engine ownership is unresolved, the operation remains incomplete.

P&L is calculated from verified fills and supported cost evidence, with mark-to-market for open exposure. Zero exposure does not prove final P&L is known. Missing fill prices/costs remain unavailable/provisional; no artificial settlement fills, commissions or prices. Show aggregate strategy P&L where attribution is reliable and broker-account P&L separately. Estimated charges remain labeled until actual evidence is available. Entry-specific P&L is out of V1.

## 10. Safety, authorization, and failure behavior

Trading commands pass current-state checks for schema, instrument/product capabilities, price/quantity validity, request identity, authorization, broker readiness, persistence, and configured risk limits. A strategy validation bypass does not bypass these checks.

| Condition | Required behavior |
| --- | --- |
| Slow/hung Python | No execution timeout or automatic hang-triggered square-off; user responsibility; report health honestly |
| Python process crash | Up to three attempts where operator mode permits worker execution; keep mode restrictions; after failure attempt Square Off only if automated exits are allowed, otherwise surface the fault and exposure |
| Hard memory-limit termination | Same three-restart policy and resource limits |
| Stable worker after restart | Reset retry count only after configurable survival period; process survival is not proof of logical progress |
| Broker outage/authentication failure | Reject new commands, alert, recover/reconcile; do not count as worker restart failure |
| Market-data staleness/overflow | Expose age/gaps; strategy decides response; no universal mandatory halt merely for staleness |
| VPS reboot | Restore monitoring/reconciliation only if persisted mode permits engine launch; manual Resume for strategy trading; Stop everything keeps engine off |
| Backup restore | Recovery mode, user review and manual Resume; unresolved outcomes remain blockers |
| Daily loss breach | Latch breach; attempt Square Off only while mode/license/broker gates permit; otherwise alert without sending orders; daily P&L includes realized/unrealized and estimated costs, with overnight prior-session baseline |
| Same-day loss override | Explicit increase allowed; preserve day P&L and breach audit; other gates still apply |
| Missing/unreliable risk P&L | Block new entries and alert; permitted exits/reconciliation continue; never substitute zero or claim reliable loss monitoring |
| Ownership conflict | Block affected account/instrument/product entries and ambiguous automated exits; reconcile; unaffected buckets may continue |
| Unexpected stop-loss cancellation | Block affected entries, urgent alert, no automatic recreation; valid exits allowed; only user acknowledgment clears this protection latch |
| Mandatory persistence failure | Block new exposure; alert; limited best-effort cancellation/reduction exception below |
| Desktop/SSH disconnect | VPS continues; UI says status unknown; automatic cancellable SSH reconnect checks pending IDs; no blind replay |
| Control-agent crash | Healthy engine/worker continue; systemd restarts agent; agent restores ownership and operations before deployment controls |
| Uncertain process ownership | SUPERVISION_UNRESOLVED; block launch/redeploy and ambiguous targeted controls, without automatic kill |
| Broker-rate budget exhausted | Reject ordinary strategy request before dispatch; Square Off workflow waits within its explicit authorization |
| Execution-event overload | Reject new strategy trading commands; mark state uncertain; reconcile after capacity recovery before restoring readiness |
| Confirmed license expiry | Stop all automated trading actions, including cancellation and Square Off, as expressly chosen |

Resource limits reserve engine capacity and bound strategy CPU/memory consumption. CPU throttling may delay decisions; memory exhaustion may terminate the worker. Process/accounts/resource limits reduce interference but cannot guarantee protection against all host failure modes.

The storage-failure exception allows best-effort cancellation of engine entry orders and verifiably position-reducing actions without normal durable recording. Cancellation of an engine protective order is permitted only within an explicit exit/Square Off workflow; reject standalone strategy protective cancellation in this state. External orders remain untouched. Do not treat an EXIT label as evidence: actual exposure reduction and clear ownership are required. Durable deduplication is unavailable, so an ambiguous result must not trigger blind retry; reconcile first. Best-effort actions may lack a durable audit record, which must be disclosed.

Missing/unreliable P&L blocks new entries but does not by itself block valid exits or reconciliation. This is separate from the strategy's discretion over stale signal data. Define risk-valuation freshness and completeness thresholds during implementation; do not silently make every old tick a mandatory halt or let user signal policy disable risk valuation checks.

All crash/risk/emergency actions remain subject to broker availability, valid licensing authorization, and the persisted operator mode. Pause all trading commands suppresses automated risk actions; explicit Square Off creates the narrowly allowed transition described in §9. Stop everything leaves no running engine to perform protection. There is no guarantee of flattening. For multi-leg positions, reducing one leg’s quantity can increase portfolio risk; general multi-leg sequencing remains user logic, and the risk controller’s exact portfolio scope must be specified.

## 11. Licensing and monitoring

The final licensing policy is deliberate and differs from common protection-only grace policies:

1. Remind users regularly starting two days before expiry to renew or manage positions directly through the broker.
2. Request startup/daily authorization from the company service. Verify signed authorizations bound to customer/deployment and explicit validity times.
3. A failed check may use an existing still-valid trading-day authorization, never beyond actual subscription/authorization expiry.
4. If the check remains unresolved at session end, stop automated actions and notify the user to verify through the app. The app obtains server-signed permission and relays it; it cannot mint authorization offline.
5. Confirmed expiry stops strategy decisions and all automated order placement, modification, cancellation, and Square Off. Read-only monitoring and alerts can continue where broker access permits. Broker-held orders may still fill.
6. Valid renewal enables restart only after readiness checks and applicable manual latches. Overnight positions do not override expiry.

**Material accepted risk:** an unpaid/expired or unrenewable authorization can leave open overnight positions without automated protection. The requirement to keep Square Off available during strategy migration failure does not override this licensing policy. UI, CLI, and documentation must state this without implying unconditional emergency access.

**Open:** exact trading-day boundary, holiday handling, signed time/clock rollback controls, authorization renewal scheduling, and the meaning of “session completed” for overnight risk monitoring. Required production security design includes key rotation/revocation and service recovery. Customer-hosted enforcement is tamper-resistant, not tamper-proof.

Engine notifications use email/Telegram. Optional paid external heartbeat monitoring sends minimal health metadata, not strategy code/secrets. A missed heartbeat means unknown/unreachable, not confirmed stopped. Alert transport credentials, provider selection, and retry/grouping budgets remain implementation details.

## 12. Build and strategy project structure

Build locally in one supported Linux image through an app-guided container/VM workflow. Cache dependencies, lock versions, and package an isolated environment per strategy release. No company build servers. No strategy package installation in the engine’s environment. CPU model/preprocessing files are explicit, versioned assets.

The fixed image includes a supported set of system libraries. Unsupported privileged changes block packaging with a clear report. No arbitrary package installation as VPS root or access to live secrets in builds. Native wheels, platform ABI, model size, and redistribution licenses need package-specific validation. Cross-platform desktop support does not imply all locally installed Python environments are portable to Linux.

Proposed project layout:

| Path | Contents |
| --- | --- |
| `project.yaml` | Strategy choices, SDK requirements, build declarations |
| `strategies/<name>/` | Python logic and release-specific configuration |
| `common/` | Shared user components and helpers |
| `models/` | Explicit CPU inference/model assets |
| `requirements.lock` | Pinned dependency resolution |
| `validation/` | Simulated SDK scenarios and user validation inputs |
| `docs/` | SDK reference, generated examples, state/command contracts, provider differences |

Generated Markdown documentation must cover available data and order methods, request/order/fill IDs, state storage, snapshot reading, tick cursors, log categories, errors, restarts, supported files read/written, and deployment/CLI operations. No private engine source or embedded credentials are included. Strategy-owned mutable state, engine database, secrets, and logs live outside immutable release directories.

## 13. Validation and deployment workflows

Broker/provider switching requires the selected strategy to be stopped, with no open attributed positions, working orders, or unresolved outcomes. Validate the new credentials, instrument mappings, capabilities, and actual received data before committing the switch. Preserve the prior configuration if validation fails. In V1, selecting a different broker also selects its market data; independent provider selection remains future scope. A successful switch preserves historical provenance rather than relabelling old data or orders as belonging to the new provider.

Simulated strategy validation has no live broker credentials or trading path. It checks integration behavior, not profitability or absence of all bugs. Users may explicitly bypass this validation for initial deployment or redeployment; record the risk acknowledgment and mark the exact release Unvalidated. Mandatory operational gates remain enforced.

Hash strategy code, configuration, dependency lock/environment identity, and model files into a release manifest. Changes invalidate prior validation; a fresh release must be validated or explicitly bypassed. Verify compatibility and integrity before live start. Operational settings (risk limits, alerts, reconciliation intervals) use a separate validated/audited update path and show VPS-confirmed values.

**Proposed activation sequence:**

1. Select a saved strategy and broker/account; check required capabilities and build prerequisites.
2. Build the immutable Linux package, validate or record explicit bypass, and assign release identity.
3. Stage transfer with checksums and recorded deployment operation ID.
4. For redeploy, stop strategy submissions and recheck flat/no working/no unresolved outcomes under engine control. Existing exposure asks the user to close first; no implicit Square Off.
5. Validate target dependencies and engine/SDK compatibility; migrate copied strategy state if its version changed, or require explicit reset.
6. Atomically activate the worker release while keeping the engine alive. Guard against a second copy of the same deployment.
7. Enable strategy submissions only after required readiness checks. Expose actual operation completion.

A failed new release before trading is enabled restores the previous release/state and leaves trading stopped. Do not auto-restore old state after a new release has traded. Strategy migration failure leaves engine monitoring and operational controls available. A restored release never replays stale unacknowledged commands blindly.

Engine upgrades are a distinct explicit maintenance action: strategy stopped, positions flat, no working/unknown orders. Verify the company signature before installation; signing keys never ship. Back up and verify engine state before database migration. If failure occurs before trading resumes, restore both old engine and compatible state and reconcile again. Dependency and signature policies need a pinned trust root and supported rotation procedure.

**Agreed maintenance scope:** require verified zero engine-owned aggregate exposure, no engine working orders or unresolved outcomes, and resolved ownership for managed buckets before redeployment, broker/account switch or engine maintenance. External positions are not adopted or closed to satisfy this gate; any interference preventing proof remains a blocker. There is no virtual-entry settlement step. Stop everything remains separately permitted with exposure after the shutdown report/confirmation.

## 14. Persistent strategy state and backups

SDK state storage provides atomic commits for explicitly saved user state; no automatic capture of Python memory. Require a state-version identifier and migration or explicit reset on incompatible redeploy. Run migrations on copies and preserve original rollback state. Never reset engine fills/order/audit records with a strategy reset.

Optional encrypted backups go to the user’s computer while the desktop is connected. Use consistent snapshots; show last success and backup age. Exclude broker credentials and SSH private keys. The operating-system credential store holds the encryption key. No separate recovery-key setup in V1; losing that key makes encrypted backups unreadable.

Restore begins in recovery mode. Reconnect broker and SSH credentials separately, reconcile newer broker activity, surface missing attribution, and require explicit review/Resume. Backup freshness and broker history retention limit recoverability. A healthy snapshot does not prove all later trades can be reconstructed. A backup on a lost computer is also lost unless the user preserved the file elsewhere.

**Open:** state-write latency, quotas, supported serialization types, atomic grouping of related user values, backup schedule, and backup retention. No automatic deletion of user logs has been authorized; do not silently extend a retention policy to other record categories.

## 15. Remote access, CLI, secrets, and logs

Use SSH-key authentication through the OS agent/secure credential store. Verify first-use host identity; remember the fingerprint and block changed keys pending explicit verification. Use SSH tunnels for control/dashboard traffic, with no additional public control port. The VPS service still needs local authorization: a worker must not gain admin controls merely because it is on localhost.

Use separate operating-system accounts for engine and strategy. Broker credentials live outside deployment packages and are readable only by the engine account. The host administrator can inspect the system; no secrecy guarantee against its owner. Strip native symbols and selectively obfuscate proprietary components as practical, without promising reverse-engineering prevention. Restrict build scripts from live secrets.

The CLI supports status, logs, the explicit pause/stop modes, Square Off, shutdown-review report/confirm/cancel, historical-job Pause/Resume/Cancel, user-only protection-fault acknowledgment, and operation progress; deployment/configuration remain desktop-only in V1. Both interfaces call the same local service and obey the same gates. Persistent control-operation IDs prevent uncertain retries from duplicating work. CLI access requires another working SSH client or provider console; it cannot overcome complete VPS unreachability.

Dashboard records are structured engine/control events, not parsed print output. Disconnection displays status unknown and last confirmed timestamps; disable commands until reconnected. Match command IDs to actual server operation status after reconnect.

### 15.1 Electron desktop architecture and lifecycle

Use **Electron + React + TypeScript** on macOS, Windows and Linux. React renders projects, capabilities, dashboards and controls. A restricted desktop background/service layer handles local builds, SSH, file transfers and OS credential access. Expose a narrow validated bridge; rendering content must not obtain arbitrary filesystem, shell or broker-secret access. Process placement for lengthy builds/SSH work is an implementation detail; neither work should freeze the UI. The C++ trading engine remains independent of desktop lifetime and performance. Desktop resource use must be included when sharing a local Linux execution machine.

One desktop instance per OS user: additional launches focus the existing window. This is not an account-wide lock across machines; remote operation identities and deployment fencing remain essential.

Automatically retry temporary SSH disconnections with increasing delays, visible status and Cancel. Verify host identity on reconnect and block changed keys pending explicit verification. After reconnect, fetch actual current state and query pending operation IDs; do not replay commands blindly. An incompatible desktop/engine connection blocks trading/deployment controls while offering a minimal version diagnostic and instructions for the VPS's matching CLI; do not decode arbitrary incompatible state as trusted data.

Each desktop release supports a documented engine-version range and hides unsupported features within compatible versions. Require a compatibility/capability handshake before controls. Compatibility has separate dimensions: desktop/control protocol, agent/engine contract, engine/strategy SDK, shared-memory layout, database/state schema and recovery-report schema. A single version comparison cannot establish all of them.

Desktop updates may download in the background but install only with explicit user confirmation and no deployment/control operation awaiting completion. Unknown operation status is not evidence of completion. Desktop installation must not automatically upgrade the engine, whose maintenance/flatness requirements remain unchanged. Package signatures, supported update formats, OS signing/notarization and rollback details need release-engineering design.

### 15.2 Dashboard delivery and reconnect

Batch normal market/P&L updates at a configurable display refresh rate. Forward order-state changes, faults and command results promptly through a prioritized, bounded channel. Coalesce obsolete display values rather than allowing the UI to backpressure the engine. Priority delivery is not a guarantee that a disconnected desktop receives every event immediately; durable order/audit records remain authoritative and retrievable.

After reconnection, load a fresh current-state snapshot first, then retrieve missed order, audit and log history separately. Use revisions/event sequences to transition from the snapshot to ongoing updates without gaps or duplicate application. If an event journal range is unavailable, explicitly refresh from a newer snapshot and disclose missing historical coverage. Do not replay every missed market tick before showing the current dashboard.

Label replayed events historical and suppress duplicate notifications. Current unresolved problems remain prominent independently of whether their original event is old. Logs can have acknowledged saving gaps under storage pressure; dashboard history retrieval cannot reconstruct records that were never saved.

### 15.3 Log preservation


Users select optional log categories at setup. Mandatory command/fill/reconciliation/recovery audit records remain separate and cannot be disabled as ordinary logging. Preserve old logs, compress/archive where supported, and monitor free space. Before exhaustion, alert independently through email/Telegram and offer verified download to the desktop. After verification, explicit user action may remove transferred inactive logs; protect active files and recovery records.

Reserve capacity for mandatory records. At the critical threshold, pause optional saving without deleting older files; display the logging gap. Drain/discard optional worker output safely with bounded buffering so pausing disk logs does not block Python or grow memory without bound. If mandatory persistence fails, apply the storage-failure policy. Physical failure or other host applications can still exhaust the disk despite reservations.

## 16. Resolved superseded decisions

| Earlier direction | Final direction |
| --- | --- |
| Literal combined executable | Versioned package; separately maintained private engine and user worker |
| Python and C++ user strategies at launch | Python strategies only; private engine selected as C++ |
| GPU at launch | CPU inference only |
| Intraday-only | Overnight supported |
| Bar-only strategies | Tick and broker-candle data supported |
| Continuous strategy event callbacks | Pull-based SDK snapshots and retained tick reads |
| Per-instrument tick queues | One shared bounded queue, non-destructive reads, oldest eviction |
| Core generates live candles | Broker data normalized without calculation; optional user-invoked helper |
| No backfill | Matching-format/meaning historical backfill where plan/API permit |
| Hang timeout and pause/flatten | No hang timeout; actual process crashes have three restart attempts |
| Automatic entry repricing/deadline | Entirely strategy logic |
| Block all new entries during ordinary exit | User checks status; ordinary entries allowed subject to current reservations and independent gates |
| Entry-specific virtual positions/exits | Aggregate engine-owned positions; instrument/product exits with optional quantity; no reversal or invented ownership |
| Whole-account Square Off | Only verified engine-owned exposure and orders; ambiguous buckets skipped and operation incomplete |
| External changes are solely user responsibility | Detect/reconcile conflicts and block affected entries; never adopt or overwrite external activity |
| Strategy can acknowledge missing protection | Only user acknowledgment clears the unexpected-protection-cancellation entry latch; valid exits remain allowed |
| Wait for final price before Closed | Zero verified exposure displays Closed; workflow completion and reliable final P&L remain separate |
| Ordinary tick overflow undecided | Auto-advance to oldest retained tick and report skipped local range/count |
| Unreliable P&L undecided | Block new entries and alert, continue permitted exits and reconciliation |
| Mandatory simulated validation | Explicit bypass allowed; operational checks mandatory |
| Delete logs by retention policy | No automatic deletion; optional saving pauses at critical capacity |
| Account-wide runtime exclusion | Prevent only duplicate app-managed deployment; external systems unsupported |
| Company has no services | No build/trading hosting, but licensing service and database required |
| Automatic restart after reboot | Mode-aware engine recovery and manual strategy Resume; Stop everything prevents engine restart |
| Protection continues after expiry | All automated trading actions cease after expiry; read-only monitoring may remain |
| All SDK traffic through sockets | Shared market-data memory plus socket/Protobuf commands and trading snapshots |
| Reader repairs restart cursor | SDK auto-resets to oldest retained tick of a new engine generation; flags gap |
| Trading waits for market-history recovery | After broker readiness/gates pass, backfill runs in background; strategy decides data sufficiency |
| Backfill competes equally in tick buffer | Only unused capacity accepts backfill; live ticks retain oldest eviction |
| Historical data as one large response | Persistent range jobs, separate bounded RAM/disk, multiple read representations |
| One generic Stop | Explicit persistent modes and shutdown review; full engine shutdown may retain broker exposure |
| Desktop framework undecided | Electron with React/TypeScript; independent VPS engine |
| Successful API login implies all permissions | Separate capability evidence; unverified trading requires acknowledgment, known missing requirements block |
| Broker credentials retained on desktop | Persist only on execution host; desktop account metadata only |
| Separately updatable adapters | C++ built-ins updated with signed engine releases; narrow signed read-only recovery exception |
| Generic automatic process restart | systemd mechanics with agent-owned trading policy; retain healthy workloads during agent recovery |
| All throttled actions treated alike | Ordinary strategy requests rejected immediately; explicit Square Off workflow waits and recovers |
| Broker symbol limit is sufficient capacity proof | Broker ceiling plus benchmarked host budget and runtime batch admission |

## 17. Contradictions and limitations requiring explicit visibility

| Issue | Resolution or remaining limit |
| --- | --- |
| “Square Off always works” vs license/operator mode | Independent of worker/migration; expired authorization still blocks it; Pause all requires explicit Square Off transition; engine-off requires recovery first |
| EXIT label vs actual exposure reduction | Recheck ownership, broker exposure and pending reservations; no blind reversal |
| Zero account net vs ownership/P&L | Exposure may be Closed while attribution or price/cost evidence remains unresolved; do not fabricate final P&L |
| User responsibility vs mandatory controls | Strategy decides signals/staleness; engine enforces authorization, execution integrity, and agreed risk gates |
| Source secrecy on customer VPS | Best-effort binary protection only; host owner remains privileged |
| One whitelisted IP vs one process | IP is not a process lock; enforce duplicate-deployment prevention independently |
| Backfill vs “no modifications” | Preserve values/provenance; merge carefully without inventing missing data or candle/tick equivalence |
| Restore old version vs recent trades | Rollback permitted only before new trading, otherwise migrate/recover forward |
| Logs retained forever vs finite disk | User export/removal, alerts, reserved capacity, optional logging pause; historical cache explicitly permits automatic unpinned-data eviction |
| Isolated worker vs all SDK-only trading | Credentials separation restricts our secrets, but arbitrary Python could use user-supplied external credentials; strict network sandboxing not decided |
| Loss limit vs incomplete market data | Block new entries and alert; allowed exits/reconciliation continue; thresholds still need engineering definition |
| Reconciliation vs external algorithms | Can detect some differences, cannot always uniquely attribute external netting; terms do not repair accounting |
| Auto-restart/download resume vs deliberate Stop | Persisted Stop everything wins; stopped/paused jobs never auto-resume |
| Risk shutdown vs Pause all | Operator chose no automatic trading actions; breach/crash is reported, not silently used to bypass the pause |
| Coherent shared reads vs continuous updates | Publication synchronization/reclamation still needs proof; timestamps alone are insufficient |
| Read pins vs no hang timeout | Hung historical readers may stall downloads; protect live budgets and release on confirmed process exit |
| Download completed vs cache evicted | Track retrieval completion and current availability separately; missing cache may require refetch |
| Snapshot revision vs economic simultaneity | Individual event/receipt timestamps remain visible; one publication is not equal exchange time |
| Shutdown report vs changing broker state | Preserve reviewed/final observed snapshots; orders may still fill and report may be stale |
| Adapter upgrade requires flat proof, old adapter cannot read | Signed read-only recovery integration reconciles before upgrade; never bypass uncertainty |
| Validate candidate credentials vs old token remains valid | Store replacement only after validation, but old session may already be revoked by broker |
| Fresh broker credentials vs new account | Same-account renewal may retain exposure; different account requires flat/stopped transition and separate history |
| Unverified trading acknowledgment vs mandatory capability gates | Only unverified status may be acknowledged; confirmed unsupported/missing required permission still blocks |
| Rate-limited entry vs urgent exit workflow | No delayed ordinary signal execution; persistent Square Off has explicit multi-step scheduling authority |
| Automatic Square Off recovery vs reboot manual Resume | Resume authorized exit workflow only, not user strategy; persistent operator restrictions win |
| systemd vs agent retry count | One owner for trading restart decisions; supervisor failure is not a strategy failure |
| Agent restart vs process duplication | Rediscover verified service identity; unresolved ownership blocks actions without killing |
| Priority queue vs finite capacity | Priority reduces contention, not overload risk; execution saturation triggers uncertainty and reconciliation |
| Latest dashboard vs historical replay | Fresh snapshot first; durable history separately; no duplicate alert replay |
| UI update vs engine maintenance | Desktop update never forces engine replacement; version compatibility and pending operations remain gates |

## 18. Open decisions and external validation register

These are not blockers to completing this document; they are engineering or launch gates for specific features.

| Priority | Open item | Required output |
| --- | --- | --- |
| Before live broker integration | Current broker terms, approval/classification, static-IP/authentication rules, permitted exit types | Evidence for the exact commercial customer-hosted model; no inference from competitors alone |
| Before persistence implementation | SQLite durability/transaction boundaries, checkpointing, lower-priority isolation and migrations | Written crash-consistency contract, consistent backups and corruption response |
| Before SDK implementation | Protobuf schema/runtime compatibility, UDS framing/auth, native shared-memory synchronization/reclamation, explicit overflow/reset results | Measurable latency budget, bounded response contract and memory safety evidence |
| Before backfill implementation | Adapter identity/dedup, chunk/checkpoint format, correction refresh, cancel semantics, cache leases and limits | No live tick eviction by backfill; persistent job recovery; accurate current availability |
| Before unattended launch | Market/session calendar, overnight authorization intervals and clock handling | One explicit authorization timeline covering overnight exposure |
| Before engine-only exits | Aggregate ownership, overnight holdings transitions, product conversions, external modifications and broker-originated adjustments | Durable fill provenance; no adoption of external balances; ambiguous closure blocked; product-specific tests |
| Before risk launch | Numeric limits, risk-valuation freshness/completeness, emergency workflows, multi-leg exposure | Config schema and failure policy; no unsupported portfolio safety claims |
| Before general packaging | C++ standard/toolchain, Electron dependency versions, one Ubuntu version, Python version, SDK native reader and dependency baseline | Supported runtime matrix and installation requirements |
| Before release updates | Engine/desktop/recovery-tool signing, key rotation, version compatibility and restricted updater privileges | Verified update paths, desktop signing/distribution, recovery import and rollback design |
| Before capacity claims | CPU/RAM minima, shared-memory layouts, separate history budgets, priority fairness, execution-event overflow recovery | Benchmarked host profiles; no arbitrary universal symbol count or unbounded buffering |
| Before shutdown controls | Mode transitions, in-flight command boundary, report failure under disk exhaustion, fault precedence | No unsolicited restart or protective orders while all commands are paused; truthful reports |
| Before customer onboarding | API costs, recurring pricing, heartbeat provider, alert delivery | Commercial assumptions and tested onboarding path |
| Before production proof | Existing customer strategy acceptance case | User deferred supplying it until architecture is ready |
| Before remote supervision | systemd units, bounded helper interface, process ownership evidence and agent/engine mode authority | Agent crash/recovery and unresolved ownership tests without duplicate launch |
| Before credential activation | Verified broker auth/session behavior, capability evidence, safe secret transfer and rotation | Same-account update proof; no test trade; unverified versus missing distinction |

### 18.1 Remaining launch details; architecture discussion complete

The major V1 behavior is decided. Do not restart a long sequence of product yes/no questions. Engineering can proceed with a fake broker and recorded provisional choices.

1. Select and pin one Ubuntu LTS, Python version, C++ toolchain and measured host profile before general packaging. These are engineering recommendations to document and test, not silently established compatibility claims.
2. Specify authorization intervals across overnight sessions, holidays and clock changes before unattended live use. Preserve the accepted hard expiry policy; never silently add a protection-only grace period.
3. Prove ownership recovery across overnight cash holdings, derivative expiry/settlement, broker adjustments and externally modified orders. Unsupported transitions remain visible blockers rather than guessed ownership. Human review may provide evidence but acknowledgment alone cannot clear attribution.
4. Choose history-cancellation partial-result retention, user-state quotas, risk-P&L freshness thresholds, shutdown-report failure behavior and other bounded defaults in implementation notes.
5. Verify broker commercial/regulatory requirements, authentication and API behavior; choose subscription price, heartbeat provider and customer support commitments before launch.

Tick overflow, unavailable risk P&L, storage-failure protective cancellation, aggregate positions, engine-only Square Off, ownership conflicts and user-only protection acknowledgment are resolved in this revision. No virtual-position settlement feature should be implemented.

### 18.2 Engineering work that does not need another product yes/no

Record design choices and evidence as implementation notes rather than asking the user to approve every helper or field. Outstanding work includes C++ standard/toolchain pinning, schemas and identifier scopes, SQLite transaction/checkpoint rules, exact decimal representation, Protobuf framing and compatibility, shared-memory publication/reclamation, no-lost-wakeup implementation, snapshot-to-event handoff, historical chunk indexing/leases, service ownership/fencing, privilege delegation, broker request budgets and release signing.

These details must be reviewed and tested; labeling them engineering work does not mean they are resolved. Particularly, production shared-memory synchronization and ambiguous broker command matching are correctness proofs, not UI preferences.

### 18.3 External launch gates

Current broker terms/approval model, market-data usage, authentication/static-IP conditions, allowed order types, endpoint limits and history completeness require official verification and integration evidence. Competitor credential forms and assumed advance notice are not proof. Until verified, the fake-broker implementation can proceed, but live promises and production trading cannot be certified. No live broker testing or credential access is authorized by this document update.

The original NautilusTrader review supplies architecture inspiration only: [architecture](https://nautilustrader.io/docs/latest/concepts/architecture/) and [adapters](https://nautilustrader.io/docs/latest/concepts/adapters/). No implementation or license dependency is selected. The Algotraders.ai example supports further product comparison, not a verified Indian broker permission model. This specification records product choices, not a current legal or API-compliance determination.

Technical references for selected mechanisms (not endorsements of unmeasured performance): [SQLite application use](https://www.sqlite.org/whentouse.html), [SQLite WAL](https://www.sqlite.org/wal.html), [Protobuf](https://protobuf.dev/overview/), and [Boost shared-memory concepts](https://www.boost.org/doc/libs/latest/doc/html/interprocess/sharedmemorybetweenprocesses.html). Selecting shared memory does not select Boost as the implementation library.

## 19. Implementation sequence and acceptance evidence

Do not build every screen first. Implement a thin complete workflow and prove failure behavior before broadening integrations.

| Stage | Deliverable | Acceptance evidence |
| --- | --- | --- |
| 1 — Contracts | IDs, instrument schema, capabilities, snapshots, commands, aggregate ownership invariants | Deterministic fixtures covering normalization without semantic substitution |
| 2 — Durable engine with fake broker | C++ state owner, SQLite journal, request keys, order lifecycle, polling/stream reconciliation | Fault injection around persistence/send/ack/fill; unknown outcome never silently retried |
| 3 — Worker and SDK | Isolated Python, read-only shared market data, UDS/Protobuf, sync/async SDK, saved state, crash supervisor | Same key cannot duplicate an order across worker restart; three-attempt and stable-period behavior verified |
| 4 — First broker | C++ adapter, host-side auth/account/capability checks, data, execution, periodic sync and rate budgets | Capability reports; rate-limit behavior; read-only and simulated checks before explicitly authorized live tests |
| 5 — Complete desktop/VPS workflow | Electron/React/TypeScript, systemd/C++ agent/CLI, scoped privileges, SSH controls, persistent modes/reports, dashboard feed | Lost SSH during deployment/Stop/Square Off recovers operation status; no second copy |
| 6 — Release/recovery/security | State migration, signed releases/read-only recovery, desktop compatibility updates, backups, secret separation | Failed migration leaves controls available; rollback cannot discard newer trading records |
| 7 — Second broker | Same SDK, independent adapter | Same strategy logic works where capabilities match; unsupported requirements fail explicitly |
| 8 — Product hardening | Licensing, alerts/heartbeat, onboarding, measured resource limits | Documented expiry behavior, outage reporting, storage pressure and restoration exercises |

Minimum meaningful scenario matrix:

1. Broker receives an order but reply is lost; engine restarts without duplicating it.
2. Partial fill arrives during cancellation; exit closes only the attributed remaining quantity.
3. Polling returns stale Working after a fill update; fills and state are not regressed blindly.
4. Two identical requests race; only one logical command is admitted.
5. New fills arrive during an aggregate exit; reservations and dispatch rechecks prevent over-close/reversal.
6. Engine-only Square Off leaves external symbols/orders untouched; mixed ownership is skipped and operation remains incomplete.
7. API limit/partial batch acceptance/rollback failure produces accurate subscription state and alerts.
8. Tick buffer overflow and reconnect backfill preserve cursors or explicitly report their limitations.
9. Worker memory termination triggers bounded restarts; hang alone does not trigger shutdown.
10. Credential expiry and reconnect reject stale new commands; reconciliation precedes resumption.
11. Disk pressure pauses optional logging; mandatory-write failure blocks exposure-increasing actions.
12. Strategy validation bypass does not bypass signatures, broker readiness, or execution controls.
13. Strategy migration or failed deploy leaves the engine/CLI reachable and trading stopped as required.
14. License expiry with an overnight position stops automated actions and reports manual responsibility accurately.
15. Restore older backup detects later broker activity and does not silently reconstruct unknown entry ownership.
16. Engine aggregate quantities/costs derive from verified fills, survive overnight/restarts and never silently absorb external account exposure.
17. A reader races publication or engine restart: no torn snapshot, obsolete mapping accepted as fresh, or lost wake-up; SDK cursor resets to new-generation oldest retained tick.
18. Heavy asynchronous history/data requests cannot exhaust reserved cancel/control capacity; BUSY versus unknown results never cause accidental fresh-key retries.
19. Backfill insertion preserves issued sequence cursors, never displaces live records, and never replaces newer latest values; buffer retention and retrieval progress remain distinct.
20. Historical pins and disk/RAM pressure produce WAITING_FOR_CAPACITY; confirmed worker exit releases its pins; live trading retains reserved resources.
21. Worker crash/reboot resumes eligible historical jobs by persistent key/checkpoint without duplicating jobs; explicit pauses/cancellations and Stop everything prevent unsolicited resumption.
22. Pause new entries cancels unfilled entries but still permits checked aggregate exits; Pause all suppresses automatic loss/crash order actions and requires explicit Square Off transition.
23. SSH disconnect during shutdown review leaves the command hold active, protections running as allowed, and report/operation accessible through CLI; cancellation cannot clear newly latched faults.
24. Stop everything with open exposure saves truthful reviewed/final reports and does not flatten implicitly; reboot cannot restart the engine until explicitly authorized.
25. Historical cache eviction does not delete protected trading records or preserved logs; completed job metadata never masquerades as guaranteed resident history.
26. Credential candidate belongs to a different account: reject rotation with exposure; same-account activation preserves existing orders and reconciles before new commands.
27. Invalid new credentials do not overwrite valid stored configuration; old configuration can still be marked unusable after external revocation.
28. Unverified trading access requires separate acknowledgment; a confirmed missing required permission never passes that acknowledgment or strategy-validation bypass.
29. Adapter incompatibility leaves manual broker management available; signed read-only recovery proves required state without placing orders or bypassing upgrade checks.
30. Known rate-limit rejection never later executes an ordinary strategy signal; Square Off waits across rate windows, reconciles uncertain results and survives an allowed engine restart.
31. Agent crash leaves healthy workloads running; recovery reattaches by verified identity; reused PID or uncertain ownership cannot trigger kill/duplicate launch.
32. systemd cannot bypass the three-restart budget, explicit modes or Stop everything; limited helper rejects arbitrary shell paths/commands and worker callers.
33. Desktop reconnect presents fresh snapshot first with coherent event handoff; replayed history does not duplicate alerts, while unresolved faults remain visible.
34. Desktop update waits for known-completed operations; incompatible versions cannot send trading/deploy commands; matching CLI guidance remains available.
35. Deployment/runtime subscription batches exceed host capacity: reject atomically, preserve existing buffers/subscriptions and alert without pretending broker permission proves capacity.
36. Heavy market bursts cannot silently corrupt execution state; execution-event overload blocks new strategy commands and recovers through broker reconciliation only when capacity and records permit.

### 19.1 Concrete implementation starting point

**Recommendation, not authorization to start coding in this document task:** build a Linux-only, fake-broker vertical slice first. The architecture is sufficiently defined to begin this slice without waiting for every dashboard or business choice.

Proposed modules: shared schemas/domain types; C++ engine state owner and SQLite journal; fake broker; Python SDK/worker harness; C++ control-agent/CLI harness. Add a minimal Electron view after the state/control contracts exist. Begin with socket command/trading-state flow; implement the selected shared-memory market path as a separate verified milestone, not a silent replacement of the agreed design.

First demonstrable flow: simulated tick publication → Python snapshot/read → keyed ENTRY command → durable admission → fake acknowledgment/partial fill → aggregate EXIT → consistent positions/P&L view. Inject a lost acknowledgment and restart at the persistence/send boundary. Show exactly which state is known, unknown and blocked.

Done criteria for this slice:

- Duplicate keyed requests map to one logical intent.
- The engine dispatches no normal order before required durable admission.
- Worker failure cannot corrupt engine state or bypass operator modes.
- Broker-unknown results never become automatic fresh submissions.
- Fake fills and engine aggregate balances satisfy ownership, deduplication and exit-reservation invariants.
- Operator controls and required diagnostics remain independent of strategy code.
- No real broker secrets, live order endpoints or product profitability claims.

Next implement shared-memory generations/coherent reads/wakeup and crash/overflow tests, then host supervision and one broker adapter behind the same contract. Licensing enforcement and signed distribution are gates before external live release even if mocked during isolated development. Performance budgets must come from measurements, not framework selection.

### 19.2 Additional acceptance scenarios for revision 0.4

37. Engine buys 100, external sell reduces broker net to 60: do not sell 100, adopt a guessed balance or report engine closure complete; alert/block the affected bucket.
38. Engine owns one instrument while another is only subscribed or externally held: Square Off touches only verified engine exposure/orders.
39. Unexplained engine-order modification triggers conflict; our own delayed modification acknowledgment does not falsely imply external ownership.
40. Unexpected stop-loss cancellation allows otherwise-valid exits, blocks new entries and survives restart. A strategy acknowledgment is rejected; user acknowledgment clears only this fault. Repeated cancellation requires a new acknowledgment.
41. Partial-exit workflow cancels conflicting engine protection and exposes replacement responsibility; it does not invent stop prices or cancel external protection.
42. Ordinary tick overflow auto-advances and reports exact skipped local range/count; reset reports a separate generation change without fabricating cross-generation loss.
43. Missing risk valuation blocks entries without falsely zeroing P&L; allowed exits continue. Storage failure separately rejects standalone protective cancellation and any non-reducing emergency action.
44. Broker net zero with missing fill-price/cost evidence displays Closed exposure but provisional/unavailable P&L; unresolved ownership still prevents claiming Square Off complete.
45. Broker externally cancels an engine order or expires/converts a contract: preserve evidence and surface unsupported accounting transitions rather than resetting the ledger.

This revision updates the accepted and superseded choices in place. No application/runtime tests or broker connections were performed for this document update. Use the companion `context.md` to begin the first fake-broker milestone; complete the external evidence and release gates before live use.
