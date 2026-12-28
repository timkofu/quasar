#include "test_hooks.h"

#include <cstddef>
#include <cstdint>
#include <span>

#include "code_hooks.h"
#include "deopt.h"
#include "feedback.h"
#include "hardware.h"
#include "hot_detection.h"
#include "internal/pycore_frame.h"   // struct _frame
#include "internal/pycore_tstate.h"  // _PyThreadStateImpl

namespace quasar {
namespace {

// Two markers stand for the stack entries that are not objects: NULL, and the
// tagged integers that index a loop over a list or tuple.
constexpr char kNullName[] = "quasar.NULL";
constexpr char kTaggedIntName[] = "quasar.tagged_int";
// The function attribute that holds deopt_on_call()'s `state`.
constexpr char kStateName[] = "__quasar_state__";
// Code that suspends and resumes, which needs more than a frame.
constexpr unsigned kSuspends = unsigned{CO_GENERATOR} | unsigned{CO_COROUTINE} |
                               unsigned{CO_ASYNC_GENERATOR};

_PyStackRef ToStackRef(PyObject* value) {
  if (PyCapsule_IsValid(value, kNullName)) {
    return PyStackRef_NULL;
  }
  if (PyCapsule_IsValid(value, kTaggedIntName)) {
    return PyStackRef_TagInt(reinterpret_cast<std::intptr_t>(
                                 PyCapsule_GetPointer(value, kTaggedIntName)) -
                             1);
  }
  return PyStackRef_FromPyObjectNew(value);
}

// Writes a state, (offset, locals, stack), into `frame`. Returns false with an
// exception set.
bool ApplyState(_PyInterpreterFrame* frame, int offset, PyObject* locals,
                PyObject* stack) {
  PyCodeObject* code = _PyFrame_GetCode(frame);
  const Py_ssize_t nlocals = PyTuple_GET_SIZE(locals);
  const Py_ssize_t depth = PyTuple_GET_SIZE(stack);
  const Py_ssize_t size =
      Py_SIZE(code) * static_cast<Py_ssize_t>(sizeof(_Py_CODEUNIT));
  // These keep the writes and the next instruction fetch in bounds.
  if (nlocals != code->co_nlocalsplus || depth > code->co_stacksize ||
      offset < 0 || offset >= size ||
      offset % static_cast<int>(sizeof(_Py_CODEUNIT)) != 0) {
    PyErr_SetString(PyExc_ValueError, "the state does not fit the frame");
    return false;
  }
  _PyStackRef* refs = PyMem_New(_PyStackRef, nlocals + depth);
  if (refs == nullptr) {
    PyErr_NoMemory();
    return false;
  }
  for (Py_ssize_t i = 0; i < nlocals; ++i) {
    refs[i] = ToStackRef(PyTuple_GET_ITEM(locals, i));
  }
  for (Py_ssize_t i = 0; i < depth; ++i) {
    refs[nlocals + i] = ToStackRef(PyTuple_GET_ITEM(stack, i));
  }
  const std::span all(refs, static_cast<std::size_t>(nlocals + depth));
  RestoreFrame(frame, offset, all.first(static_cast<std::size_t>(nlocals)),
               all.subspan(static_cast<std::size_t>(nlocals)));
  PyMem_Free(refs);
  return true;
}

// The vectorcall that deopt_on_call() installs.
PyObject* DeoptingCall(PyObject* callable, PyObject* const* args,
                       std::size_t nargsf, PyObject* kwnames) {
  PyObject* state = PyObject_GetAttrString(callable, kStateName);
  if (state == nullptr) {
    return nullptr;
  }
  PyThreadState* tstate = PyThreadState_Get();
  const auto nargs = static_cast<std::size_t>(PyVectorcall_NARGS(nargsf));
  _PyInterpreterFrame* frame =
      EnterFrame(tstate, reinterpret_cast<PyFunctionObject*>(callable), args,
                 nargs, kwnames);
  if (frame == nullptr) {
    Py_DECREF(state);
    return nullptr;
  }
  // `state` is the stand-in for compiled code: it runs with the frame pushed.
  PyObject* result = PyObject_Vectorcall(state, args, nargs, kwnames);
  Py_DECREF(state);
  int offset = 0;
  PyObject* locals = nullptr;
  PyObject* stack = nullptr;
  const bool restored =
      result != nullptr &&
      PyArg_ParseTuple(result, "iO!O!", &offset, &PyTuple_Type, &locals,
                       &PyTuple_Type, &stack) != 0 &&
      PrepareToResume(tstate, frame) &&
      ApplyState(frame, offset, locals, stack);
  Py_XDECREF(result);
  if (!restored) {
    LeaveFrame(tstate, frame);
    return nullptr;
  }
  return Resume(tstate, frame);
}

PyObject* DeoptOnCall(PyObject* /*module*/, PyObject* args) {
  PyObject* func = nullptr;
  PyObject* state = nullptr;
  if (PyArg_ParseTuple(args, "O!O", &PyFunction_Type, &func, &state) == 0) {
    return nullptr;
  }
  const auto* code = reinterpret_cast<PyCodeObject*>(PyFunction_GET_CODE(func));
  if ((static_cast<unsigned>(code->co_flags) & kSuspends) != 0) {
    PyErr_SetString(PyExc_TypeError, "generators are not supported");
    return nullptr;
  }
  if (PyObject_SetAttrString(func, kStateName, state) != 0) {
    return nullptr;
  }
  PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(func),
                           DeoptingCall);
  Py_RETURN_NONE;
}

PyObject* DeoptFrame(PyObject* /*module*/, PyObject* args) {
  PyObject* code = nullptr;
  PyObject* locals = nullptr;
  PyObject* stack = nullptr;
  int offset = 0;
  if (PyArg_ParseTuple(args, "O!iO!O!", &PyCode_Type, &code, &offset,
                       &PyTuple_Type, &locals, &PyTuple_Type, &stack) == 0) {
    return nullptr;
  }
  PyThreadState* tstate = PyThreadState_Get();
  // Only instrumentation reads instr_ptr and the stack back from the frame when
  // its callback returns. Anywhere else the interpreter would carry on with its
  // own copies, over a stack that had changed under it.
  if (tstate->tracing == 0) {
    PyErr_SetString(PyExc_RuntimeError,
                    "deopt_frame() needs a sys.monitoring callback");
    return nullptr;
  }
  for (_PyInterpreterFrame* frame = tstate->current_frame; frame != nullptr;
       frame = frame->previous) {
    if (PyStackRef_AsPyObjectBorrow(frame->f_executable) == code) {
      if (!ApplyState(frame, offset, locals, stack)) {
        return nullptr;
      }
      Py_RETURN_NONE;
    }
  }
  PyErr_SetString(PyExc_RuntimeError, "no frame is running that code");
  return nullptr;
}

PyObject* OnThreadBytecode(PyObject* /*module*/, PyObject* arg) {
  if (!PyFrame_Check(arg)) {
    PyErr_SetString(PyExc_TypeError, "expected a frame");
    return nullptr;
  }
  _PyInterpreterFrame* frame = reinterpret_cast<PyFrameObject*>(arg)->f_frame;
  PyThreadState* tstate = PyThreadState_Get();
  PyCodeObject* code = _PyFrame_GetCode(frame);
  const _Py_CODEUNIT* bytecode = _PyCode_GetTLBCFast(tstate, code);
  const bool own =
      frame->tlbc_index ==
          reinterpret_cast<_PyThreadStateImpl*>(tstate)->tlbc_index &&
      bytecode != nullptr && frame->instr_ptr >= bytecode &&
      frame->instr_ptr < bytecode + Py_SIZE(code);
  return PyBool_FromLong(own ? 1 : 0);
}

PyObject* TaggedInt(PyObject* /*module*/, PyObject* arg) {
  const Py_ssize_t value = PyNumber_AsSsize_t(arg, PyExc_OverflowError);
  if (value < 0) {
    if (PyErr_Occurred() == nullptr) {
      PyErr_SetString(PyExc_ValueError, "expected an index");
    }
    return nullptr;
  }
  // The pointer is only a payload, off by one because it must not be null.
  return PyCapsule_New(
      // NOLINTNEXTLINE(performance-no-int-to-ptr)
      reinterpret_cast<void*>(static_cast<std::intptr_t>(value) + 1),
      kTaggedIntName, nullptr);
}

PyObject* DetectHot(PyObject* /*module*/, PyObject* args) {
  PyObject* sink = nullptr;
  unsigned int threshold = 0;
  if (PyArg_ParseTuple(args, "OI", &sink, &threshold) == 0) {
    return nullptr;
  }
  if (threshold == 0) {
    PyErr_SetString(PyExc_ValueError, "the threshold must be at least 1");
    return nullptr;
  }
  if (!StartHotDetection(sink, threshold)) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

PyObject* StopDetecting(PyObject* /*module*/, PyObject* /*unused*/) {
  if (!StopHotDetection()) {
    return nullptr;
  }
  Py_RETURN_NONE;
}

// The snapshot as bytes, laid out like co_code.
PyObject* SnapshotFeedbackBytes(PyObject* /*module*/, PyObject* code) {
  if (!PyCode_Check(code)) {
    PyErr_SetString(PyExc_TypeError, "expected a code object");
    return nullptr;
  }
  auto* object = reinterpret_cast<PyCodeObject*>(code);
  const auto size = static_cast<std::size_t>(Py_SIZE(object));
  PyObject* bytes = PyBytes_FromStringAndSize(
      nullptr, static_cast<Py_ssize_t>(size * sizeof(_Py_CODEUNIT)));
  if (bytes == nullptr) {
    return nullptr;
  }
  SnapshotFeedback(
      PyThreadState_Get(), object,
      {reinterpret_cast<_Py_CODEUNIT*>(PyBytes_AS_STRING(bytes)), size});
  return bytes;
}

PyObject* Bool(bool value) { return PyBool_FromLong(value ? 1 : 0); }

PyObject* DescribeHardware(PyObject* /*module*/, PyObject* /*unused*/) {
  const Hardware& machine = Machine();
  const auto size = [](const Cache& cache) {
    return static_cast<Py_ssize_t>(cache.size);
  };
  // "N" takes over the references that Bool() returns.
  return Py_BuildValue(
      "{s:s,s:I,s:I,s:I,s:I,s:I,s:N,s:N,s:N,s:N,"
      "s:n,s:n,s:n,s:n,s:I,s:k,s:k,s:s,s:I}",
      "cpu", machine.cpu.c_str(), "cpus", machine.cpus, "mhz", machine.mhz,
      "general_registers", machine.general_registers, "vector_registers",
      machine.vector_registers, "vector_bits", machine.vector_bits, "avx",
      Bool(machine.avx), "avx2", Bool(machine.avx2), "avx512",
      Bool(machine.avx512), "apx", Bool(machine.apx), "l1d", size(machine.l1d),
      "l1i", size(machine.l1i), "l2", size(machine.l2), "l3", size(machine.l3),
      "cache_line", machine.l1d.line, "memory", machine.memory, "memory_limit",
      machine.memory_limit, "memory_type", machine.memory_type.c_str(),
      "memory_mts", machine.memory_mts);
}

PyMethodDef methods[] = {
    {"deopt_on_call", DeoptOnCall, METH_VARARGS,
     "deopt_on_call(func, state): each call of func enters a frame, gets\n"
     "(offset, locals, stack) from state(*args) and resumes there."},
    {"deopt_frame", DeoptFrame, METH_VARARGS,
     "deopt_frame(code, offset, locals, stack): from a sys.monitoring\n"
     "callback, rewrites the running frame of code."},
    {"on_thread_bytecode", OnThreadBytecode, METH_O,
     "Whether a frame runs this thread's copy of its bytecode."},
    {"tagged_int", TaggedInt, METH_O,
     "A stack entry holding a tagged integer."},
    {"detect_hot", DetectHot, METH_VARARGS,
     "detect_hot(sink, threshold): calls sink(function, None) or\n"
     "sink(code, loop_header_offset) for sites that run threshold times."},
    {"stop_detecting", StopDetecting, METH_NOARGS, "Ends detect_hot()."},
    {"snapshot_feedback", SnapshotFeedbackBytes, METH_O,
     "This thread's type feedback for a code object, laid out like co_code."},
    {"hardware", DescribeHardware, METH_NOARGS,
     "What Quasar found out about this machine."},
    {nullptr, nullptr, 0, nullptr},
};

}  // namespace

bool AddTestHooks(PyObject* module) {
  // Only the capsule's name matters; the pointer just has to be non-null.
  static char null_target = 0;
  return PyModule_AddFunctions(module, methods) == 0 && AddCodeHooks(module) &&
         PyModule_Add(module, "NULL",
                      PyCapsule_New(&null_target, kNullName, nullptr)) == 0;
}

}  // namespace quasar
