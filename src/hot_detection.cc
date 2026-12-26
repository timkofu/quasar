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
//
// Counts `site` and, if that made it hot, reports (target, offset).
PyObject* Count(PyObject* self, std::uintptr_t site, PyObject* target,
                PyObject* offset) {
  if (!counters.Tick(site)) {
    Py_RETURN_NONE;
  }
  PyObject* result = PyObject_CallFunctionObjArgs(PyTuple_GET_ITEM(self, 0),
                                                  target, offset, nullptr);
  if (result == nullptr) {
    return nullptr;
  }
  Py_DECREF(result);
  return Py_NewRef(PyTuple_GET_ITEM(self, 1));
}

// A site is the code object's address plus an offset into its bytecode, which
// is stored inside the object: no two sites are the same number.
std::uintptr_t Site(PyObject* code, int offset) {
  return reinterpret_cast<std::uintptr_t>(code) +
         static_cast<std::uintptr_t>(offset);
}

// PY_START(code, instruction_offset). A C function pushes no frame, so the
// current frame is the one that is starting, which names the function.
PyObject* OnStart(PyObject* self, PyObject* const* args, Py_ssize_t /*nargs*/) {
  PyObject* code = args[0];
  const _PyInterpreterFrame* frame = PyThreadState_Get()->current_frame;
  return Count(self, Site(code, 0),
               PyStackRef_AsPyObjectBorrow(frame->f_funcobj), Py_None);
}

// JUMP(code, instruction_offset, destination_offset).
PyObject* OnJump(PyObject* self, PyObject* const* args, Py_ssize_t /*nargs*/) {
  const int source = PyLong_AsInt(args[1]);
  const int destination = PyLong_AsInt(args[2]);
  // A forward jump closes no loop: never ask about it again.
  if (destination > source) {
    return Py_NewRef(PyTuple_GET_ITEM(self, 1));
  }
  // Counted by the loop header, so that all its back-edges add up.
  return Count(self, Site(args[0], destination), args[0], args[2]);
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
