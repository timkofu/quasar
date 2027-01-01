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
#include "opcode_ids.h"                   // INSTRUMENTED_LINE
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

// --- Into and out of compiled code -------------------------------------------

// Runs the record's code on `frame`, if it still has any.
Exit Run(PyThreadState* tstate, _PyInterpreterFrame* frame, Record& record,
         std::uint64_t entry_offset) {
  const Activation activation(record.block);
  const CodeBlock* block = activation.block();
  if (block == nullptr) {
    return {};  // not entered
  }
  return Invoke<CompiledCode>(
      *block, static_cast<void*>(frame), static_cast<void*>(tstate),
      static_cast<const void*>(_PyFrame_GetBytecode(frame)), entry_offset,
      static_cast<void*>(&record));
}

// Counts a deoptimization and, under stress, picks the boundary of the next.
void Deoptimized(Record& record) {
  const std::uint64_t before =
      Counts().deopts.fetch_add(1, std::memory_order_relaxed);
  const std::uint32_t stress = record.stress.load(std::memory_order_relaxed);
  if (stress > 0) {
    record.countdown.store(static_cast<std::int64_t>(1 + (before % stress)),
                           std::memory_order_relaxed);
  }
}

// The interpreter raises a line event when the instruction it is about to run
// is on another line than the one before it. Handed a frame in the middle, it
// takes the instruction there for the one before, and so misses an event that
// compiled code's last instruction calls for. This raises it. Returns false
// with an exception set if a tool's callback raised.
bool TellOfNewLine(PyThreadState* tstate, _PyInterpreterFrame* frame,
                   std::uint32_t previous) {
  _Py_CODEUNIT* here = frame->instr_ptr;
  if (previous == 0 || here->op.code != INSTRUMENTED_LINE) {
    return true;  // no tool wants lines here
  }
  // CPython decides whether the line is new.
  return _Py_call_instrumentation_line(
             tstate, frame, here,
             _PyFrame_GetBytecode(frame) + (previous - 1)) >= 0;
}

// A sys.monitoring callback runs with `tracing` raised, which silences events,
// and with `what_event` set, which lets code move a frame by setting its
// f_lineno. Compiled code entered from a callback is not part of it: it, and
// what it calls, must run as they would from the interpreter.
class OutsideCallback {
 public:
  explicit OutsideCallback(PyThreadState* tstate)
      : tstate_(tstate), what_event_(tstate->what_event) {
    tstate_->what_event = -1;
    PyThreadState_LeaveTracing(tstate_);
  }
  ~OutsideCallback() {
    PyThreadState_EnterTracing(tstate_);
    tstate_->what_event = what_event_;
  }
  OutsideCallback(const OutsideCallback&) = delete;
  OutsideCallback& operator=(const OutsideCallback&) = delete;

 private:
  PyThreadState* const tstate_;
  const int what_event_;
};

// --- Calls ------------------------------------------------------------------

// Takes a call on from what its compiled code returned.
PyObject* Finish(PyThreadState* tstate, _PyInterpreterFrame* frame,
                 Record& record, Exit exit) {
  switch (exit.status) {
    case ExitStatus::kReturned: {
      PyObject* result = PyStackRef_AsPyObjectSteal(*--frame->stackpointer);
      LeaveFrame(tstate, frame);
      return result;
    }
    case ExitStatus::kRaised:
      return Resume(tstate, frame, /*raised=*/true);
    case ExitStatus::kDeoptimized:
      Deoptimized(record);
      break;
    case ExitStatus::kNotEntered:
      break;  // discarded since the call looked; the frame is untouched
  }
  if (!PrepareToResume(tstate, frame)) {
    LeaveFrame(tstate, frame);
    return nullptr;
  }
  const bool told = TellOfNewLine(tstate, frame, exit.previous);
  return Resume(tstate, frame, /*raised=*/!told);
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
  const Exit exit = Run(tstate, frame, *record, /*entry_offset=*/0);
  // Given back first: resuming counts the frame again.
  ++tstate->py_recursion_remaining;
  return Finish(tstate, frame, *record, exit);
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

bool EnterLoop(PyThreadState* tstate, _PyInterpreterFrame* frame,
               Record& record, std::uint32_t offset) {
  // Entering is only sound under the callback of a jump, where the interpreter
  // takes the frame's instr_ptr back.
  if (tstate->tracing == 0 || tstate->what_event != PY_MONITORING_EVENT_JUMP ||
      MustInterpret(tstate, _PyFrame_GetCode(frame))) {
    return true;
  }
  const OutsideCallback outside(tstate);
  const Exit exit = Run(tstate, frame, record, offset);
  // However it left, the frame says where the interpreter goes on. A returned
  // value is on top of the stack, with instr_ptr at the instruction that
  // returns it.
  if (exit.status == ExitStatus::kDeoptimized) {
    Deoptimized(record);
    return TellOfNewLine(tstate, frame, exit.previous);
  }
  return exit.status != ExitStatus::kRaised;
}

}  // namespace quasar
