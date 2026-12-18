# Protobuf schemas

Single source of the wire contracts shared by the C++ engine/CLI and the Python SDK
(spec §2.2). C++ and Python code is generated from these files at build time with the pinned
`protoc` (see [ADR-0001](../docs/decisions/0001-toolchain-baseline.md)) via
[`scripts/gen-proto.sh`](../scripts/gen-proto.sh). **Generated code is never committed**;
`scripts/ci/schemas.sh` fails if it is.

## Rules

- Layout: `schemas/tp/v<major>/<name>.proto`, `package tp.v<major>;`.
- Files use `edition = "2023"`. Protobuf 36.2 `protoc` and the 7.36.2 Python runtime both
  support it (checked by `scripts/ci/schemas.sh`, which imports and round-trips the generated
  Python module).
- Never reuse or renumber a field. When removing a field, add `reserved <number>;` and
  `reserved "<name>";`.
- Backward-compatible additions bump the protocol **minor**; anything else needs a new major
  (`tp.v2`). Peers decide compatibility with `ProtocolVersion`: compatible only if both majors
  are equal and non-zero (rule recorded in ADR-0002, implemented in `native/domain`
  and `sdk/python`, and pinned by the shared vectors in `tests/vectors/protocol_compat.tsv`).

## Check

```sh
scripts/dev.sh run scripts/ci/schemas.sh
```
