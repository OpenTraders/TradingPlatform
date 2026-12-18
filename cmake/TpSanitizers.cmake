# TP_SANITIZE: "" (off) or "asan-ubsan". Applied through the tp_sanitizers interface target.
set(TP_SANITIZE "" CACHE STRING "Sanitizer set: empty or asan-ubsan")
set_property(CACHE TP_SANITIZE PROPERTY STRINGS "" "asan-ubsan")

add_library(tp_sanitizers INTERFACE)
if(TP_SANITIZE STREQUAL "asan-ubsan")
  set(_tp_san_flags -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_compile_options(tp_sanitizers INTERFACE ${_tp_san_flags})
  target_link_options(tp_sanitizers INTERFACE ${_tp_san_flags})
elseif(NOT TP_SANITIZE STREQUAL "")
  message(FATAL_ERROR "Unknown TP_SANITIZE value: '${TP_SANITIZE}'")
endif()
