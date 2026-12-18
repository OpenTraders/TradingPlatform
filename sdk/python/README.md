# tradingplatform-sdk (Python)

Python SDK for user strategies (pre-alpha); how to use it is in the user manual,
[docs/user-manual/sdk.md](../../docs/user-manual/sdk.md). Import name `tradingplatform` and
distribution name `tradingplatform-sdk` are provisional.

- Python 3.14 (`requires-python >=3.14,<3.15`, ADR-0001), dependencies locked in `uv.lock`.
- Protobuf bindings are generated into `src/tradingplatform/_proto/` (git-ignored) by
  `scripts/gen-proto.sh python sdk/python/src/tradingplatform/_proto`.
- Checks (run inside the dev container): `scripts/dev.sh run scripts/ci/python.sh`
  (ruff check, ruff format --check, mypy --strict, pytest).
