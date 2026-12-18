add_library(tp_store STATIC src/db.cpp)
target_include_directories(tp_store PUBLIC include)
target_link_libraries(tp_store PRIVATE tp_sqlite tp_warnings PUBLIC tp_ipc tp_sanitizers)
add_executable(tp_store_tests tests/db_test.cpp tests/sqlite_smoke_test.cpp)
target_link_libraries(tp_store_tests PRIVATE tp_store tp_sqlite tp_testing tp_warnings
                                     GTest::gtest_main)
gtest_discover_tests(tp_store_tests)
