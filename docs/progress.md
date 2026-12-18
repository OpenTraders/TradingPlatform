# Progress

Last updated: 2026-11-17

## State

Pre-alpha. Phase 1 (foundation) is done. Phase 2 (core engine against a deterministic fake
broker) is in progress: sub-phases 2a (contracts, domain rules, manual) and 2b (durable engine
core with the fake broker) are complete and verified (2026-11-16); 2c is partly done. There is
no real broker, no `tp-engine` executable, no socket dispatcher and no desktop UI yet.
Zerodha is Phase 3. Nothing trades for real. At `a09dbb7` there are 123 engine tests and 64
fake-broker tests (GoogleTest), passing in `gcc-release` and `clang-asan-ubsan`. Local shuffled
runs (`build/shuffle.sh`, `build/shuffle-fake.sh`, ignored helper scripts; seeds 1..20, both
presets) had 0 failures at `a09dbb7`. Task ids below are from the Phase 2 plan; `#n` are merged PRs.

## Implemented

### Phase 1 (IMPL-101..110, verified)

Repository and proprietary LICENSE; toolchain pins ([ADR-0001](decisions/0001-toolchain-baseline.md),
`packaging/dev/versions.env`: Ubuntu 26.04, C++23, GCC 15, Clang 21, CMake 4.2, Python 3.14,
Node 24, Electron 44); the dev container (`scripts/dev.sh`); protobuf schemas with the shared
protocol-compat vectors; CMake presets with clang-format/clang-tidy gates; the Python SDK
skeleton (uv, ruff, mypy strict, pytest); the Electron main process with a tested security
baseline; PR template, CODEOWNERS, `pre-push` hook and the PR-size gate (hard cap 500 changed
lines, warning above 300; excludes in `.github/pr-size-exclude.txt`). All checks run locally
only; see [ADR-0008](decisions/0008-local-only-ci.md). GitHub repository settings
(historical): ADR-0003, superseded by ADR-0008.

### Phase 2a: contracts, domain rules, manual

- ADR-0004 (durability, state, crash, controls; IMPL-201) #8, ADR-0005 (values, ids, protocol;
  IMPL-246) #9, manual skeleton and rule (IMPL-229) #7. Protos: orders (IMPL-208) #11; session,
  bus and control (IMPL-209) #12.
- `native/domain`: decimal (IMPL-202) #10; quantity, request keys and enums (IMPL-240)
  #13-#14; instruments, buckets and order validation (IMPL-203) #15-#16; purpose checks and
  full-position exits (IMPL-204) #31; order lifecycle (IMPL-205) #32; per-order cap
  (IMPL-230) #33; fill accounting (IMPL-231) #39; ambiguous explicit-exit rule (IMPL-247) #78;
  square-off planner (IMPL-217) #49, #50, #52, #53, #54, #67.

### Phase 2b: store, journal, fake broker, engine core

- Store: vendored SQLite 3.54.1 (IMPL-206) #24; `native/store` wrapper (IMPL-207) #25, #26, #28.
- Journal: schema v1, orders, actions, fills (IMPL-210) #40-#42; buckets, deployments,
  operations, events, load_all (IMPL-241) #79-#81. Adapter interface and `Clock` (IMPL-211)
  #43-#44.
- Fake broker: order book, fills, cancel, modify (IMPL-242) #82-#86; ticks and account
  positions (IMPL-243) #87-#88; order faults and resync (IMPL-212) #89; account-side faults
  (IMPL-245) #93-#94; durable state via `--fake-state` (IMPL-244) #99-#103.
- Engine: submit pipeline and event sink (IMPL-213) #90-#92; adapter results and recovery
  (IMPL-248) #95-#96; request-key idempotency, deadline to UNKNOWN (IMPL-232) #97-#98; broker
  events, fill dedup, overfill (IMPL-214) #104-#107; crash harness C1..C3 (IMPL-216)
  #108-#109; external fills and overfill to ambiguous (IMPL-233) #110-#112; broker positions
  and the settle rule (IMPL-250) #113-#115.

### Phase 2c (partly done)

- Engine: Start and Stop algo (IMPL-218) #117-#118; Cancel with deadline,
  `cancel_unconfirmed` and recovery (IMPL-215) #119-#123.
- IPC: framing (IMPL-219) #21-#23; socket server: listeners and send path (IMPL-220)
  #37-#38; handshake, roles, BUSY, backpressure (IMPL-253) #68-#70.
- Python SDK: values, enums, errors (IMPL-224) #18-#20; sans-IO session (IMPL-238) #34-#36;
  async client (IMPL-225) #55-#58, #60-#64, #66; sync client (IMPL-226) #71-#77.

## Pending

Order follows [roadmap.md](roadmap.md).

- Rest of 2c: C5 and full recovery tests (IMPL-235), Square off + stop and ambiguous
  explicit exits at the engine (IMPL-236, 249), keyed modify and modify deadline (IMPL-234,
  251), square-off step deadlines and resume (IMPL-252), then 2c verification.
- 2d: proto-to-domain mapping (IMPL-221), dispatcher (IMPL-254), `tp-engine` executable (IMPL-222, 255), `tpctl` commands
  (IMPL-223, 237), example, getting-started and e2e harness (IMPL-227), e2e scenarios
  (IMPL-239), Phase 2 close-out (IMPL-228).
- Then exhaustive end-to-end testing against the fake broker, then Phase 3 (Zerodha).

## Reproducible commands

| What | Command |
| --- | --- |
| Full local CI (build image + all jobs) | `scripts/dev.sh ci` |
| Same, without the host buildx plugin (Colima) | `TP_BUILDX="colima ssh -- docker buildx" scripts/dev.sh ci` |
| Build the dev image only | `scripts/dev.sh build` |
| One job | `scripts/dev.sh run scripts/ci/<job>.sh` (`schemas`, `cpp-gcc`, `cpp-sanitizers`, `cpp-lint`, `python`, `desktop`, `secrets`) |
| PR-size check (host-runnable: git + python3) | `TP_PR_BASE=origin/main scripts/ci/pr-size.sh` |
| amd64 parity check | `TP_PLATFORM=linux/amd64 scripts/dev.sh ci` (slow under emulation) |
| Install git hooks | `scripts/hooks/install.sh` |
| CLI version | `scripts/dev.sh run build/gcc-release/native/cli/tpctl --version` (after `cpp-gcc`) |

`scripts/dev.sh ci` runs `scripts/ci/run-all.sh`: toolchain-report, schemas, cpp-gcc,
cpp-sanitizers, cpp-lint, python, desktop, secrets, and pr-size (only with `TP_PR_BASE`).
Measured in Phase 1 on Apple Silicon (Colima 4 CPU / 8 GiB, native arm64): a cold image build
about 11 minutes, a cached rebuild about 2 s.

## Known limitations

- amd64 parity (`TP_PLATFORM=linux/amd64`) has not been run locally.
- Right after a host-side `git checkout`, Colima's file mount occasionally served a stale file
  to the container ("file is shorter than expected"); re-running the job fixed it.
- `*.tsv` is excluded from the PR-size count at any depth, which is broader than test fixtures.
- The host Docker CLI has no `buildx` plugin; use `TP_BUILDX` as above or install
  `docker-buildx` (Homebrew).
- Apt package patch versions float inside the pinned base image. The drift check enforces major
  (or major.minor) pins only.

## Next task

Finish the rest of Phase 2c (IMPL-235, 236, 249, 234, 252, 251, then 2c verification), in plan order, each as pull requests of at most 500
changed lines.
