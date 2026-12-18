#include "tp/store/db.hpp"

#include "tp/ipc/fd.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <fcntl.h>
#include <limits>
#include <span>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <system_error>
#include <utility>

namespace tp::store {
namespace {

[[nodiscard]] DbError make_error(DbErrorKind kind, int code, std::string message) {
  return {.kind = kind, .code = code, .message = std::move(message)};
}

// rc is what the call returned. The connection's extended code and message are used when they
// describe rc; some failures (SQLITE_MISUSE from a null pointer) never reach the connection.
[[nodiscard]] DbError sqlite_error(sqlite3 *db, int rc) {
  const auto kind = (rc & 0xff) == SQLITE_BUSY ? DbErrorKind::busy : DbErrorKind::sqlite;
  const int extended = sqlite3_extended_errcode(db);
  if ((extended & 0xff) != (rc & 0xff)) {
    return make_error(kind, rc, sqlite3_errstr(rc));
  }
  return make_error(kind, extended, sqlite3_errmsg(db));
}

// True if a write statement has been stepped but not to done or reset (see Transaction).
[[nodiscard]] bool has_unfinished_write(sqlite3 *db) noexcept {
  for (sqlite3_stmt *stmt = sqlite3_next_stmt(db, nullptr); stmt != nullptr;
       stmt = sqlite3_next_stmt(db, stmt)) {
    if (sqlite3_stmt_busy(stmt) != 0 && sqlite3_stmt_readonly(stmt) == 0) {
      return true;
    }
  }
  return false;
}

// Read-only pragmas a step may run; ADD COLUMN on a STRICT table or with a CHECK runs quick_check.
constexpr std::array<const char *, 10> readonly_pragmas{
    "quick_check", "integrity_check", "table_info",  "table_xinfo",      "table_list",
    "index_list",  "index_info",      "index_xinfo", "foreign_key_list", "foreign_key_check"};

// The authorizer for a migration step: it must not end, nest or widen the transaction, nor
// change a pragma open() verified (migrate() owns foreign_keys). SQLite keeps a pragma's case.
int migration_authorizer(void * /*unused*/, int action, const char *name, const char * /*unused*/,
                         const char * /*unused*/, const char * /*unused*/) {
  if (action == SQLITE_PRAGMA) {
    const auto is = [name](const char *allowed) { return sqlite3_stricmp(allowed, name) == 0; };
    return name != nullptr && std::ranges::any_of(readonly_pragmas, is) ? SQLITE_OK : SQLITE_DENY;
  }
  return action == SQLITE_TRANSACTION || action == SQLITE_ATTACH || action == SQLITE_DETACH
             ? SQLITE_DENY
             : SQLITE_OK;
}

// NOLINTNEXTLINE: SQLITE_TRANSIENT is a C cast of -1 to a destructor pointer
const sqlite3_destructor_type transient = SQLITE_TRANSIENT;

[[nodiscard]] DbError errno_error(DbErrorKind kind, int err, const std::string &what) {
  return make_error(kind, err, what + ": " + std::generic_category().message(err));
}

constexpr int open_flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOFOLLOW;

// Prepares sql and steps to its first row; no row (SQLITE_DONE) is an error.
[[nodiscard]] Result<Statement> first_row(Db &db, const std::string &sql) {
  auto stmt = db.prepare(sql);
  if (!stmt) {
    return stmt;
  }
  auto row = stmt->step();
  if (!row) {
    return std::unexpected(std::move(row.error()));
  }
  if (!*row) {
    return std::unexpected(make_error(DbErrorKind::sqlite, SQLITE_DONE, "no row: " + sql));
  }
  return stmt;
}

using Setting = std::pair<std::string_view, std::string_view>; // a pragma's name and value

// Sets the pragma and checks it reads back as its value.
[[nodiscard]] Result<void> set_pragma(Db &db, const Setting &setting) {
  const auto &[name, value] = setting;
  const std::string sql = "PRAGMA " + std::string{name};
  return db.exec(sql + " = " + std::string{value})
      .and_then([&] { return db.pragma(name); })
      .and_then([&](const std::string &got) -> Result<void> {
        if (got != value) {
          return std::unexpected(make_error(DbErrorKind::pragma_mismatch, 0, sql + " is " + got));
        }
        return {};
      });
}

// PRAGMA foreign_key_check returns one row per violation.
[[nodiscard]] Result<void> no_foreign_key_violations(Db &db) {
  auto stmt = db.prepare("PRAGMA foreign_key_check");
  auto row = stmt.and_then([](Statement &check) { return check.step(); });
  if (!row) {
    return std::unexpected(std::move(row.error()));
  }
  if (*row) {
    return std::unexpected(make_error(DbErrorKind::sqlite, SQLITE_CONSTRAINT_FOREIGNKEY,
                                      "foreign key violation in " + std::string{stmt->text(0)}));
  }
  return {};
}

constexpr std::array<std::pair<std::string_view, std::string_view>, 4> pragmas{
    {{"journal_mode", "wal"},
     {"synchronous", "2"},
     {"foreign_keys", "1"},
     {"journal_size_limit", "67108864"}}};

} // namespace

std::string_view to_string(DbErrorKind kind) noexcept {
  switch (kind) {
  case DbErrorKind::locked:
    return "locked";
  case DbErrorKind::io:
    return "io";
  case DbErrorKind::sqlite:
    return "sqlite";
  case DbErrorKind::pragma_mismatch:
    return "pragma_mismatch";
  case DbErrorKind::busy:
    return "busy";
  case DbErrorKind::schema_unknown:
    return "schema_unknown";
  }
  std::unreachable();
}

void StmtFinalizer::operator()(sqlite3_stmt *stmt) const noexcept {
  static_cast<void>(sqlite3_finalize(stmt));
}

void DbCloser::operator()(sqlite3 *db) const noexcept {
  if (sqlite3_next_stmt(db, nullptr) != nullptr) {
    static_cast<void>(std::fputs("tp::store: Db closed with a live Statement\n", stderr));
    std::abort();
  }
  static_cast<void>(sqlite3_close_v2(db));
}

DbError Statement::fail(int rc) const { return sqlite_error(sqlite3_db_handle(stmt_.get()), rc); }

Result<void> Statement::check(int rc) const {
  if (rc != SQLITE_OK) {
    return std::unexpected(fail(rc));
  }
  return {};
}

Result<void> Statement::bind(int index, std::int64_t value) {
  return check(sqlite3_bind_int64(stmt_.get(), index, value));
}

Result<void> Statement::bind(int index, std::string_view text) {
  // A null pointer would bind NULL, and an empty string_view may have one.
  const char *data = text.empty() ? "" : text.data();
  return check(sqlite3_bind_text64(stmt_.get(), index, data, text.size(), transient, SQLITE_UTF8));
}

Result<void> Statement::bind(int index, std::span<const std::byte> blob) {
  static constexpr std::byte none{}; // a non-null pointer for an empty blob, as for text
  const void *data = blob.empty() ? &none : blob.data();
  return check(sqlite3_bind_blob64(stmt_.get(), index, data, blob.size(), transient));
}

Result<void> Statement::bind_null(int index) {
  return check(sqlite3_bind_null(stmt_.get(), index));
}

Result<bool> Statement::step() {
  const int rc = sqlite3_step(stmt_.get());
  if (rc == SQLITE_ROW || rc == SQLITE_DONE) {
    return rc == SQLITE_ROW;
  }
  return std::unexpected(fail(rc));
}

void Statement::reset() noexcept { static_cast<void>(sqlite3_reset(stmt_.get())); }

void Statement::clear_bindings() noexcept {
  static_cast<void>(sqlite3_clear_bindings(stmt_.get()));
}

bool Statement::is_null(int column) const noexcept {
  return sqlite3_column_type(stmt_.get(), column) == SQLITE_NULL;
}

std::int64_t Statement::int64(int column) const noexcept {
  return sqlite3_column_int64(stmt_.get(), column);
}

std::string_view Statement::text(int column) const noexcept {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): SQLite text is UTF-8 bytes
  const auto *data = reinterpret_cast<const char *>(sqlite3_column_text(stmt_.get(), column));
  const auto size = static_cast<std::size_t>(sqlite3_column_bytes(stmt_.get(), column));
  return data != nullptr ? std::string_view{data, size} : std::string_view{};
}

