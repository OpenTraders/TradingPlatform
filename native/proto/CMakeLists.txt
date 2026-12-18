# C++ types generated from schemas/ with the pinned protoc into the build tree.
file(GLOB_RECURSE TP_PROTO_FILES CONFIGURE_DEPENDS "${TP_SCHEMA_DIR}/*.proto")

tp_proto_library(tp_proto "${TP_SCHEMA_DIR}" ${TP_PROTO_FILES})

add_executable(tp_proto_tests tests/wire_enums_test.cpp)
target_link_libraries(tp_proto_tests PRIVATE tp_domain tp_proto tp_warnings GTest::gtest_main)
gtest_discover_tests(tp_proto_tests)
