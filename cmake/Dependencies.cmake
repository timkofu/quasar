# Third-party code, fetched at configure time and pinned. AsmJit is the only
# runtime dependency (the x86-64 assembler and executable-memory allocator);
# GoogleTest is for the tests only. SYSTEM marks their headers as system
# headers so that our strict warning flags do not fire inside them.
include(FetchContent)

# AsmJit has no stable release line, so it is pinned by commit (2026-11-25).
# Only the x86-64 assembler and the executable-memory allocator are needed: the
# JIT has its own IR and register allocator, so AsmJit's Builder and Compiler
# layers stay out (and with them the code for other architectures). No shallow
# clone: a commit that is no longer a branch tip cannot be fetched shallowly.
set(ASMJIT_STATIC ON)
set(ASMJIT_NO_FOREIGN ON)
set(ASMJIT_NO_BUILDER ON)
FetchContent_Declare(asmjit
  GIT_REPOSITORY https://github.com/asmjit/asmjit.git
  GIT_TAG c5e044a02494a0f01c2399940b7cd50e59880d67
  SYSTEM)

FetchContent_MakeAvailable(asmjit)

if(QUASAR_BUILD_TESTS)
  # Keep GoogleTest out of any install step.
  set(INSTALL_GTEST OFF)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.18.0
    GIT_SHALLOW TRUE
    SYSTEM)
  FetchContent_MakeAvailable(googletest)
endif()
