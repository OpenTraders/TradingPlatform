# SQLite amalgamation (vendored by scripts/vendor-sqlite.sh). Options: ADR-0004 "Storage".
# Not linked to tp_warnings; SYSTEM include so sqlite3.h never trips project warnings or tidy.
add_library(tp_sqlite STATIC sqlite3.c)
target_compile_definitions(tp_sqlite PRIVATE
  SQLITE_DQS=0
  SQLITE_THREADSAFE=0
  SQLITE_DEFAULT_MEMSTATUS=0
  SQLITE_DEFAULT_WAL_SYNCHRONOUS=2
  SQLITE_DEFAULT_FOREIGN_KEYS=1
  SQLITE_DEFAULT_FILE_PERMISSIONS=0600
  SQLITE_OMIT_DEPRECATED
  SQLITE_OMIT_SHARED_CACHE
  SQLITE_OMIT_LOAD_EXTENSION
  SQLITE_LIKE_DOESNT_MATCH_BLOBS)
target_include_directories(tp_sqlite SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(tp_sqlite PUBLIC tp_sanitizers)