std::span<const std::byte> Statement::blob(int column) const noexcept {
  const auto *data = static_cast<const std::byte *>(sqlite3_column_blob(stmt_.get(), column));
  const auto size = static_cast<std::size_t>(sqlite3_column_bytes(stmt_.get(), column));
  return data != nullptr ? std::span{data, size} : std::span<const std::byte>{};
}

Transaction::~Transaction() {
  if (db_ == nullptr) {
    return;
  }
  if (sqlite3_get_autocommit(db_) == 0 &&
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK) {
    static_cast<void>(std::fputs("tp::store: Transaction rollback failed\n", stderr));
    std::abort();
  }
}

Result<void> Transaction::commit() && {
  if (db_ == nullptr) {
    return std::unexpected(make_error(DbErrorKind::sqlite, SQLITE_MISUSE, "no transaction"));
  }
  if (has_unfinished_write(db_)) { // the transaction stays open
    return std::unexpected(
        make_error(DbErrorKind::sqlite, SQLITE_MISUSE, "a write statement is unfinished"));
  }
  if (const int rc = sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr); rc != SQLITE_OK) {
    DbError error = sqlite_error(db_, rc);
    if (sqlite3_get_autocommit(db_) != 0) {
      db_ = nullptr; // ended anyway: the destructor must not roll back a later transaction
    }
    return std::unexpected(std::move(error));
  }
  db_ = nullptr;
  return {};
}

