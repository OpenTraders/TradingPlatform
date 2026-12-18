# The sanitizer variant of protobuf (/opt/tp-deps-asan) ships no protoc; use the pinned one on PATH.
if(TARGET protobuf::protoc)
  set(TP_PROTOC protobuf::protoc)
else()
  find_program(TP_PROTOC protoc REQUIRED)
endif()

# tp_proto_library(<target> <import dir> <proto>...): a static library of the C++ generated from
# the protos with ${TP_PROTOC} into the build tree.
function(tp_proto_library target import_dir)
  add_library(${target} STATIC)
  set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "") # generated code is not linted
  protobuf_generate(TARGET ${target} LANGUAGE cpp PROTOC_EXE ${TP_PROTOC} PROTOS ${ARGN}
                    IMPORT_DIRS "${import_dir}" PROTOC_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/gen")
  target_link_libraries(${target} PUBLIC protobuf::libprotobuf PRIVATE tp_sanitizers)
  # SYSTEM: warnings and clang-tidy ignore generated headers.
  target_include_directories(${target} SYSTEM PUBLIC "${CMAKE_CURRENT_BINARY_DIR}/gen")
endfunction()

add_subdirectory(testing)
add_subdirectory(proto)
add_subdirectory(domain)
add_subdirectory(ipc)
add_subdirectory(store)
add_subdirectory(adapters/api)
add_subdirectory(adapters/fake)
add_subdirectory(engine)
add_subdirectory(cli)
