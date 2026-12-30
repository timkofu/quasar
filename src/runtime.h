// The running side of compiled code: what it reads, what it calls, and how a
// call of a function gets into it and out again.
#ifndef QUASAR_SRC_RUNTIME_H_
#define QUASAR_SRC_RUNTIME_H_

#include <Python.h>

#include "codegen.h"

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

}  // namespace quasar

#endif  // QUASAR_SRC_RUNTIME_H_
