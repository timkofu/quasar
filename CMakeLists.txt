# Quasar: a JIT compiler for free-threaded CPython 3.15 on x64 Linux.
#
# The build is strict on purpose. Quasar emits machine code that depends on
# CPython's exact object layouts, so an unsupported compiler, platform or
# interpreter must fail here with a clear message, not later with a crash.
cmake_minimum_required(VERSION 3.28)

# version.txt is the single source of the version; pyproject.toml reads it too.
# It may carry a PEP 440 suffix such as ".dev0", which project() rejects, so
# only the numeric part is handed on.
set(_version_file "${CMAKE_CURRENT_SOURCE_DIR}/version.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_version_file}")
file(STRINGS "${_version_file}" QUASAR_VERSION LIMIT_COUNT 1)
string(REGEX MATCH "^[0-9]+\\.[0-9]+\\.[0-9]+" _version_numeric "${QUASAR_VERSION}")
project(quasar VERSION "${_version_numeric}" LANGUAGES CXX)

# Quasar does not use C++20 modules. With Ninja, CMake otherwise runs a
# dependency-scanning pass (clang-scan-deps) over every C++20-or-newer target,
# which costs build time and one more tool in the toolchain for no benefit.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# --- Supported environment --------------------------------------------------

# The machine is checked first: nothing the user installs can change it.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"
   OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
  message(FATAL_ERROR
    "Quasar targets x64 Linux only, found "
    "${CMAKE_SYSTEM_NAME}/${CMAKE_SYSTEM_PROCESSOR}.")
endif()
# 64-bit only. The name above is the machine's; this is what is being built,
# which a -m32 toolchain on a 64-bit machine would change.
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR
    "Quasar is 64-bit only; this toolchain builds 32-bit code.")
endif()

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
   OR CMAKE_CXX_COMPILER_VERSION VERSION_LESS 23)
  message(FATAL_ERROR
    "Quasar needs Clang >= 23, found ${CMAKE_CXX_COMPILER_ID} "
    "${CMAKE_CXX_COMPILER_VERSION}. Run tools/setup-toolchain.sh, put the "
    "printed bin/ directory on PATH and configure with CXX=clang++.")
endif()

# v0.1 supports exactly CPython 3.15. The range keeps 3.16 out until it has
# been looked at: object layouts and internal APIs change between versions.
find_package(Python 3.15...<3.16 COMPONENTS Interpreter Development.Module
             REQUIRED)
execute_process(
  COMMAND "${Python_EXECUTABLE}" -c
          "import sysconfig; print(sysconfig.get_config_var('Py_GIL_DISABLED'))"
  OUTPUT_VARIABLE _gil_disabled OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT _gil_disabled STREQUAL "1")
  message(FATAL_ERROR
    "Quasar needs a free-threaded CPython build (python3.15t); "
    "${Python_EXECUTABLE} has the GIL.")
endif()

# --- Options ------------------------------------------------------------------

option(QUASAR_BUILD_TESTS "Build the C++ tests and register all tests" ON)
option(QUASAR_WERROR "Treat warnings in Quasar's own code as errors" OFF)
set(QUASAR_SANITIZE "" CACHE STRING
    "Comma-separated -fsanitize= list for Quasar's own code, e.g. \
address,undefined,integer")

# The extension is a shared object that statically contains AsmJit, so every
# static library in the build must be position independent.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(cmake/QuasarOptions.cmake)
include(cmake/Dependencies.cmake)

add_subdirectory(src)

if(QUASAR_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
