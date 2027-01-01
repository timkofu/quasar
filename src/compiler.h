// Compiling a code object: bytecode to IR to machine code in the code cache.
#ifndef QUASAR_SRC_COMPILER_H_
#define QUASAR_SRC_COMPILER_H_

#include <Python.h>

#include <cstdint>

#include "record.h"

namespace quasar {

enum class Compiled : std::uint8_t {
  kDone,     // the record has code
  kRefused,  // it cannot be compiled: the record says why
  kBusy,     // another thread is compiling or discarding it
  kNoRoom,   // the code cache is full of code that is still wanted
  kFailed,   // an exception is set
};

struct CompileOptions {
  // For tests: count the bytecode boundaries that the code passes and
  // deoptimize at this one, the first being 1. 0 leaves the counting out.
  std::int64_t deopt_after = 0;
  // For tests: when above 0, deoptimize at one of the first `stress`
  // boundaries, and after each deoptimization count down to another one.
  // Takes the place of deopt_after.
  std::uint32_t stress = 0;
};

// Compiles `code`, whose record is `record`, unless that is done or decided.
// The caller holds a reference to `code`, which keeps the record alive, and has
// an attached thread state. That is detached for the longer part of the work.
Compiled Compile(PyCodeObject* code, Record& record,
                 const CompileOptions& options = {});

// Drops the compiled code, if there is any, so that the code object can be
// compiled again. Calls that are running it go on.
void Discard(Record& record);

}  // namespace quasar

#endif  // QUASAR_SRC_COMPILER_H_
