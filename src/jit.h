// The JIT itself: what happens when code gets hot. Hot detection reports
// functions and loops; they are compiled here, calls of the functions are sent
// to the compiled code, and running loops are moved into it.

#ifndef QUASAR_SRC_JIT_H_
#define QUASAR_SRC_JIT_H_

#include <Python.h>

#include <cstdint>

namespace quasar {

struct JitOptions {
  // How often a function is called, or a loop goes round, before it is hot.
  std::uint32_t threshold = 1000;
  // For tests: when above 0, compiled code deoptimizes at one of its first
  // `stress` bytecode boundaries, then at another one, and so on.
  std::uint32_t stress = 0;
  // For tests: compile hot functions that have no loop too.
  bool every_function = false;
};

// Starts compiling what gets hot, in every thread. Call it once. Returns false
// with an exception set, for example when another tool holds
// sys.monitoring.OPTIMIZER_ID.
bool StartJit(const JitOptions& options);

}  // namespace quasar

#endif  // QUASAR_SRC_JIT_H_
