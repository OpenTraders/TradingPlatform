add_executable(tpctl src/main.cpp)
target_link_libraries(tpctl PRIVATE tp_domain tp_proto tp_warnings tp_sanitizers)
target_compile_definitions(tpctl PRIVATE TP_PROJECT_VERSION="${PROJECT_VERSION}")

add_test(NAME tpctl_version COMMAND tpctl --version)
set_tests_properties(tpctl_version PROPERTIES PASS_REGULAR_EXPRESSION "^tpctl [0-9]+\\.[0-9]+\\.[0-9]+ protocol [0-9]+\\.[0-9]+")

add_test(NAME tpctl_unknown_arg COMMAND tpctl --bogus)
set_tests_properties(tpctl_unknown_arg PROPERTIES WILL_FAIL TRUE)
