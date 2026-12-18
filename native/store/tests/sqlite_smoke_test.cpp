#include <array>
#include <gtest/gtest.h>
#include <sqlite3.h>
#include <string_view>

namespace {

// Every option in third_party/sqlite/CMakeLists.txt, spelled as sqlite3azCompileOpt in sqlite3.c
// reports it. SQLite ignores unknown -D names, so this catches a typo in the CMake list.
// DEFAULT_FOREIGN_KEYS is reported without its value; the PRAGMA test below proves it is 1.
constexpr std::array compile_options{
    "DQS=0",
    "THREADSAFE=0",
    "DEFAULT_MEMSTATUS=0",
    "DEFAULT_WAL_SYNCHRONOUS=2",
    "DEFAULT_FOREIGN_KEYS",
    "DEFAULT_FILE_PERMISSIONS=0600",
    "OMIT_DEPRECATED",
    "OMIT_SHARED_CACHE",
    "OMIT_LOAD_EXTENSION",
    "LIKE_DOESNT_MATCH_BLOBS",
};

TEST(SqliteSmoke, VersionAndCompileOptions) {
  EXPECT_EQ(std::string_view{sqlite3_libversion()}, "3.54.1");
  EXPECT_EQ(sqlite3_threadsafe(), 0);
  for (const char *option : compile_options) {
    EXPECT_EQ(sqlite3_compileoption_used(option), 1) << option;
  }
}

TEST(SqliteSmoke, InMemoryBehaviour) {
  sqlite3 *db = nullptr;
  ASSERT_EQ(sqlite3_open(":memory:", &db), SQLITE_OK);
  EXPECT_EQ(sqlite3_exec(db, "CREATE TABLE t(x INTEGER); INSERT INTO t VALUES (1);", nullptr,
                         nullptr, nullptr),
            SQLITE_OK);
  EXPECT_EQ(sqlite3_changes(db), 1);

  sqlite3_stmt *stmt = nullptr;
  ASSERT_EQ(sqlite3_prepare_v2(db, "PRAGMA foreign_keys", -1, &stmt, nullptr), SQLITE_OK);
  ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
  EXPECT_EQ(sqlite3_column_int(stmt, 0), 1);
  EXPECT_EQ(sqlite3_finalize(stmt), SQLITE_OK);

  // DQS=0: a double-quoted unknown identifier is an error, not a string literal.
  stmt = nullptr;
  EXPECT_EQ(sqlite3_prepare_v2(db, R"(SELECT "no_such_column")", -1, &stmt, nullptr), SQLITE_ERROR);
  EXPECT_EQ(stmt, nullptr);

  EXPECT_EQ(sqlite3_close(db), SQLITE_OK);
}

} // namespace
