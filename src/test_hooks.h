// Private functions of `_quasar` through which the Python tests drive parts of
// the JIT that have no compiled code to drive them yet.
//
// They trust their caller: a wrong bytecode offset or stack crashes the
// interpreter.

#ifndef QUASAR_SRC_TEST_HOOKS_H_
#define QUASAR_SRC_TEST_HOOKS_H_

#include <Python.h>

namespace quasar {

// Adds the hooks to `module`. Returns false with an exception set.
bool AddTestHooks(PyObject* module);

}  // namespace quasar

#endif  // QUASAR_SRC_TEST_HOOKS_H_
