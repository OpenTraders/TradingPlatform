# Protobuf-free on purpose: frames are opaque bytes here; Envelope encoding lives elsewhere.
add_library(tp_ipc STATIC src/framing.cpp src/outbound_queue.cpp src/socket.cpp)
target_include_directories(tp_ipc PUBLIC include)
target_link_libraries(tp_ipc PRIVATE tp_warnings PUBLIC tp_sanitizers)

# The socket server, which parses Envelopes, so it is a separate library that links protobuf.
add_library(tp_ipc_server STATIC src/server.cpp src/server_session.cpp)
target_link_libraries(tp_ipc_server PRIVATE tp_warnings tp_domain PUBLIC tp_ipc tp_proto tp_adapters_api)

add_executable(tp_ipc_tests tests/framing_test.cpp tests/outbound_queue_test.cpp
                            tests/socket_test.cpp)
target_link_libraries(tp_ipc_tests PRIVATE tp_ipc tp_testing tp_warnings GTest::gtest_main)
gtest_discover_tests(tp_ipc_tests)

add_executable(tp_ipc_server_tests tests/server_test.cpp)
target_link_libraries(tp_ipc_server_tests PRIVATE tp_ipc_server tp_testing tp_warnings
                                          GTest::gtest_main)
gtest_discover_tests(tp_ipc_server_tests)
