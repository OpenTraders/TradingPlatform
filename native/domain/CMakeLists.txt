add_library(tp_domain STATIC src/decimal.cpp src/protocol_compat.cpp src/quantity.cpp
  src/ids.cpp src/order_enums.cpp src/instrument.cpp src/order_params.cpp
  src/purpose_check.cpp src/order.cpp src/order_cap.cpp
  src/order_fills.cpp src/square_off.cpp)
target_include_directories(tp_domain PUBLIC include)
target_link_libraries(tp_domain PRIVATE tp_warnings PUBLIC tp_sanitizers)

add_executable(tp_domain_tests tests/decimal_test.cpp tests/protocol_compat_test.cpp
  tests/quantity_test.cpp tests/ids_test.cpp tests/order_enums_test.cpp
  tests/instrument_test.cpp tests/order_params_test.cpp tests/purpose_check_test.cpp
  tests/order_test.cpp tests/order_cap_test.cpp
  tests/order_fills_test.cpp tests/square_off_test.cpp)
target_link_libraries(tp_domain_tests PRIVATE tp_domain tp_warnings GTest::gtest_main)
target_compile_definitions(tp_domain_tests PRIVATE
  TP_DECIMAL_VECTORS="${TP_VECTORS_DIR}/decimal.tsv"
  TP_PROTOCOL_COMPAT_VECTORS="${TP_VECTORS_DIR}/protocol_compat.tsv"
  TP_PURPOSE_CHECK_VECTORS="${TP_VECTORS_DIR}/purpose_checks.tsv"
  TP_ORDER_CAP_VECTORS="${TP_VECTORS_DIR}/order_cap.tsv")
gtest_discover_tests(tp_domain_tests)
