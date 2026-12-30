#include "runtime.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "code_cache.h"
#include "deopt.h"
#include "internal/pycore_ceval.h"        // pending requests, recursion
#include "internal/pycore_function.h"     // _PyFunction_Vectorcall
#include "internal/pycore_instruments.h"  // the monitoring tables
#include "internal/pycore_interp.h"       // PyInterpreterState
#include "internal/pycore_pystate.h"      // _PyThreadState_GET
#include "internal/pycore_qsbr.h"         // what a quiescent state writes
#include "internal/pycore_tstate.h"       // _PyThreadStateImpl
#include "record.h"

namespace quasar {
namespace {

// The bits of eval_breaker that are requests pending for the thread. The rest
// is the version of the monitoring state.
constexpr std::uintptr_t kRequests = _PY_EVAL_EVENTS_MASK;

// Whether a tool other than the one that detects hot code has an event in
// `tools`.
bool OtherTools(const std::uint8_t (&tools)[_PY_MONITORING_UNGROUPED_EVENTS]) {
  unsigned any = 0;
  for (const std::uint8_t set : tools) {
    any |= set;
  }
  return (any & ~(1U << PY_MONITORING_OPTIMIZER_ID)) != 0;
}

// Whether only the interpreter may run `code` as things stand: a tool watches
// it, and compiled code raises no events, or a frame evaluator is installed
// (PEP 523).
bool MustInterpret(PyThreadState* tstate, PyCodeObject* code) {
  const PyInterpreterState* interp = tstate->interp;
  if (interp->eval_frame != nullptr || OtherTools(interp->monitors.tools)) {
    return true;
  }
  const auto* local =
      static_cast<const _PyCoMonitoringData*>(_Py_atomic_load_ptr_acquire(
          static_cast<const void*>(&code->_co_monitoring)));
  return local != nullptr && OtherTools(local->local_monitors.tools);
}

// --- What compiled code calls ------------------------------------------------

void IncRef(PyObject* object) { Py_INCREF(object); }

void DecRef(PyObject* object) { Py_DECREF(object); }

// Raises what LOAD_FAST_CHECK raises for an unbound local.
void UnboundLocal(_PyInterpreterFrame* frame, int local) {
  PyObject* names = _PyFrame_GetCode(frame)->co_localsplusnames;
  _PyEval_FormatExcCheckArg(
      _PyThreadState_GET(), PyExc_UnboundLocalError,
      "cannot access local variable '%s' where it is not associated with a "
      "value",
      PyTuple_GET_ITEM(names, local));
}

// `s += t`, where the str on the left is also what the local holds: the local
// gives its reference up first, so that the append can happen in place, as the
// interpreter's does. Returns 0 if this is not that case, else consumes both
// operands and returns 1, or -1 with an exception set.
int Append(_PyStackRef* operands, _PyStackRef* local) {
  if (PyStackRef_AsPyObjectBorrow(*local) !=
          PyStackRef_AsPyObjectBorrow(operands[0]) ||
      !PyUnicode_CheckExact(PyStackRef_AsPyObjectBorrow(operands[1]))) {
    return 0;
  }
  PyObject* target = PyStackRef_AsPyObjectSteal(*local);
  *local = PyStackRef_NULL;
  // A reference of its own: in `s += s` it keeps the string from being resized,
  // and so moved, while it is being read (CPython gh-143403).
  PyObject* right = PyStackRef_AsPyObjectSteal(operands[1]);
  PyStackRef_CLOSE(operands[0]);
  PyUnicode_Append(&target, right);
  Py_DECREF(right);
  if (target == nullptr) {
    return -1;
  }
  *local = PyStackRef_FromPyObjectSteal(target);
  return 1;
}

// The slow side of a periodic check, taken when a request is pending or the
// monitoring state is not the one the code was last checked under.
Periodic PeriodicCheck(PyThreadState* tstate, Record* record,
                       _PyInterpreterFrame* frame) {
  std::uintptr_t breaker =
      _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker);
  if ((breaker & kRequests) != 0) {
    // Signals, stop-the-world, collections and calls from other threads.
    if (_Py_HandlePending(tstate) != 0) {
      return Periodic::kRaise;
    }
    breaker = _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker);
  }
  if (MustInterpret(tstate, _PyFrame_GetCode(frame))) {
    return Periodic::kDeoptimize;
  }
  record->version.store(breaker & ~kRequests, std::memory_order_relaxed);
  return Periodic::kContinue;
}

// --- Calls ------------------------------------------------------------------

// Takes a call on from what its compiled code returned.
PyObject* Finish(PyThreadState* tstate, _PyInterpreterFrame* frame,
                 ExitStatus exit) {
  switch (exit) {
    case ExitStatus::kReturned: {
      PyObject* result = PyStackRef_AsPyObjectSteal(*--frame->stackpointer);
      LeaveFrame(tstate, frame);
      return result;
    }
    case ExitStatus::kRaised:
      return Resume(tstate, frame, /*raised=*/true);
    case ExitStatus::kDeoptimized:
      Counts().deopts.fetch_add(1, std::memory_order_relaxed);
      break;
    case ExitStatus::kNotEntered:
      break;  // discarded since the call looked; the frame is untouched
  }
  if (!PrepareToResume(tstate, frame)) {
    LeaveFrame(tstate, frame);
    return nullptr;
  }
  return Resume(tstate, frame);
}

