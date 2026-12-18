# The deterministic fake broker (IMPL-242), its market (IMPL-243) and durable state (IMPL-244).

# The state file's schema: fake-only, so generated here rather than from schemas/.
tp_proto_library(tp_adapters_fake_proto "${CMAKE_CURRENT_SOURCE_DIR}/proto" proto/fake_state.proto)

add_library(tp_adapters_fake STATIC src/fake_broker.cpp src/fake_market.cpp src/fake_state.cpp)
target_include_directories(tp_adapters_fake PUBLIC include)
target_link_libraries(tp_adapters_fake PRIVATE tp_warnings tp_adapters_fake_proto tp_ipc
                                       PUBLIC tp_adapters_api)

add_executable(tp_adapters_fake_tests tests/fake_broker_test.cpp tests/fake_state_test.cpp)
target_link_libraries(tp_adapters_fake_tests PRIVATE tp_adapters_fake tp_testing tp_warnings
                                             GTest::gtest_main)
gtest_discover_tests(tp_adapters_fake_tests)
