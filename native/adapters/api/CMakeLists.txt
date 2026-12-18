# Header-only: the broker adapter contract and the Clock (ADR-0004).
add_library(tp_adapters_api INTERFACE)
target_include_directories(tp_adapters_api INTERFACE include)
target_link_libraries(tp_adapters_api INTERFACE tp_domain tp_sanitizers)

add_executable(tp_adapters_api_tests tests/clock_test.cpp tests/broker_adapter_test.cpp)
target_link_libraries(tp_adapters_api_tests PRIVATE tp_adapters_api tp_warnings GTest::gtest_main)
gtest_discover_tests(tp_adapters_api_tests)
