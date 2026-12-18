cmake_minimum_required(VERSION 3.28...4.2)
project(TradingPlatform VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF) # no C++20 modules used

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(TpWarnings)
include(TpSanitizers)

# Protobuf, Abseil and GoogleTest are built into the dev image under /opt/tp-deps (ADR-0001).
# protobuf v36.2 installs a CMake config reporting version "36.2.0".
find_package(Protobuf 36.2.0 EXACT CONFIG REQUIRED)
find_package(GTest 1.18.0 CONFIG REQUIRED)
include(GoogleTest)

set(TP_SCHEMA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/schemas")
set(TP_VECTORS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests/vectors")

enable_testing()
add_subdirectory(third_party/sqlite)
add_subdirectory(native)
