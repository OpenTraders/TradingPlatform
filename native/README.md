# native/

C++23 components, built with CMake presets from the repository root inside the dev container
(`scripts/dev.sh run scripts/ci/cpp-gcc.sh`). Building directly on macOS is **not** supported:
the container is the one supported build environment (ADR-0001, ADR-0002).

## Module map

| Module | Status | Contents |
| --- | --- | --- |
| `proto/` | exists | `tp_proto`: C++ generated at build time from `schemas/` with the pinned protoc |
| `domain/` | exists | `tp_domain`: pure domain rules: protocol compatibility, decimal, quantity, ids and request keys, instruments and buckets, order validation, purpose checks, order lifecycle, per-order cap, fill accounting, ambiguity rule, square-off planner (vectors in `tests/vectors/`) |
| `store/` | exists | `tp_store`: thin SQLite wrapper (`Db`, statements, transactions, migrations) |
| `ipc/` | exists | `tp_ipc`: length-prefixed frames, RAII `Fd`, the outbound queue and non-blocking Unix socket helpers; `tp_ipc_server`: the socket server (listeners, handshake, roles, BUSY, backpressure) (ADR-0005) |
| `cli/` | exists | `tpctl`: command-line tool; today only `tpctl --version` (build and protocol versions) |
| `engine/` | exists | `tp_engine`: the journal (SQLite schema v1, ADR-0004) and the engine core: submit, adapter results, request-key idempotency and UNKNOWN, broker events, recovery, Start/Stop algo, cancel with deadline. No `tp-engine` executable or dispatcher yet |
| `adapters/api/` | exists | `tp_adapters_api` (header-only): the asynchronous `BrokerAdapter` contract, its events, and the engine's `Clock` (`ManualClock` in tests, `SystemClock`) (ADR-0004) |
| `adapters/fake/` | exists | `tp_adapters_fake`: deterministic fake broker (order book, ticks, positions, order and account faults, durable state in a state file; the `--fake-state` flag arrives with `tp-engine`) |
| `testing/` | exists | `tp_testing` (header-only, test executables only): shared GoogleTest fixtures, e.g. `TempDirTest` |
| `adapters/zerodha/` | Phase 3 | Kite Connect adapter |
| `agent/` | deferred | control agent (later release, see docs/roadmap.md) |

Directories are created when they get real code; there are no placeholder directories.

## Presets

| Preset | Compiler | Purpose |
| --- | --- | --- |
| `gcc-release` | GCC 15 | Release build + tests (CI job `cpp-gcc`) |
| `clang-asan-ubsan` | Clang 21 | Debug + AddressSanitizer + UndefinedBehaviorSanitizer (CI job `cpp-sanitizers`) |
| `clang-tidy` | Clang 21 | Debug build running clang-tidy on every TU (CI job `cpp-lint`) |
