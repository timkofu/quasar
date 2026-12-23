# Defines `quasar_options`, an INTERFACE target carrying the compiler and linker
# flags for Quasar's own code. Targets link to it; third-party code fetched in
# cmake/Dependencies.cmake does not, so it is built with its own flags and
# never trips our warning or sanitizer settings.

add_library(quasar_options INTERFACE)

# Base flags live in .clang.cfg so there is one list for CMake, clangd and
# manual use. Blank lines and comments are dropped.
set(_cfg "${PROJECT_SOURCE_DIR}/.clang.cfg")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_cfg}")
file(STRINGS "${_cfg}" _flags)
list(FILTER _flags EXCLUDE REGEX "^[ \t]*(#|$)")

# Clang warns about "unused arguments" when a linker-only flag reaches a compile
# step or a compiler-only flag reaches the link step, and -Werror would turn
# that into a failure. So each step gets only the flags it uses.
set(_compile_flags ${_flags})
list(FILTER _compile_flags EXCLUDE REGEX "^-fuse-ld")
set(_link_flags ${_flags})
list(FILTER _link_flags INCLUDE REGEX "^-(fuse-ld|stdlib|pthread)")
target_compile_options(quasar_options INTERFACE ${_compile_flags})
target_link_options(quasar_options INTERFACE ${_link_flags})

# Export only what is marked: the extension's single entry point must be the
# only symbol visible from outside.
target_compile_options(quasar_options INTERFACE
  -fvisibility=hidden -fvisibility-inlines-hidden)

if(QUASAR_WERROR)
  target_compile_options(quasar_options INTERFACE -Werror)
endif()

if(QUASAR_SANITIZE)
  # -fno-sanitize-recover makes the first report fatal, so CI cannot pass with a
  # report buried in the log. -O1 keeps sanitized runs fast enough and, unlike
  # -O0, still exercises the code the optimizer will see.
  target_compile_options(quasar_options INTERFACE
    -fsanitize=${QUASAR_SANITIZE} -fno-sanitize-recover=all
    -fno-omit-frame-pointer
    -fsanitize-ignorelist=${PROJECT_SOURCE_DIR}/cmake/sanitizer-ignorelist.txt)
  target_link_options(quasar_options INTERFACE -fsanitize=${QUASAR_SANITIZE})

  # The extension is loaded by a python3.15t that is not itself sanitized, so
  # its ASan runtime must be a shared library that the test run injects with
  # LD_PRELOAD (tests/CMakeLists.txt); a static runtime cannot work there.
  # Executables keep the default static runtime: they then start without any
  # environment set up, which GoogleTest's test discovery relies on.
  if(QUASAR_SANITIZE MATCHES "address")
    target_link_options(quasar_options INTERFACE
      "$<$<STREQUAL:$<TARGET_PROPERTY:TYPE>,MODULE_LIBRARY>:-shared-libasan>")
  endif()
endif()
