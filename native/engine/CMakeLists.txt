add_library(tp_engine STATIC src/journal.cpp src/engine.cpp src/engine_submit.cpp
                             src/engine_results.cpp src/engine_idempotency.cpp src/engine_events.cpp
                             src/engine_controls.cpp src/engine_cancel.cpp src/engine_modify.cpp
                             src/engine_square_off.cpp src/engine_square_off_steps.cpp
                             src/fault_hook.cpp)
target_include_directories(tp_engine PUBLIC include)
target_link_libraries(tp_engine PRIVATE tp_sqlite tp_warnings PUBLIC tp_domain tp_store
                                                                    tp_adapters_api)

add_executable(tp_engine_tests tests/journal_test.cpp tests/engine_submit_test.cpp
                               tests/engine_results_test.cpp tests/engine_idempotency_test.cpp
                               tests/engine_events_test.cpp tests/crash_restart_test.cpp
                               tests/engine_ambiguity_test.cpp
                               tests/engine_position_test.cpp tests/engine_controls_test.cpp
                               tests/engine_cancel_test.cpp tests/crash_recovery_test.cpp
                               tests/engine_square_off_test.cpp tests/engine_square_off_steps_test.cpp
                               tests/engine_ambiguous_exit_test.cpp tests/engine_modify_test.cpp
                               tests/engine_action_test.cpp)
target_include_directories(tp_engine_tests PRIVATE ../domain/tests) # order_fixture.hpp
target_link_libraries(tp_engine_tests PRIVATE tp_engine tp_adapters_fake tp_sqlite tp_testing
                                      tp_warnings GTest::gtest_main)
gtest_discover_tests(tp_engine_tests)

# tp.v1 <-> domain and engine types (IMPL-221), apart so tp_engine stays protobuf-free.
add_library(tp_proto_mapping STATIC src/proto_mapping.cpp)
target_link_libraries(tp_proto_mapping PRIVATE tp_warnings PUBLIC tp_engine tp_proto)

add_executable(tp_proto_mapping_tests tests/proto_mapping_test.cpp)
target_link_libraries(tp_proto_mapping_tests PRIVATE tp_proto_mapping tp_warnings GTest::gtest_main)
gtest_discover_tests(tp_proto_mapping_tests)
