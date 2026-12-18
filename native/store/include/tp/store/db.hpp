#pragma once

#include "tp/ipc/fd.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

struct sqlite3;
struct sqlite3_stmt;

namespace tp::store {

enum class DbErrorKind : std::uint8_t {
  locked,          // another process holds <path>.lock (a second engine)
  io,              // the lock file could not be opened or locked
  sqlite,          // an SQLite call failed
  pragma_mismatch, // a pragma read back a value other than the one set (ADR-0004)
  busy,            // SQLITE_BUSY*: another connection holds a lock; a fatal fault, never retried
  schema_unknown,  // user_version is negative or newer than the migrations this build knows
};
[[nodiscard]] std::string_view to_string(DbErrorKind kind) noexcept;

struct DbError {
  DbErrorKind kind = DbErrorKind::sqlite;
  int code = 0; // SQLite extended result code, or errno for locked and io
  std::string message;
};

template <typename T> using Result = std::expected<T, DbError>;

struct StmtFinalizer {
  void operator()(sqlite3_stmt *stmt) const noexcept;
};
// Closing rolls back an open transaction; nothing is ever committed implicitly. Aborts if a
// Statement is still alive: close_v2 would keep a zombie connection past the flock's release.
struct DbCloser {
  void operator()(sqlite3 *db) const noexcept;
};

// A prepared statement, made only by Db::prepare; must not outlive its Db. Bind indexes start
// at 1, columns at 0. Column views stay valid until the next step, reset or destruction; read
// each column through only one of text() and blob(), as a conversion can invalidate the other.
// Step to done or reset promptly: a statement at a row holds a read snapshot, which stops WAL
// checkpoints, and an unfinished non-readonly one (e.g. INSERT ... RETURNING) blocks commit().
class Statement {
public:
  [[nodiscard]] Result<void> bind(int index, std::int64_t value);
  [[nodiscard]] Result<void> bind(int index, std::string_view text);           // copied
  [[nodiscard]] Result<void> bind(int index, std::span<const std::byte> blob); // copied
  [[nodiscard]] Result<void> bind_null(int index);
  // True when a row is ready, false when the statement is done.
  [[nodiscard]] Result<bool> step();
  // Rewinds for another step, keeping the bindings. sqlite3_reset would only repeat the
  // last step's error, which step() already returned.
  void reset() noexcept;
  void clear_bindings() noexcept; // every parameter back to NULL

  [[nodiscard]] bool is_null(int column) const noexcept;
  [[nodiscard]] std::int64_t int64(int column) const noexcept;
  [[nodiscard]] std::string_view text(int column) const noexcept;
  [[nodiscard]] std::span<const std::byte> blob(int column) const noexcept;

private:
  friend class Db;
  explicit Statement(sqlite3_stmt *stmt) noexcept : stmt_(stmt) {}
  [[nodiscard]] DbError fail(int rc) const;
  [[nodiscard]] Result<void> check(int rc) const;
  std::unique_ptr<sqlite3_stmt, StmtFinalizer> stmt_;
};

// BEGIN IMMEDIATE ... COMMIT, made only by Db::begin. It must not outlive its Db, and nothing may
// end its transaction through exec(). Commit is explicit: the destructor only rolls back
// (IMPL-216 simulates a crash by dropping objects). commit() fails with SQLITE_MISUSE while a
// non-readonly statement is stepped but not done or reset: COMMIT would fail with BUSY, and a
// reset by commit() would let the next step re-run the write. Readers keep their place. A commit
// failing with MISUSE, kind busy or a constraint code leaves the transaction open: reset and
// retry, or let the destructor roll back. Any other failure (IOERR, FULL, NOMEM, CORRUPT) has an
// unknown outcome: SQLite may have rolled back, and in WAL a commit whose sync failed can
// reappear after recovery. It is a fatal engine fault, resolved by ADR-0004 restart recovery.
class Transaction {
public:
  Transaction(Transaction &&other) noexcept : db_(std::exchange(other.db_, nullptr)) {}
  Transaction &operator=(Transaction &&) = delete;
  Transaction(const Transaction &) = delete;
  Transaction &operator=(const Transaction &) = delete;
  ~Transaction(); // aborts if ROLLBACK fails: later writes would join the open transaction

  [[nodiscard]] Result<void> commit() &&;

private:
  friend class Db;
  explicit Transaction(sqlite3 *db) noexcept : db_(db) {}
  sqlite3 *db_ = nullptr; // null once moved from, committed, or ended by a failed commit
};

// The engine's single writer (ADR-0004). open() flocks <path>.lock for the Db's lifetime, then
// verifies journal_mode=wal, synchronous=2, foreign_keys=1 and journal_size_limit=67108864.
// busy_timeout stays 0: the flock makes this the only writer, and a stall would block the loop.
class Db {
public:
  [[nodiscard]] static Result<Db> open(const std::string &path);

  // Exactly one statement; anything after it but whitespace, ';' and comments is an error.
  [[nodiscard]] Result<Statement> prepare(std::string_view sql);

  // Several statements allowed; on error, earlier ones stay applied and a BEGIN in sql stays open.
  // A NUL in sql is an error (SQLITE_MISUSE).
  [[nodiscard]] Result<void> exec(const std::string &sql);
  // The first column of "PRAGMA <name>" as text; name is a trusted identifier.
  [[nodiscard]] Result<std::string> pragma(std::string_view name);
  [[nodiscard]] Result<std::int64_t> user_version();
  // False while a transaction is open, whether from begin() or a BEGIN passed to exec().
  [[nodiscard]] bool autocommit() const noexcept;
  // Fails with SQLITE_MISUSE if a transaction is already open: transactions do not nest.
  [[nodiscard]] Result<Transaction> begin();
  // migrations[i] upgrades user_version i to i + 1. Each pending step runs in one transaction
  // with its user_version bump, following SQLite's schema-change procedure: foreign_keys off
  // (then back on and verified), PRAGMA foreign_key_check before COMMIT. Transaction control and
  // ATTACH/DETACH and all but read-only pragmas (quick_check, table_info, ...) in a step fail
  // with SQLITE_AUTH. A user_version outside 0..migrations.size() is refused as schema_unknown,
  // an open transaction as SQLITE_MISUSE.
  // Any error is fatal: drop the Db (a failed restore can leave foreign_keys off).
  [[nodiscard]] Result<void> migrate(std::span<const std::string_view> migrations);

private:
  Db() = default;
  [[nodiscard]] Result<void> migrate_step(std::string_view sql, std::int64_t version);
  ipc::Fd lock_; // declared first so it is released after the connection closes
  std::unique_ptr<sqlite3, DbCloser> db_;
};

} // namespace tp::store
