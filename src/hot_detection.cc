#include "hot_detection.h"

#include <cstdint>

#include "hot_counters.h"
#include "internal/pycore_interpframe.h"

namespace quasar {
namespace {

constinit HotCounters counters;

// The callbacks' `self` is the tuple (sink, sys.monitoring.DISABLE). Binding it
// to the functions, not to globals, keeps it alive for a callback still running
// on another thread while detection stops.
PyObject* Disable(PyObject* self) {
  return Py_NewRef(PyTuple_GET_ITEM(self, 1));
}

// Reports (target, offset). A sink that answers True goes on hearing about this
// location; any other answer asks for no more events from it.
PyObject* Report(PyObject* self, PyObject* target, PyObject* offset) {
  PyObject* result = PyObject_CallFunctionObjArgs(PyTuple_GET_ITEM(self, 0),
                                                  target, offset, nullptr);
  if (result == nullptr) {
    return nullptr;
  }
  const bool again = result == Py_True;
  Py_DECREF(result);
  if (again) {
    Py_RETURN_NONE;
  }
  return Disable(self);
}

// A site is the code object's address plus an offset into its bytecode, which
// is stored inside the object: no two sites are the same number.
std::uintptr_t Site(PyObject* code, int offset) {
  return reinterpret_cast<std::uintptr_t>(code) +
         static_cast<std::uintptr_t>(offset);
}

// sys.monitoring always passes the right arguments, but register_callback()
// hands a callback to whoever replaces it, so these can be called with
// anything. Keeps an error that is already set.
PyObject* BadArguments() {
  if (PyErr_Occurred() == nullptr) {
    PyErr_SetString(PyExc_TypeError,
                    "expected the arguments of a monitoring event");
  }
  return nullptr;
}

// The current frame if it is running `code`, else nullptr. The interpreter's
// events always name the code of the current frame. Extensions (Cython, say)
// fire events for code of their own through the C API, which pushes no frame:
// the current one is then their Python caller's, or the thread's empty base.
// Only asked once a site is hot, so that counting pays nothing for it.
const _PyInterpreterFrame* FrameRunning(PyObject* code) {
  const _PyInterpreterFrame* frame = PyThreadState_Get()->current_frame;
  if (!PyCode_Check(code) ||
      PyStackRef_AsPyObjectBorrow(frame->f_executable) != code) {
    return nullptr;
  }
  return frame;
}

// PY_START(code, instruction_offset).
PyObject* OnStart(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs != 2) {
    return BadArguments();
  }
  PyObject* code = args[0];
  if (!counters.Tick(Site(code, 0))) {
    Py_RETURN_NONE;
  }
  const _PyInterpreterFrame* frame = FrameRunning(code);
  if (frame == nullptr) {
    return Disable(self);
  }
  return Report(self, PyStackRef_AsPyObjectBorrow(frame->f_funcobj), Py_None);
}

// JUMP(code, instruction_offset, destination_offset).
PyObject* OnJump(PyObject* self, PyObject* const* args, Py_ssize_t nargs) {
  if (nargs != 3) {
    return BadArguments();
  }
  PyObject* code = args[0];
  const int source = PyLong_AsInt(args[1]);
  const int destination = source < 0 ? -1 : PyLong_AsInt(args[2]);
  if (destination < 0) {
    return BadArguments();
  }
  // A forward jump closes no loop, so it is never reported. Its event is still
  // only disabled once the code proves hot: DISABLE stops the world, which
  // takes milliseconds while threads are busy, and counting takes nanoseconds.
  // A loop is counted by its header, so that all its back-edges add up.
  const bool forward = destination > source;
  if (!counters.Tick(Site(code, forward ? source : destination))) {
    Py_RETURN_NONE;
  }
  if (forward || FrameRunning(code) == nullptr) {
    return Disable(self);
  }
  return Report(self, code, args[2]);
}

PyMethodDef on_start = {"quasar_on_start", _PyCFunction_CAST(OnStart),
                        METH_FASTCALL, nullptr};
PyMethodDef on_jump = {"quasar_on_jump", _PyCFunction_CAST(OnJump),
                       METH_FASTCALL, nullptr};

// Calls monitoring.<name>(...) and discards the result.
template <typename... Args>
bool Call(PyObject* monitoring, const char* name, const char* format,
          Args... args) {
  PyObject* result = PyObject_CallMethod(monitoring, name, format, args...);
  Py_XDECREF(result);
  return result != nullptr;
}

// Reads the integer attribute `name`. Returns -1 with an exception set.
int IntAttr(PyObject* object, const char* name) {
  PyObject* value = PyObject_GetAttrString(object, name);
  if (value == nullptr) {
    return -1;
  }
  const int result = PyLong_AsInt(value);
  Py_DECREF(value);
  return result;
}

// Registers `method`, bound to `self`, for `event`.
bool Register(PyObject* monitoring, int tool, int event, PyMethodDef* method,
              PyObject* self) {
  PyObject* callback = PyCFunction_New(method, self);
  if (callback == nullptr) {
    return false;
  }
  const bool done =
      Call(monitoring, "register_callback", "iiO", tool, event, callback);
  Py_DECREF(callback);
  return done;
}

// The part of starting that follows claiming the tool id.
bool Listen(PyObject* monitoring, int tool, PyObject* sink) {
  PyObject* events = PyObject_GetAttrString(monitoring, "events");
  if (events == nullptr) {
    return false;
  }
  const int start = IntAttr(events, "PY_START");
  const int jump = IntAttr(events, "JUMP");
  Py_DECREF(events);
  if (PyErr_Occurred() != nullptr) {
    return false;
  }
  PyObject* disable = PyObject_GetAttrString(monitoring, "DISABLE");
  if (disable == nullptr) {
    return false;
  }
  PyObject* self = PyTuple_Pack(2, sink, disable);
  Py_DECREF(disable);
  if (self == nullptr) {
    return false;
  }
  const bool done =
      Register(monitoring, tool, start, &on_start, self) &&
      Register(monitoring, tool, jump, &on_jump, self) &&
      Call(monitoring, "set_events", "ii", tool,
           start + jump) &&  // Distinct bits.
      // A location disabled earlier under this id stays disabled, even across
      // free_tool_id(), until this. Other tools get theirs re-enabled too,
      // which only costs them a repeated event.
      Call(monitoring, "restart_events", nullptr);
  Py_DECREF(self);
  return done;
}

}  // namespace

