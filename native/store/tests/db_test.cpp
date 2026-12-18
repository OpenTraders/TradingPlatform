#include "tp/store/db.hpp"
#include "tp/testing/temp_dir.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <span>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace {

using namespace tp::store;

// The first column of sql's first row via a plain read-only connection (no pragmas set).
[[nodiscard]] std::string raw_text(const std::string &path, const char *sql) {
  sqlite3 *db = nullptr;
  sqlite3_stmt *stmt = nullptr;
  std::string out; // stays empty on error
  if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
      sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK &&
      sqlite3_step(stmt) == SQLITE_ROW) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): SQLite text is UTF-8 bytes
    out = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
  }
  sqlite3_finalize(stmt);
  sqlite3_close(db);
  return out;
}

class DbTest : public tp::test::TempDirTest {
protected:
  [[nodiscard]] std::string path() const { return dir() + "/engine.db"; }
  template <typename Body> void with_db(Body body) const {
    auto db = Db::open(path());
    if (!db) {
      FAIL() << db.error().message;
    }
    body(*db);
  }
};

TEST_F(DbTest, PragmasAreSetAndReadBack) {
  with_db([](Db &db) {
    for (const auto &[name, value] :
         {std::pair{"journal_mode", "wal"}, std::pair{"synchronous", "2"},
          std::pair{"foreign_keys", "1"}, std::pair{"journal_size_limit", "67108864"}}) {
      EXPECT_EQ(db.pragma(name).value_or("?"), value) << name;
    }
    EXPECT_EQ(db.user_version().value_or(-1), 0);
    EXPECT_TRUE(db.exec("PRAGMA user_version = 7") && db.user_version() == 7);
  });
}

TEST_F(DbTest, WalPersistsAfterClose) {
  ASSERT_TRUE(Db::open(path()).has_value());
  EXPECT_EQ(raw_text(path(), "PRAGMA journal_mode"), "wal");
}

TEST_F(DbTest, SecondWriterRefused) {
  {
    const auto first = Db::open(path());
    ASSERT_TRUE(first.has_value());
    // flock is per open file description, so a second open in this process is refused too.
    const auto second = Db::open(path());
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error().kind, DbErrorKind::locked);
    EXPECT_EQ(second.error().code, EWOULDBLOCK);
  }
  EXPECT_TRUE(Db::open(path()).has_value()); // released with the first Db
}

TEST_F(DbTest, ErrorsCarryExtendedCode) {
  with_db([](Db &db) {
    ASSERT_TRUE(db.exec("CREATE TABLE k(i INTEGER PRIMARY KEY) STRICT; INSERT INTO k VALUES (1)"));
    const auto duplicate = db.exec("INSERT INTO k VALUES (1)");
    ASSERT_FALSE(duplicate);
    EXPECT_EQ(duplicate.error().kind, DbErrorKind::sqlite);
    EXPECT_EQ(duplicate.error().code, SQLITE_CONSTRAINT_PRIMARYKEY); // not SQLITE_CONSTRAINT
  });
}

