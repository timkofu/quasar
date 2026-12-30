#include "deopt.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "internal/pycore_ceval.h"  // _PyEval_GetExecutableCode, eval breaker
#include "internal/pycore_code.h"   // _Py_Instrument
#include "internal/pycore_pyatomic_ft_wrappers.h"
#include "internal/pycore_tstate.h"  // _PyThreadStateImpl

namespace quasar {
namespace {

// Does what MAKE_CELL and COPY_FREE_VARS, which come before RESUME, do. Returns
// false with an exception set.
bool InitCells(_PyInterpreterFrame* frame) {
  const PyCodeObject* code = _PyFrame_GetCode(frame);
  PyObject* closure =
      PyFunction_GET_CLOSURE(PyStackRef_AsPyObjectBorrow(frame->f_funcobj));
  Py_ssize_t free_variable = 0;
  for (int i = 0; i < code->co_nlocalsplus; ++i) {
    const _PyLocals_Kind kind = _PyLocals_GetKind(code->co_localspluskinds, i);
    _PyStackRef& slot = frame->localsplus[i];
    if ((kind & CO_FAST_CELL) != 0) {
      // The slot holds the argument of that name, or NULL.
      PyObject* cell = PyCell_New(PyStackRef_AsPyObjectBorrow(slot));
      if (cell == nullptr) {
        return false;
      }
      const _PyStackRef argument = slot;
      slot = PyStackRef_FromPyObjectSteal(cell);
      PyStackRef_XCLOSE(argument);
    } else if ((kind & CO_FAST_FREE) != 0) {
      slot = PyStackRef_FromPyObjectNew(
          PyTuple_GET_ITEM(closure, free_variable++));
    }
  }
  return true;
}

// Whether a call passes exactly the positional parameters and there is nothing
// to collect, so that the arguments are the first locals as they stand.
bool IsPlainCall(const PyCodeObject* code, std::size_t nargs,
                 const PyObject* kwnames) {
  return kwnames == nullptr &&
         nargs == static_cast<std::size_t>(code->co_argcount) &&
         code->co_kwonlyargcount == 0 &&
         (static_cast<unsigned>(code->co_flags) &
          (unsigned{CO_VARARGS} | unsigned{CO_VARKEYWORDS})) == 0;
}

// Pushes a frame and binds the arguments the way CPython does for any call:
// defaults, *args, **kwargs and the errors. Returns nullptr with an exception
// set.
_PyInterpreterFrame* BindArguments(PyThreadState* tstate,
                                   PyFunctionObject* func,
                                   PyObject* const* args, std::size_t nargs,
                                   PyObject* kwnames) {
  const std::size_t total =
      nargs + (kwnames == nullptr
                   ? 0
                   : static_cast<std::size_t>(PyTuple_GET_SIZE(kwnames)));
  // CPython consumes the references it is given, so make new ones, and keep
  // small calls away from the allocator.
  std::array<_PyStackRef, 8> small;
  _PyStackRef* refs = small.data();
  if (total > small.size()) {
    refs = PyMem_New(_PyStackRef, total);
    if (refs == nullptr) {
      PyErr_NoMemory();
      return nullptr;
    }
  }
  for (std::size_t i = 0; i < total; ++i) {
    refs[i] = PyStackRef_FromPyObjectNew(args[i]);
  }
  _PyInterpreterFrame* frame = _PyEvalFramePushAndInit(
      tstate, PyStackRef_FromPyObjectNew(reinterpret_cast<PyObject*>(func)),
      nullptr, refs, nargs, kwnames, tstate->current_frame);
  if (refs != small.data()) {
    PyMem_Free(refs);
  }
  return frame;
}

}  // namespace

void LeaveFrame(PyThreadState* tstate, _PyInterpreterFrame* frame) {
  // Unlink first: clearing runs finalizers, which must not see a frame that is
  // half destroyed (CPython gh-99729).
  tstate->current_frame = frame->previous;
  _PyEval_FrameClearAndPop(tstate, frame);
}

_PyInterpreterFrame* EnterFrame(PyThreadState* tstate, PyFunctionObject* func,
                                PyObject* const* args, std::size_t nargs,
                                PyObject* kwnames) {
  auto* code = reinterpret_cast<PyCodeObject*>(func->func_code);
  _PyInterpreterFrame* frame = nullptr;
  if (IsPlainCall(code, nargs, kwnames) &&
      _PyThreadState_HasStackSpace(tstate, code->co_framesize)) {
    frame = _PyFrame_PushUnchecked(
        tstate, PyStackRef_FromPyObjectNew(reinterpret_cast<PyObject*>(func)),
        static_cast<int>(nargs), tstate->current_frame);
    for (std::size_t i = 0; i < nargs; ++i) {
      frame->localsplus[i] = PyStackRef_FromPyObjectNew(args[i]);
    }
  } else {
    frame = BindArguments(tstate, func, args, nargs, kwnames);
    if (frame == nullptr) {
      return nullptr;
    }
    code = _PyFrame_GetCode(frame);
  }
  // From here the garbage collector sees the frame's references.
  tstate->current_frame = frame;
  if ((code->co_ncellvars != 0 || code->co_nfreevars != 0) &&
      !InitCells(frame)) {
    LeaveFrame(tstate, frame);
    return nullptr;
  }
  // sys._getframe() and tracebacks skip a frame that has not reached its
  // RESUME.
  frame->instr_ptr += code->_co_firsttraceable;
  return frame;
}

bool PrepareToResume(PyThreadState* tstate, _PyInterpreterFrame* frame) {
  PyCodeObject* code = _PyFrame_GetCode(frame);
  // RESUME does the two things below, and a resume in the middle of the code
  // skips it.
  //
  // First, each thread runs its own copy of the bytecode and specializes it
  // without locking, so a frame must never run another thread's copy. A new
  // frame still points at the main copy if this thread has none yet.
  _Py_CODEUNIT* bytecode = _PyEval_GetExecutableCode(tstate, code);
  if (bytecode == nullptr) {
    return false;
  }
  const std::ptrdiff_t position =
      frame->instr_ptr - _PyFrame_GetBytecode(frame);
  frame->tlbc_index = reinterpret_cast<_PyThreadStateImpl*>(tstate)->tlbc_index;
  frame->instr_ptr = bytecode + position;
  // Second, it instruments code that has not run since monitoring changed.
  const std::uintptr_t version =
      _Py_atomic_load_uintptr_relaxed(&tstate->eval_breaker) &
      ~static_cast<std::uintptr_t>(_PY_EVAL_EVENTS_MASK);
  if (FT_ATOMIC_LOAD_UINTPTR_ACQUIRE(code->_co_instrumentation_version) !=
      version) {
    return _Py_Instrument(code, tstate->interp) == 0;
  }
  return true;
}

void RestoreFrame(_PyInterpreterFrame* frame, int offset,
                  std::span<_PyStackRef> locals, std::span<_PyStackRef> stack) {
  _PyStackRef* base = _PyFrame_Stackbase(frame);
  const auto depth = static_cast<std::size_t>(frame->stackpointer - base);
  const std::size_t shared = std::min(depth, stack.size());
  // Store every new value before releasing any old one: releasing can run
  // finalizers and the garbage collector, which must find a complete frame. The
  // old values come back in `locals` and `stack`.
  std::ranges::swap_ranges(locals, std::span(frame->localsplus, locals.size()));
  std::ranges::swap_ranges(stack.first(shared), std::span(base, shared));
  std::ranges::copy(stack.subspan(shared), base + shared);
  frame->stackpointer = base + stack.size();
  frame->instr_ptr = _PyFrame_GetBytecode(frame) +
                     (static_cast<std::size_t>(offset) / sizeof(_Py_CODEUNIT));
  for (_PyStackRef ref : locals) {
    PyStackRef_XCLOSE(ref);
  }
  for (_PyStackRef ref : stack.first(shared)) {
    PyStackRef_XCLOSE(ref);
  }
  // A deeper old stack left its top above the new one, untouched.
  for (std::size_t i = stack.size(); i < depth; ++i) {
    PyStackRef_XCLOSE(base[i]);
  }
}

PyObject* Resume(PyThreadState* tstate, _PyInterpreterFrame* frame,
                 bool raised) {
  // The interpreter links the frame itself, above an entry frame of its own.
  tstate->current_frame = frame->previous;
  // As when resuming a generator, an installed frame evaluator (PEP 523) is
  // honoured.
  return _PyEval_EvalFrame(tstate, frame, /*throwflag=*/raised ? 1 : 0);
}

}  // namespace quasar
