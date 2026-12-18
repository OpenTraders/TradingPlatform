# SQLite (vendored)

The unmodified SQLite amalgamation (`sqlite3.c`, `sqlite3.h`, public domain), built by
[`CMakeLists.txt`](CMakeLists.txt) as the static library `tp_sqlite`. It is vendored so the
engine fixes its own compile options instead of using the host SQLite; the options and why are in
[ADR-0004](../../docs/decisions/0004-engine-durability-and-order-state.md) ("Storage"). The version
and the zip's SHA3-256 are pinned in [`versions.env`](../../packaging/dev/versions.env).

## Re-vendoring

1. Update `SQLITE_VERSION` and `SQLITE_AMALGAMATION_SHA3_256` in `versions.env` from
   https://sqlite.org/download.html (this rebuilds the dev image).
2. Run `scripts/vendor-sqlite.sh`, with `SQLITE_YEAR=<yyyy>` if the release is not under `2026/`.
   It verifies the hash before touching this directory and fails on a mismatch.
3. Update the version expected by `native/store/tests/sqlite_smoke_test.cpp`.