TEST_F(DbTest, UncommittedAbsentAfterReopen) {
  with_db([](Db &db) {
    ASSERT_TRUE(db.exec("CREATE TABLE t(x INTEGER) STRICT; INSERT INTO t VALUES (1)"));
    // Left open when the Db is dropped, as in a crash mid-transaction.
    ASSERT_TRUE(db.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES (2)"));
  });
  EXPECT_EQ(raw_text(path(), "SELECT group_concat(x) FROM t"), "1"); // reopened from disk
  // A connection leaked by the closer would still hold the write lock: SQLITE_BUSY here.
  with_db([](Db &db) { EXPECT_TRUE(db.exec("INSERT INTO t VALUES (3)")); });
}

constexpr std::int64_t big = std::numeric_limits<std::int64_t>::max();
constexpr std::string_view text_with_nul{"a\0b", 3};
constexpr std::array blob{std::byte{0}, std::byte{0xff}};

struct Row {
  std::int64_t i = 0;
  std::string s;
  bool n_is_null = false;
  std::vector<std::byte> b;
  friend bool operator==(const Row &, const Row &) = default;
};

// Two rows into a new table v: the second reuses the first's bindings except ?1.
[[nodiscard]] bool insert_two_rows(Db &db) {
  if (!db.exec("CREATE TABLE v(i INTEGER, s TEXT, n INTEGER, b BLOB) STRICT")) {
    return false;
  }
  auto insert = db.prepare("INSERT INTO v VALUES (?1, ?2, ?3, ?4)");
  if (!insert || !insert->bind(1, big) || !insert->bind(2, text_with_nul) ||
      !insert->bind_null(3) || !insert->bind(4, std::span{blob}) || insert->step().value_or(true)) {
    return false;
  }
  insert->reset();
  return insert->bind(1, std::int64_t{-1}) && !insert->step().value_or(true);
}

[[nodiscard]] std::vector<Row> rows(Db &db, std::string_view sql) {
  std::vector<Row> out;
  auto stmt = db.prepare(sql);
  while (stmt && stmt->step().value_or(false)) {
    const auto b = stmt->blob(3);
    out.push_back({.i = stmt->int64(0),
                   .s = std::string{stmt->text(1)},
                   .n_is_null = stmt->is_null(2),
                   .b = {b.begin(), b.end()}});
  }
  return out;
}

// The error's extended result code; 0 (SQLITE_OK) on success.
template <typename T> [[nodiscard]] int code_of(const Result<T> &result) {
  return result ? SQLITE_OK : result.error().code;
}

// The first column of stmt's next row as text; "?" when there is none.
[[nodiscard]] std::string next_text(Statement &stmt) {
  return stmt.step().value_or(false) ? std::string{stmt.text(0)} : "?";
}

// Declared first, the Statement is destroyed after the Db closes.
void drop_db_before_statement(const std::string &path) {
  std::optional<Statement> stmt;
  auto db = Db::open(path);
  if (db) {
    stmt.emplace(db->prepare("SELECT 1").value());
  }
}

TEST_F(DbTest, StatementBindsReadsAndResets) {
  with_db([](Db &db) {
    ASSERT_TRUE(insert_two_rows(db));
    const Row first{.i = big,
                    .s = std::string{text_with_nul},
                    .n_is_null = true,
                    .b = {blob.begin(), blob.end()}};
    Row second = first;
    second.i = -1;
    EXPECT_EQ(rows(db, "SELECT i, s, n, b FROM v ORDER BY i DESC"), (std::vector{first, second}));
  });
}

TEST_F(DbTest, PrepareNeedsExactlyOneStatement) {
  with_db([](Db &db) {
    const std::array codes{
        code_of(db.prepare(std::string_view{})), // null data()
        code_of(db.prepare(" ; ")),
        code_of(db.prepare("SELECT 1; SELECT 2")),
        code_of(db.prepare(std::string_view{"SELECT 1\0SELECT 2", 17})),
        code_of(db.prepare("SELECT 1; SELEC 2")), // a tail that fails to compile
        code_of(db.prepare("SELEC 1")),
        code_of(db.prepare("SELECT 1; -- note\n /* note */ ;")),
    };
    EXPECT_EQ(codes, (std::array{SQLITE_MISUSE, SQLITE_MISUSE, SQLITE_MISUSE, SQLITE_MISUSE,
                                 SQLITE_MISUSE, SQLITE_ERROR, 0}));
  });
}

TEST_F(DbTest, StatementErrorsCarryExtendedCode) {
  with_db([](Db &db) {
    ASSERT_TRUE(db.exec("CREATE TABLE k(i INTEGER PRIMARY KEY) STRICT; INSERT INTO k VALUES (1)"));
    auto insert = db.prepare("INSERT INTO k VALUES (?1)").value();
    const auto step_with = [&insert](std::int64_t i) {
      return insert.bind(1, i).and_then([&insert] { return insert.step(); });
    };
    EXPECT_EQ(code_of(insert.bind(2, std::int64_t{1})), SQLITE_RANGE);
    EXPECT_EQ(code_of(step_with(1)), SQLITE_CONSTRAINT_PRIMARYKEY);
    insert.reset(); // usable again after the failed step
    EXPECT_FALSE(step_with(2).value_or(true));
  });
}

TEST_F(DbTest, EmptyTextAndBlobAreNotNull) {
  with_db([](Db &db) {
    auto stmt = db.prepare("SELECT typeof(?1) || ',' || typeof(?2)").value();
    const std::vector<std::byte> empty; // data() is null, as for std::string_view{}
    ASSERT_TRUE(stmt.bind(1, std::string_view{}) && stmt.bind(2, std::span{empty}));
    EXPECT_EQ(next_text(stmt), "text,blob");
    stmt.reset();
    stmt.clear_bindings();
    EXPECT_EQ(next_text(stmt), "null,null");
  });
}

TEST_F(DbTest, StatementOutlivingDbAborts) {
  EXPECT_DEATH(drop_db_before_statement(path()), "Db closed with a live Statement");
}

TEST_F(DbTest, FilesAreOwnerOnlyWhateverTheUmask) {
  const auto old_umask = ::umask(022); // SQLite's built-in default would give 0644
  with_db([this](Db &db) {
    ASSERT_TRUE(db.exec("CREATE TABLE t(x INTEGER) STRICT")); // creates -wal and -shm
    using std::filesystem::perms;
    for (const char *suffix : {"", "-wal", "-shm", ".lock"}) {
      const auto file = path() + suffix;
      EXPECT_EQ(std::filesystem::status(file).permissions(), perms::owner_read | perms::owner_write)
          << file;
    }
  });
  ::umask(old_umask);
}

// The first column of sql's first row as an integer; -1 on error or no row.
[[nodiscard]] std::int64_t scalar(Db &db, std::string_view sql) {
  auto stmt = db.prepare(sql);
  return stmt && stmt->step().value_or(false) ? stmt->int64(0) : -1;
}

template <typename T> [[nodiscard]] std::optional<DbErrorKind> kind_of(const Result<T> &result) {
  return result ? std::nullopt : std::optional{result.error().kind};
}

// A transaction moved out of the one begin() returned; the moved-from source is destroyed first
// and must not end the transaction.
[[nodiscard]] Result<Transaction> begin_via_move(Db &db) {
  auto source = db.begin();
  if (!source) {
    return source;
  }
  return Result<Transaction>{std::in_place, std::move(*source)};
}

// An INSERT ... RETURNING of rows 1 and 2 into t stepped to its first row only, and a SELECT at
// a row.
[[nodiscard]] std::optional<std::pair<Statement, Statement>> unfinished(Db &db) {
  auto insert = db.prepare("INSERT INTO t VALUES (1), (2) RETURNING x");
  auto select = db.prepare("SELECT x FROM t");
  if (!insert || !insert->step().value_or(false) || !select || !select->step().value_or(false)) {
    return std::nullopt;
  }
  return std::pair{std::move(*insert), std::move(*select)};
}

// True if a moved Transaction stayed open with unfinished statements until it was dropped.
[[nodiscard]] bool insert_then_drop(Db &db) {
  const auto tx = begin_via_move(db);
  const auto stmts = unfinished(db);
  return tx && stmts && !db.autocommit();
}

// The code of a commit refused for the unfinished INSERT, whether that left the transaction
// open, and the code of the retry after the caller resets the INSERT (the SELECT stays at a row).
[[nodiscard]] std::array<int, 3> commit_with_unfinished_statements(Db &db) {
  auto tx = db.begin();
  auto stmts = unfinished(db);
  if (!tx || !stmts) {
    return {-1, -1, -1};
  }
  const int refused = code_of(std::move(*tx).commit());
  const bool open = !db.autocommit();
  stmts->first.reset();
  return {refused, open ? 1 : 0, code_of(std::move(*tx).commit())};
}

// Adds row 3 to t, then reads t row by row, committing a write to u after each row: the reader
// keeps its place.
[[nodiscard]] std::string read_across_commits(Db &db) {
  if (!db.exec("INSERT INTO t VALUES (3)")) {
    return "fail";
  }
  auto select = db.prepare("SELECT x FROM t ORDER BY x");
  std::string out;
  while (select && out.size() < 10 && select->step().value_or(false)) { // bounded if it restarts
    out += std::to_string(select->int64(0));
    auto tx = db.begin();
    if (!tx || !db.exec("INSERT INTO u VALUES ('r')") || !std::move(*tx).commit()) {
      return "fail";
    }
  }
  return out;
}

// The code of a COMMIT failing a deferred foreign key check, and whether that left the
// transaction open.
[[nodiscard]] std::pair<int, bool> failed_commit(Db &db) {
  auto tx = db.begin().value();
  const int code = db.exec("INSERT INTO c VALUES (1)") ? code_of(std::move(tx).commit()) : -1;
  return {code, !db.autocommit()};
}

// A commit failing after its transaction ended (here by exec, standing in for an IOERR that
// SQLite rolls back itself): destroying that Transaction must leave a later transaction open.
[[nodiscard]] bool later_transaction_survives(Db &db) {
  std::optional<Transaction> first{db.begin().value()};
  if (!db.exec("ROLLBACK") || std::move(*first).commit()) {
    return false;
  }
  auto second = db.begin();
  first.reset();
  return second && !db.autocommit();
}

// begin() and migrate() inside a Transaction, begin() inside an exec() BEGIN and after its
// ROLLBACK.
[[nodiscard]] std::array<int, 4> nested_begin_codes(Db &db) {
  std::array<int, 4> codes{-1, -1, -1, -1};
  if (const auto tx = db.begin()) {
    codes[0] = code_of(db.begin());
    codes[1] = code_of(db.migrate({}));
  }
  if (db.exec("BEGIN")) {
    codes[2] = code_of(db.begin());
  }
  if (db.exec("ROLLBACK")) {
    codes[3] = code_of(db.begin());
  }
  return codes;
}

// The error kind of db.begin() while another connection, such as the sqlite3 CLI, holds the
// write lock: the flock does not stop it.
[[nodiscard]] std::optional<DbErrorKind> begin_while_written(Db &db, const char *path) {
  sqlite3 *other = nullptr;
  std::optional<DbErrorKind> kind;
  if (sqlite3_open_v2(path, &other, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
      sqlite3_exec(other, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK) {
    kind = kind_of(db.begin());
  }
  sqlite3_close(other); // rolls back its transaction
  return kind;
}

// migrate() with step as the only migration: its code, then user_version and whether a exists.
[[nodiscard]] std::array<std::int64_t, 3> migrate_one(Db &db, std::string_view step) {
  const int code = code_of(db.migrate(std::span{&step, 1}));
  return {code, db.user_version().value_or(-1),
          scalar(db, "SELECT count(*) FROM sqlite_schema WHERE name = 'a'")};
}

constexpr std::array<std::string_view, 2> schema{"CREATE TABLE t(x INTEGER) STRICT",
                                                 "CREATE TABLE u(y TEXT) STRICT"};

TEST_F(DbTest, DestructorRollsBackNeverCommits) {
  with_db([](Db &db) {
    ASSERT_TRUE(db.migrate(schema));
    EXPECT_TRUE(insert_then_drop(db));
    EXPECT_TRUE(db.autocommit());
  });
  EXPECT_EQ(raw_text(path(), "SELECT count(*) FROM t"), "0");
}

// Also: a commit persists across reopen, each row once.
TEST_F(DbTest, CommitRefusesUnfinishedWritesOnly) {
  with_db([](Db &db) {
    ASSERT_TRUE(db.migrate(schema));
    EXPECT_EQ(commit_with_unfinished_statements(db), (std::array{SQLITE_MISUSE, 1, SQLITE_OK}));
    EXPECT_EQ(read_across_commits(db), "123");
  });
  EXPECT_EQ(raw_text(path(), "SELECT group_concat(x) FROM t"), "1,2,3");
}

TEST_F(DbTest, FailedCommitIsRolledBackByDestructor) {
  with_db([](Db &db) {
    ASSERT_TRUE(db.exec("CREATE TABLE p(i INTEGER PRIMARY KEY) STRICT;"
                        "CREATE TABLE c(p INTEGER REFERENCES p DEFERRABLE INITIALLY DEFERRED)"));
    EXPECT_EQ(failed_commit(db), std::pair(SQLITE_CONSTRAINT_FOREIGNKEY, true));
    EXPECT_EQ(std::pair(db.autocommit(), scalar(db, "SELECT count(*) FROM c")),
              std::pair(true, std::int64_t{0}));
  });
}

TEST_F(DbTest, EndedTransactionLeavesLaterOneAlone) {
  with_db([](Db &db) { EXPECT_TRUE(later_transaction_survives(db)); });
}

TEST_F(DbTest, TransactionsDoNotNest) {
  with_db([](Db &db) {
    EXPECT_EQ(nested_begin_codes(db),
              (std::array{SQLITE_MISUSE, SQLITE_MISUSE, SQLITE_MISUSE, SQLITE_OK}));
  });
}

TEST_F(DbTest, BusyIsReportedNotRetried) {
  with_db(
      [this](Db &db) { EXPECT_EQ(begin_while_written(db, path().c_str()), DbErrorKind::busy); });
}

TEST_F(DbTest, MigratesFromZeroAndFromMidVersion) {
  with_db([](Db &db) {
    const std::array<std::int64_t, 5> got{
        code_of(db.migrate(std::span{schema}.first(1))), db.user_version().value_or(-1),
        code_of(db.migrate(schema)), // applies only the second step
        code_of(db.migrate(schema)), // nothing to apply; CREATE TABLE would fail if rerun
        scalar(db, "SELECT count(*) FROM sqlite_schema WHERE name IN ('t', 'u')")};
    EXPECT_EQ(got, (std::array<std::int64_t, 5>{0, 1, 0, 0, 2}));
    EXPECT_EQ(db.user_version().value_or(-1), 2);
  });
}

TEST_F(DbTest, UnknownSchemaRefused) {
  with_db([](Db &db) {
    ASSERT_TRUE(db.migrate(schema));
    const auto newer = kind_of(db.migrate(std::span{schema}.first(1)));
    ASSERT_TRUE(db.exec("PRAGMA user_version = -1")); // legal: a signed 32-bit value
    const std::optional unknown{DbErrorKind::schema_unknown};
    EXPECT_EQ(std::pair(newer, kind_of(db.migrate(schema))), std::pair(unknown, unknown));
  });
}

// Each fails and leaves user_version 0 and no table a.
TEST_F(DbTest, FailedMigrationStepLeavesNoTrace) {
  using namespace std::string_view_literals;
  const std::array<std::pair<std::string_view, int>, 7> cases{{
      {"CREATE TABLE a(x INTEGER) STRICT; INSERT INTO missing VALUES (1)", SQLITE_ERROR},
      {"CREATE TABLE a(x INTEGER) STRICT; COMMIT; INSERT INTO missing VALUES (1)", SQLITE_AUTH},
      {"CREATE TABLE a(x INTEGER) STRICT; COMMIT; BEGIN", SQLITE_AUTH},
      {"CREATE TABLE a(x INTEGER) STRICT; ATTACH ':memory:' AS m", SQLITE_AUTH},
      {"CREATE TABLE a(x INTEGER) STRICT; PRAGMA locking_mode = EXCLUSIVE", SQLITE_AUTH},
      {"CREATE TABLE a(x INTEGER) STRICT; PRAGMA journal_size_limit = -1", SQLITE_AUTH},
      {"CREATE TABLE b(x INTEGER) STRICT;\0CREATE TABLE a(x INTEGER) STRICT"sv, SQLITE_MISUSE},
  }};
  with_db([&cases](Db &db) {
    for (const auto &[step, code] : cases) {
      EXPECT_EQ(migrate_one(db, step), (std::array<std::int64_t, 3>{code, 0, 0})) << step;
    }
  });
}

// Version 2 rebuilds parent p as SQLite documents: with foreign keys on, DROP TABLE p would
// delete c's row through the cascade.
constexpr std::array<std::string_view, 3> parent_child{
    "CREATE TABLE p(i INTEGER PRIMARY KEY) STRICT;"
    "CREATE TABLE c(p INTEGER REFERENCES p ON DELETE CASCADE) STRICT;"
    "INSERT INTO p VALUES (1); INSERT INTO c VALUES (1)",
    "CREATE TABLE p2(i INTEGER PRIMARY KEY, n TEXT) STRICT; INSERT INTO p2(i) SELECT i FROM p;"
    "DROP TABLE p; ALTER TABLE p2 RENAME TO p",
    "INSERT INTO c VALUES (2)"}; // no parent 2: fails foreign_key_check

// ADD COLUMN on a STRICT table, or with a CHECK, runs PRAGMA quick_check.
constexpr std::array<std::string_view, 2> add_columns{
    "CREATE TABLE s(x INTEGER) STRICT; ALTER TABLE s ADD COLUMN w INTEGER NOT NULL DEFAULT 0",
    "ALTER TABLE s ADD COLUMN z INTEGER CHECK (z > 0); PRAGMA Table_Info(s)"};

TEST_F(DbTest, MigrationsMayRunReadOnlyPragmas) {
  with_db([](Db &db) {
    EXPECT_EQ(code_of(db.migrate(add_columns)), SQLITE_OK);
    EXPECT_EQ(db.user_version().value_or(-1), 2);
  });
}

TEST_F(DbTest, MigrationsRunWithForeignKeysChecked) {
  with_db([](Db &db) {
    const std::array<std::int64_t, 6> got{code_of(db.migrate(std::span{parent_child}.first(2))),
                                          scalar(db, "SELECT count(*) FROM c"),
                                          code_of(db.migrate(parent_child)),
                                          db.user_version().value_or(-1),
                                          scalar(db, "SELECT count(*) FROM c"),
                                          db.pragma("foreign_keys").value_or("?") == "1"};
    EXPECT_EQ(got, (std::array<std::int64_t, 6>{0, 1, SQLITE_CONSTRAINT_FOREIGNKEY, 2, 1, 1}));
  });
}

} // namespace