// The vectorcall of a function whose code has been compiled.
PyObject* CompiledCall(PyObject* callable, PyObject* const* args,
                       std::size_t nargsf, PyObject* kwnames) {
  PyThreadState* tstate = _PyThreadState_GET();
  auto* func = reinterpret_cast<PyFunctionObject*>(callable);
  auto* code = reinterpret_cast<PyCodeObject*>(func->func_code);
  Record* record = RecordOf(code);
  if (record == nullptr ||
      record->block.load(std::memory_order_relaxed) == nullptr ||
      MustInterpret(tstate, code)) {
    return _PyFunction_Vectorcall(callable, args, nargsf, kwnames);
  }
  // The two checks of any call into the interpreter: the C stack, then the
  // depth of Python calls.
  if (_Py_EnterRecursiveCallTstate(tstate, "") != 0) {
    return nullptr;
  }
  _PyInterpreterFrame* frame =
      EnterFrame(tstate, func, args,
                 static_cast<std::size_t>(PyVectorcall_NARGS(nargsf)), kwnames);
  if (frame == nullptr) {
    return nullptr;
  }
  if (_PyFrame_GetCode(frame) != code) {
    // __code__ was replaced while the arguments were bound: start over. The
    // record must not be touched, as nothing may keep its code alive.
    LeaveFrame(tstate, frame);
    return _PyFunction_Vectorcall(callable, args, nargsf, kwnames);
  }
  if (tstate->py_recursion_remaining-- <= 0 &&
      _Py_CheckRecursiveCallPy(tstate) != 0) {
    ++tstate->py_recursion_remaining;
    LeaveFrame(tstate, frame);
    return nullptr;
  }
  ExitStatus exit = ExitStatus::kNotEntered;
  {
    const Activation activation(record->block);
    if (const CodeBlock* block = activation.block()) {
      exit = Invoke<CompiledCode>(
          *block, static_cast<void*>(frame), static_cast<void*>(tstate),
          static_cast<const void*>(_PyFrame_GetBytecode(frame)),
          std::uint64_t{0}, static_cast<void*>(record));
    }
  }
  // Given back first: resuming counts the frame again.
  ++tstate->py_recursion_remaining;
  return Finish(tstate, frame, exit);
}

template <typename Function>
std::uintptr_t Address(Function* function) {
  return reinterpret_cast<std::uintptr_t>(function);
}

}  // namespace

Layout RuntimeLayout() {
  // Generated code reads and writes these as plain words.
  static_assert(sizeof(Record::version) == sizeof(std::uintptr_t) &&
                sizeof(Record::countdown) == sizeof(std::int64_t));
  static_assert(std::atomic<std::uintptr_t>::is_always_lock_free &&
                std::atomic<std::int64_t>::is_always_lock_free);
  // The code reads all of a code object's local monitors at the start of its
  // monitoring data, as two words.
  static_assert(offsetof(_PyCoMonitoringData, local_monitors) == 0 &&
                sizeof(_Py_LocalMonitors) == 16);
  return {
      .frame_instr_ptr = offsetof(_PyInterpreterFrame, instr_ptr),
      .frame_stackpointer = offsetof(_PyInterpreterFrame, stackpointer),
      .frame_localsplus = offsetof(_PyInterpreterFrame, localsplus),
      .object_type = offsetof(PyObject, ob_type),
      .tstate_eval_breaker = offsetof(PyThreadState, eval_breaker),
      .tstate_qsbr = offsetof(_PyThreadStateImpl, qsbr),
      .qsbr_seq = offsetof(_qsbr_thread_state, seq),
      .qsbr_shared = offsetof(_qsbr_thread_state, shared),
      .shared_write_sequence = offsetof(_qsbr_shared, wr_seq),
      .record_version = offsetof(Record, version),
      .record_countdown = offsetof(Record, countdown),
  };
}

Helpers RuntimeHelpers() {
  return {
      .incref = Address(IncRef),
      .decref = Address(DecRef),
      .positive = Address(PyNumber_Positive),
      .negative = Address(PyNumber_Negative),
      .invert = Address(PyNumber_Invert),
      .is_true = Address(PyObject_IsTrue),
      .rich_compare = Address(PyObject_RichCompare),
      .unbound_local = Address(UnboundLocal),
      .append = Address(Append),
      .periodic = Address(PeriodicCheck),
  };
}

void Install(PyFunctionObject* func) {
  if (PyVectorcall_Function(reinterpret_cast<PyObject*>(func)) ==
      _PyFunction_Vectorcall) {
    PyFunction_SetVectorcall(func, CompiledCall);
  }
}

void Uninstall(PyFunctionObject* func) {
  if (PyVectorcall_Function(reinterpret_cast<PyObject*>(func)) ==
      CompiledCall) {
    PyFunction_SetVectorcall(func, _PyFunction_Vectorcall);
  }
}

}  // namespace quasar