Result<Db> Db::open(const std::string &path) {
  Db db;
  const std::string lock_path = path + ".lock";
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  db.lock_ = ipc::Fd{::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600)};
  if (!db.lock_.valid()) {
    const int err = errno;
    return std::unexpected(errno_error(DbErrorKind::io, err, "open " + lock_path));
  }
  if (::flock(db.lock_.get(), LOCK_EX | LOCK_NB) != 0) {
    const int err = errno;
    const auto kind = err == EWOULDBLOCK ? DbErrorKind::locked : DbErrorKind::io;
    return std::unexpected(errno_error(kind, err, "flock " + lock_path));
  }
  sqlite3 *raw = nullptr;
  const int rc = sqlite3_open_v2(path.c_str(), &raw, open_flags, nullptr);
  db.db_.reset(raw); // a handle is returned even on failure and must be closed
  if (rc != SQLITE_OK) {
    return std::unexpected(sqlite_error(raw, rc));
  }
  for (const Setting &setting : pragmas) {
    if (auto set = set_pragma(db, setting); !set) {
      return std::unexpected(std::move(set.error()));
    }
  }
  return db;
}

Result<Statement> Db::prepare(std::string_view sql) {
  if (sql.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return std::unexpected(make_error(DbErrorKind::sqlite, SQLITE_TOOBIG, "statement too long"));
  }
  if (sql.find('\0') != std::string_view::npos) { // SQLite would stop parsing at the NUL
    return std::unexpected(make_error(DbErrorKind::sqlite, SQLITE_MISUSE, "NUL in statement"));
  }
  sqlite3_stmt *raw = nullptr;
  const char *tail = nullptr;
  const int rc =
      sqlite3_prepare_v2(db_.get(), sql.data(), static_cast<int>(sql.size()), &raw, &tail);
  if (rc != SQLITE_OK) {
    return std::unexpected(sqlite_error(db_.get(), rc)); // raw is null on failure
  }
  Statement stmt{raw};
  // The rest must hold no statement: only whitespace, ';' and comments, which prepare to null.
  const auto rest = static_cast<int>(sql.size()) - static_cast<int>(tail - sql.data());
  sqlite3_stmt *extra = nullptr;
  const int extra_rc = sqlite3_prepare_v2(db_.get(), tail, rest, &extra, nullptr);
  static_cast<void>(sqlite3_finalize(extra));
  if (raw == nullptr || extra_rc != SQLITE_OK || extra != nullptr) {
    const char *why = extra_rc != SQLITE_OK ? sqlite3_errmsg(db_.get()) : "more than one";
    return std::unexpected(make_error(DbErrorKind::sqlite, SQLITE_MISUSE,
                                      "prepare needs exactly one statement (" + std::string{why} +
                                          "): " + std::string{sql}));
  }
  return stmt;
}

