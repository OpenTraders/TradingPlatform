# TradingPlatform

A desktop-managed, customer-hosted algorithmic trading platform for individual Indian traders.
Users write strategy logic in Python; a C++ engine running on the user's own Linux VPS handles
broker connectivity, order lifecycle and persistence, and an Electron desktop app deploys and
operates it over SSH. The first release is a Zerodha-only free beta (see
[docs/roadmap.md](docs/roadmap.md)).

**Status: 🚧 Work in progress (pre-alpha).** Under active development; APIs and file formats will change. The engine core runs only against a fake broker; there is no real broker
and no desktop UI yet, and nothing trades.

> **History note:** this project was converted to a public, open-source (MIT) project from a previous
> private repository. The public history starts at that conversion; earlier commits, issues and pull
> requests are not included.

## Documents

- [context.md](context.md): compact implementation brief
- [trading-platform-v1-architecture_FINAL.md](trading-platform-v1-architecture_FINAL.md): full architecture specification (long-term target)
- [docs/roadmap.md](docs/roadmap.md): first-release scope (overrides the spec for that release)
- [docs/progress.md](docs/progress.md): what is implemented, pending and how to reproduce it
- [docs/user-manual/](docs/user-manual/): user manual for strategy authors and operators
- [docs/decisions/](docs/decisions/): architecture decision records (ADRs)

## Development

All builds and checks run inside one Linux dev container (Ubuntu 26.04, toolchain pinned in
[packaging/dev/versions.env](packaging/dev/versions.env), rationale in
[ADR-0001](docs/decisions/0001-toolchain-baseline.md)). Building natively on macOS is not supported.

Prerequisites: Docker with BuildKit (`docker buildx`). On macOS, Colima works with at least
4 CPUs and 8 GiB memory (`colima start --cpu 4 --memory 8`) and the `docker-buildx` plugin
(`brew install docker-buildx`, then follow the brew caveats). Without the plugin, any buildx
binary can be used via `TP_BUILDX`, for example `TP_BUILDX="colima ssh -- docker buildx"`.

**Reproduce CI locally (the one documented command):**

```sh
scripts/dev.sh ci
```

This builds the image and runs `scripts/ci/run-all.sh`, which runs the `scripts/ci/<job>.sh` jobs.
CI is local only; there is no GitHub Actions ([ADR-0008](docs/decisions/0008-local-only-ci.md)).
Other subcommands:

```sh
scripts/dev.sh build                          # build tp-dev:local
scripts/dev.sh run scripts/ci/cpp-gcc.sh      # run one CI job
scripts/dev.sh shell                          # interactive shell, repo mounted at /work
```

The first image build compiles Abseil, Protobuf and GoogleTest from source (about 11 minutes, about 9
without the ASan-instrumented dependency set, on a 4-CPU Apple Silicon Colima VM); later builds reuse the cached layers. On Apple Silicon the
image builds natively for arm64. To check amd64 parity use
`TP_PLATFORM=linux/amd64 scripts/dev.sh ci` (much slower under emulation).

Install the repository's git hooks once per clone: `scripts/hooks/install.sh`
(see [CONTRIBUTING.md](CONTRIBUTING.md)).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md). Outside contributors are welcome: fork, branch and open a PR.

## License

[MIT](LICENSE)
