# Two suites, both run by CTest:
#   cpp     GoogleTest, for code that does not need an interpreter.
#   python  pytest against the staged package, for everything that does.

include(GoogleTest)

add_executable(quasar_cpp_tests
  cpp/asmjit_smoke_test.cc cpp/code_cache_test.cc cpp/hardware_test.cc
  cpp/hot_counters_test.cc cpp/ir_test.cc cpp/pointer_map_test.cc
  "${PROJECT_SOURCE_DIR}/src/code_cache.cc"
  "${PROJECT_SOURCE_DIR}/src/hardware.cc"
  "${PROJECT_SOURCE_DIR}/src/ir_builder.cc"
  "${PROJECT_SOURCE_DIR}/src/ir_verifier.cc")
# The IR uses CPython's opcode numbers, from headers that need no Python.h.
target_include_directories(quasar_cpp_tests PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_include_directories(quasar_cpp_tests SYSTEM PRIVATE
  ${Python_INCLUDE_DIRS})
target_link_libraries(quasar_cpp_tests PRIVATE
  quasar_options asmjit::asmjit GTest::gtest_main)
# PRE_TEST: list the tests when CTest runs, not while building, so a sanitizer
# report cannot fail the build step.
gtest_discover_tests(quasar_cpp_tests DISCOVERY_MODE PRE_TEST)

set(_python_env "PYTHONPATH=${QUASAR_STAGE_DIR}" "PYTHONDONTWRITEBYTECODE=1")
if(QUASAR_SANITIZE MATCHES "address")
  # python3.15t is not built with ASan, so the runtime has to be injected into
  # it before anything else loads. Ask the compiler for the exact file so the
  # runtime always matches the one the extension was built against.
  execute_process(
    COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libclang_rt.asan.so
    OUTPUT_VARIABLE _asan_runtime OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT IS_ABSOLUTE "${_asan_runtime}")
    message(FATAL_ERROR "The compiler did not locate libclang_rt.asan.so.")
  endif()
  # detect_leaks=0: CPython frees little at exit on purpose, so leak reports
  # from the interpreter itself would drown out ours.
  list(APPEND _python_env
    "LD_PRELOAD=${_asan_runtime}"
    "ASAN_OPTIONS=detect_leaks=0"
    "UBSAN_OPTIONS=print_stacktrace=1")
endif()

# -p no:cacheprovider: keep .pytest_cache out of the source tree.
add_test(NAME python
  COMMAND "${Python_EXECUTABLE}" -m pytest -p no:cacheprovider
          "${CMAKE_CURRENT_SOURCE_DIR}/python")
set_tests_properties(python PROPERTIES ENVIRONMENT "${_python_env}")
