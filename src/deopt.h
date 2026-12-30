// Deoptimization: handing compiled code back to the interpreter.
//
// Every compiled activation owns a real interpreter frame. To leave compiled
// code, its values are written into that frame, the frame is pointed at a
// bytecode offset and the interpreter runs on from there. A compiled function
// therefore goes through:
//
//   EnterFrame -> (compiled code) -> PrepareToResume -> RestoreFrame -> Resume
//
// Code entered on a frame the interpreter is already running (on-stack
// replacement) only needs RestoreFrame: it returns, and the interpreter goes
// on.
//
// All of this relies on CPython internals, which change between releases.

#ifndef QUASAR_SRC_DEOPT_H_
#define QUASAR_SRC_DEOPT_H_

#include <Python.h>

#include <cstddef>
#include <span>

#include "internal/pycore_interpframe.h"

namespace quasar {

// Pushes a frame for `func` and makes it the current frame, having done what a
// call does before the function's first instruction: binding the arguments,
// making cells and copying free variables. The arguments follow the vectorcall
// protocol and are not consumed. Returns nullptr with an exception set.
// Generator and coroutine functions are not supported.
_PyInterpreterFrame* EnterFrame(PyThreadState* tstate, PyFunctionObject* func,
                                PyObject* const* args, std::size_t nargs,
                                PyObject* kwnames);

// Pops a frame from EnterFrame that is not going to be resumed.
void LeaveFrame(PyThreadState* tstate, _PyInterpreterFrame* frame);

// Readies a frame from EnterFrame to be resumed in the middle of its code, so
// it must be called before RestoreFrame. Returns false with an exception set.
bool PrepareToResume(PyThreadState* tstate, _PyInterpreterFrame* frame);

// Replaces the frame's contents with the compiled code's values and points it
// at `offset`, in bytes as `dis` reports offsets.
//
// `locals` has one entry per co_nlocalsplus slot (locals, then cells, then free
// variables) and `stack` is the evaluation stack, bottom first, no deeper than
// co_stacksize. The frame takes over every reference. Both spans are used as
// scratch space, so their contents are meaningless afterwards.
void RestoreFrame(_PyInterpreterFrame* frame, int offset,
                  std::span<_PyStackRef> locals, std::span<_PyStackRef> stack);

// Runs a frame in the interpreter, which pops it. `frame` must be the current
// frame. Returns what the function returns, or nullptr with the exception it
// raised.
//
// Normally the frame goes on at its instruction, and has to have been prepared.
// With `raised`, an exception is already set, raised by that instruction: the
// interpreter adds the frame to the traceback and unwinds it.
PyObject* Resume(PyThreadState* tstate, _PyInterpreterFrame* frame,
                 bool raised = false);

}  // namespace quasar

#endif  // QUASAR_SRC_DEOPT_H_
