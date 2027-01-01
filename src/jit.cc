#include "jit.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "compiler.h"
#include "hot_detection.h"
#include "internal/pycore_interpframe.h"  // the running frame
#include "record.h"
#include "runtime.h"

namespace quasar {
namespace {

// Set before detection starts.
constinit std::atomic<std::uint32_t> stress{0};

// Compiles `code` unless that is decided, and leaves its record in `record`.
// An error on the way is dropped: the program did nothing to raise it, and goes
// on interpreted.
Compiled CompileHot(PyCodeObject* code, Record*& record) {
  record = EnsureRecord(code);
  const Compiled outcome =
      record == nullptr
          ? Compiled::kFailed
          : Compile(code, *record,
                    {.stress = stress.load(std::memory_order_relaxed)});
  if (outcome == Compiled::kFailed) {
    PyErr_Clear();
  }
  return outcome;
}

// A function got hot: compiles it and sends its calls to the compiled code.
// Returns whether it is worth hearing of again.
bool HotFunction(PyFunctionObject* func) {
  // Held, as func may be given other code while this one is compiled.
  auto* code = reinterpret_cast<PyCodeObject*>(
      Py_NewRef(PyFunction_GET_CODE(reinterpret_cast<PyObject*>(func))));
  Record* record = nullptr;
  const Compiled outcome = CompileHot(code, record);
  if (outcome == Compiled::kDone) {
    Install(func);
  }
  Py_DECREF(code);
  return outcome == Compiled::kBusy;
}

// A loop of `code` got hot, in the frame now running: compiles the code and
// moves the loop whose header is at code unit `offset` into it. Returns True to
// hear of the loop again, False not to, or nullptr with the exception that the
// loop raised.
PyObject* HotLoop(PyCodeObject* code, std::uint32_t offset) {
  PyThreadState* tstate = PyThreadState_Get();
  _PyInterpreterFrame* frame = tstate->current_frame;
  if (frame == nullptr || PyStackRef_AsPyObjectBorrow(frame->f_executable) !=
                              reinterpret_cast<PyObject*>(code)) {
    Py_RETURN_FALSE;
  }
  const Record* known = RecordOf(code);
  const bool fresh = known == nullptr ||
                     known->block.load(std::memory_order_relaxed) == nullptr;
  Record* record = nullptr;
  const Compiled outcome = CompileHot(code, record);
  if (outcome != Compiled::kDone) {
    return PyBool_FromLong(outcome == Compiled::kBusy ? 1 : 0);
  }
  // Later calls can start in the compiled code without getting hot first. Only
  // as the code is compiled: an install stops the world, and code that makes a
  // new function object for every run of this loop must not pay that each time.
  PyObject* func = PyStackRef_AsPyObjectBorrow(frame->f_funcobj);
  if (fresh && PyFunction_Check(func) &&
      PyFunction_GET_CODE(func) == reinterpret_cast<PyObject*>(code)) {
    Install(reinterpret_cast<PyFunctionObject*>(func));
  }
  if (!EnterLoop(tstate, frame, *record, offset)) {
    return nullptr;
  }
  // Still of interest: the interpreter runs the loop again after a
  // deoptimization, and in frames of functions whose calls do not come here.
  Py_RETURN_TRUE;
}

// What hot detection reports to: (function, None), or (code, offset) for a
// loop, the offset in bytes.
PyObject* OnHot(PyObject* /*self*/, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs == 2 && args[1] == Py_None && PyFunction_Check(args[0])) {
    return PyBool_FromLong(
        HotFunction(reinterpret_cast<PyFunctionObject*>(args[0])) ? 1 : 0);
  }
  if (nargs == 2 && PyCode_Check(args[0]) && PyLong_Check(args[1])) {
    const std::size_t offset = PyLong_AsSize_t(args[1]);
    if (PyErr_Occurred() != nullptr) {
      return nullptr;
    }
    return HotLoop(reinterpret_cast<PyCodeObject*>(args[0]),
                   static_cast<std::uint32_t>(offset / sizeof(_Py_CODEUNIT)));
  }
  PyErr_SetString(PyExc_TypeError, "expected a hot function or loop");
  return nullptr;
}

PyMethodDef on_hot = {"quasar_on_hot", _PyCFunction_CAST(OnHot), METH_FASTCALL,
                      nullptr};

}  // namespace

bool StartJit(const JitOptions& options) {
  stress.store(options.stress, std::memory_order_relaxed);
  PyObject* sink = PyCFunction_New(&on_hot, nullptr);
  if (sink == nullptr) {
    return false;
  }
  const bool started = StartHotDetection(sink, options.threshold);
  Py_DECREF(sink);
  return started;
}

}  // namespace quasar
