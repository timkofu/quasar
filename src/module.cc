// The `_quasar` extension module: Quasar's entry point into CPython.
//
// It stays thin on purpose. This file owns what faces the interpreter (module
// definition, argument handling, one-time setup in activate()). The parts of
// the JIT that need no interpreter (the IR, the code cache, finding out what
// the hardware is) do not include Python.h, so they are unit tested without
// one.
//
// Two slots below are load-bearing; do not drop them as boilerplate:
//
//  * Py_mod_gil = Py_MOD_GIL_NOT_USED. Without it, importing this module makes
//    a free-threaded interpreter silently re-enable the GIL for the whole
//    process, which defeats the purpose of Quasar. tests/python guards this.
//  * Py_mod_multiple_interpreters = NOT_SUPPORTED. The JIT will hook
//    process-wide interpreter state and does not coordinate across
//    subinterpreters, so importing from one must fail loudly.

#include <Python.h>

#include <atomic>

#include "hardware.h"
#include "test_hooks.h"

// Quasar puts 64-bit machine code into a 64-bit process. CMakeLists.txt
// refuses anything else; this holds for a build that does not go through it.
#ifndef __x86_64__
#error "Quasar is x64 only"
#endif
static_assert(sizeof(void*) == 8, "Quasar is 64-bit only");

namespace {

// Quasar is activated at most once per process. exchange() makes the "first
// call wins" decision atomic: threads racing on their first activate() cannot
// both run the one-time setup.
std::atomic<bool> active{false};

PyObject* Activate(PyObject* /*module*/, PyObject* /*unused*/) {
  if (!active.exchange(true, std::memory_order_acq_rel)) {
    // One-time setup. What gets sized by the hardware takes it from here.
    quasar::Machine();
  }
  Py_RETURN_NONE;
}

// Private, for tests: has activate() run in this process?
PyObject* IsActive(PyObject* /*module*/, PyObject* /*unused*/) {
  return PyBool_FromLong(active.load(std::memory_order_acquire));
}

PyMethodDef methods[] = {
    {"activate", Activate, METH_NOARGS,
     "Turns the JIT on for this process. Idempotent."},
    {"is_active", IsActive, METH_NOARGS,
     "Returns whether activate() has run in this process."},
    {nullptr, nullptr, 0, nullptr},
};

// QUASAR_VERSION is defined by CMake from version.txt.
int Exec(PyObject* module) {
  if (PyModule_AddStringConstant(module, "__version__", QUASAR_VERSION) != 0) {
    return -1;
  }
  return quasar::AddTestHooks(module) ? 0 : -1;
}

PyModuleDef_Slot slots[] = {
    {Py_mod_exec, reinterpret_cast<void*>(Exec)},
    {Py_mod_multiple_interpreters, Py_MOD_MULTIPLE_INTERPRETERS_NOT_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, nullptr},
};

PyModuleDef module_def = {
    PyModuleDef_HEAD_INIT,
    /*m_name=*/"quasar._quasar",
    /*m_doc=*/"Native core of Quasar.",
    /*m_size=*/0,
    /*m_methods=*/methods,
    /*m_slots=*/slots,
    /*m_traverse=*/nullptr,
    /*m_clear=*/nullptr,
    /*m_free=*/nullptr,
};

}  // namespace

// Multi-phase initialization: the interpreter creates the module from the
// definition and then runs the Py_mod_exec slot.
//
// The double underscore is not a typo: CPython looks the entry point up as
// "PyInit_" + the module's name, and the module is called `_quasar`.
// NOLINTNEXTLINE(bugprone-reserved-identifier)
PyMODINIT_FUNC PyInit__quasar() { return PyModuleDef_Init(&module_def); }
