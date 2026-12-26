// Type feedback: what the specializing interpreter has learned about a code
// object, copied so that the compiler can read it while the program runs on.
//
// A snapshot has the shape of the bytecode, one code unit per unit, so it is
// read with the same offsets. Each instruction holds either
//   * the specialized opcode the thread was running, with its inline cache, or
//   * the plain opcode, as co_code has it, with a zeroed cache.
// Instrumentation is stripped, and so is the counter that leads every inline
// cache, which says nothing about types.
//
// In the free-threaded build each thread specializes its own copy of the
// bytecode, so this is the feedback of the calling thread's copy alone. CPython
// reuses the copy of a finished thread for a new one, so the copy can also hold
// what an earlier thread learned.
//
// Cache entries are raw bits. Some hold borrowed object pointers (the
// descriptor of an attribute load), valid only while the version cached beside
// them still matches: check that before following one.

#ifndef QUASAR_SRC_FEEDBACK_H_
#define QUASAR_SRC_FEEDBACK_H_

#include <Python.h>

#include <span>

#include "internal/pycore_code.h"

namespace quasar {

// Fills `out`, which must hold Py_SIZE(code) units, from the calling thread's
// bytecode. A thread with no copy of the code yet yields no feedback.
//
// Needs no stop-the-world. Only the owning thread specializes its copy, and
// whoever else rewrites bytecode (sys.monitoring) stops the world first, which
// cannot happen here: this runs no Python code and reaches no safepoint.
void SnapshotFeedback(PyThreadState* tstate, PyCodeObject* code,
                      std::span<_Py_CODEUNIT> out);

}  // namespace quasar

#endif  // QUASAR_SRC_FEEDBACK_H_
