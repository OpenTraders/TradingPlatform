# Header-only helpers shared by test executables; never linked into production targets.
add_library(tp_testing INTERFACE)
target_include_directories(tp_testing INTERFACE include)
target_link_libraries(tp_testing INTERFACE GTest::gtest)
