// Private functions of `_quasar` that run generated code as the compiler's
// output will run: published in the code cache, entered through a swapped
// vectorcall, replaced and freed while other threads call it.

#ifndef QUASAR_SRC_CODE_HOOKS_H_
#define QUASAR_SRC_CODE_HOOKS_H_

#include <Python.h>

namespace quasar {

// Adds the hooks to `module`. Returns false with an exception set.
bool AddCodeHooks(PyObject* module);

}  // namespace quasar

#endif  // QUASAR_SRC_CODE_HOOKS_H_