Result<void> Db::exec(const std::string &sql) {
  if (sql.find('\0') != std::string::npos) { // as in prepare
    return std::unexpected(make_error(DbErrorKind::sqlite, SQLITE_MISUSE, "NUL in statement"));
  }
  if (const int rc = sqlite3_exec(db_.get(), sql.c_str(), nullptr, nullptr, nullptr);
      rc != SQLITE_OK) {
    return std::unexpected(sqlite_error(db_.get(), rc));
  }
  return {};
}

Result<std::string> Db::pragma(std::string_view name) {
  return first_row(*this, "PRAGMA " + std::string{name}).transform([](const Statement &stmt) {
    return std::string{stmt.text(0)};
  });
}

Result<std::int64_t> Db::user_version() {
  return first_row(*this, "PRAGMA user_version").transform([](const Statement &stmt) {
    return stmt.int64(0);
  });
}

bool Db::autocommit() const noexcept { return sqlite3_get_autocommit(db_.get()) != 0; }

Result<Transaction> Db::begin() {
  if (!autocommit()) {
    return std::unexpected(
        make_error(DbErrorKind::sqlite, SQLITE_MISUSE, "a transaction is already open"));
  }
  return exec("BEGIN IMMEDIATE").transform([this] { return Transaction{db_.get()}; });
}

Result<void> Db::migrate_step(std::string_view sql, std::int64_t version) {
  return begin().and_then([&](Transaction tx) {
    const std::string step{sql}; // allocated first: a throw must not leave the authorizer set
    static_cast<void>(sqlite3_set_authorizer(db_.get(), migration_authorizer, nullptr));
    auto applied = exec(step);
    static_cast<void>(sqlite3_set_authorizer(db_.get(), nullptr, nullptr));
    return applied
        .and_then([&] { return exec("PRAGMA user_version = " + std::to_string(version)); })
        .and_then([this] { return no_foreign_key_violations(*this); })
        .and_then([&tx] { return std::move(tx).commit(); }); // on error, tx rolls back
  });
}

Result<void> Db::migrate(std::span<const std::string_view> migrations) {
  if (!autocommit()) { // as in begin(); foreign_keys cannot change inside a transaction
    return std::unexpected(
        make_error(DbErrorKind::sqlite, SQLITE_MISUSE, "a transaction is already open"));
  }
  auto version = user_version();
  if (!version) {
    return std::unexpected(std::move(version.error()));
  }
  const auto known = static_cast<std::int64_t>(migrations.size());
  if (*version < 0 || *version > known) {
    return std::unexpected(make_error(DbErrorKind::schema_unknown, 0,
                                      "user_version " + std::to_string(*version) +
                                          " is outside 0.." + std::to_string(known)));
  }
  auto applied = set_pragma(*this, {"foreign_keys", "0"});
  for (std::int64_t next = *version + 1; applied && next <= known; ++next) {
    applied = migrate_step(migrations[static_cast<std::size_t>(next - 1)], next);
  }
  // Restored on every path; failing to restore is the worse error.
  auto restored = set_pragma(*this, {"foreign_keys", "1"});
  return restored ? applied : restored;
}

} // namespace tp::store