bool StartHotDetection(PyObject* sink, std::uint32_t threshold) {
  PyObject* monitoring = PyImport_ImportModuleAttrString("sys", "monitoring");
  if (monitoring == nullptr) {
    return false;
  }
  const int tool = IntAttr(monitoring, "OPTIMIZER_ID");
  bool done = PyErr_Occurred() == nullptr &&
              Call(monitoring, "use_tool_id", "is", tool, "quasar");
  if (done) {
    counters.Reset(threshold);
    done = Listen(monitoring, tool, sink);
    if (!done) {
      // Give the id back, keeping the error that got us here.
      PyObject* error = PyErr_GetRaisedException();
      if (!Call(monitoring, "free_tool_id", "i", tool)) {
        PyErr_Clear();
      }
      PyErr_SetRaisedException(error);
    }
  }
  Py_DECREF(monitoring);
  return done;
}

bool StopHotDetection() {
  PyObject* monitoring = PyImport_ImportModuleAttrString("sys", "monitoring");
  if (monitoring == nullptr) {
    return false;
  }
  const int tool = IntAttr(monitoring, "OPTIMIZER_ID");
  // free_tool_id() also drops the events and callbacks.
  const bool done = PyErr_Occurred() == nullptr &&
                    Call(monitoring, "free_tool_id", "i", tool);
  Py_DECREF(monitoring);
  return done;
}

}  // namespace quasar
