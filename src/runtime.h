// The running side of compiled code: what it reads, what it calls, and how a
// call of a function or a running loop gets into it and out again.
#ifndef QUASAR_SRC_RUNTIME_H_
#define QUASAR_SRC_RUNTIME_H_

#include <Python.h>

#include <cstdint>

#include "codegen.h"
#include "record.h"

struct _PyInterpreterFrame;

namespace quasar {

// Where generated code finds what it reads and writes.
Layout RuntimeLayout();

// The functions generated code calls.
Helpers RuntimeHelpers();

// Sends calls of `func` to the compiled code of its code object, whenever there
// is some. A function that already has another vectorcall is left alone.
// Stops the world.
void Install(PyFunctionObject* func);

// Gives `func` its own vectorcall back. Stops the world.
void Uninstall(PyFunctionObject* func);

// On-stack replacement: runs the compiled code of `record` on `frame`, the
// frame the interpreter is running, from the loop header at code unit `offset`.
// For use in the monitoring callback of a jump to that header. Afterwards the
// interpreter goes on from wherever the frame has been left, which is where it
// was if nothing could run. Returns false with an exception set if the compiled
// code raised.
bool EnterLoop(PyThreadState* tstate, _PyInterpreterFrame* frame,
               Record& record, std::uint32_t offset);

}  // namespace quasar

#endif  // QUASAR_SRC_RUNTIME_H_
