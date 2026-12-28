#include "code_hooks.h"

#include <asmjit/x86.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>

#include "code_cache.h"
#include "hardware.h"
#include "internal/pycore_ceval.h"     // _PyEval_StopTheWorld
#include "internal/pycore_function.h"  // _PyFunction_Vectorcall

namespace quasar {
namespace {

// The function attribute that holds its Slot.
constexpr char kSlotName[] = "__quasar_code__";
constexpr char kCapsuleName[] = "quasar.slot";

// The code of one function. A call reads it without a lock.
using Slot = std::atomic<const CodeBlock*>;
// What a generated block is: it passes `body` on to CallBody().
using Code = PyObject*(PyObject* body);

CodeCache& Cache() {
  // Never destroyed: threads may still be running its code at exit.
  static auto* const cache =
      new CodeCache(CodeCache::CapacityFor(Machine().memory_limit));
  return *cache;
}

// What a block calls: body(number).
PyObject* CallBody(PyObject* body, std::int64_t number) {
  PyObject* argument = PyLong_FromLongLong(number);
  if (argument == nullptr) {
    return nullptr;
  }
  PyObject* result = PyObject_CallOneArg(body, argument);
  Py_DECREF(argument);
  return result;
}

// Publishes a block that calls CallBody() with `number` built into it, so that
// the result says which block ran. Returns null with an exception set.
const CodeBlock* PublishStub(std::int64_t number) {
  using asmjit::x86::rax;
  using asmjit::x86::rbp;
  using asmjit::x86::rsi;
  using asmjit::x86::rsp;
  asmjit::CodeHolder holder;
  holder.init(asmjit::Environment::host());
  asmjit::x86::Assembler a(&holder);
  a.push(rbp);
  a.mov(rbp, rsp);
  a.mov(rsi, number);
  a.mov(rax, reinterpret_cast<std::uintptr_t>(&CallBody));
  a.call(rax);
  a.pop(rbp);
  a.ret();
  const auto block = Cache().Publish(holder);
  if (!block.has_value()) {
    PyErr_SetString(PyExc_RuntimeError, "the code could not be published");
    return nullptr;
  }
  return *block;
}

Slot* SlotOf(PyObject* capsule) {
  return static_cast<Slot*>(PyCapsule_GetPointer(capsule, kCapsuleName));
}

// The function is gone, so nothing can enter its code again.
void DropSlot(PyObject* capsule) {
  Slot* slot = SlotOf(capsule);
  if (const CodeBlock* block = slot->load(std::memory_order_acquire)) {
    Cache().Retire(block);
  }
  delete slot;
}

// The vectorcall that install_code() sets.
PyObject* CallCode(PyObject* callable, PyObject* const* args,
                   std::size_t nargsf, PyObject* kwnames) {
  PyObject* capsule = PyObject_GetAttrString(callable, kSlotName);
  if (capsule == nullptr) {
    return nullptr;
  }
  PyObject* result = nullptr;
  {
    const Activation active(*SlotOf(capsule));
    if (active.block() == nullptr) {
      // Removed after this call had picked up the vectorcall.
      result = _PyFunction_Vectorcall(callable, args, nargsf, kwnames);
    } else if (PyVectorcall_NARGS(nargsf) != 1 || kwnames != nullptr) {
      PyErr_SetString(PyExc_TypeError, "expected one positional argument");
    } else {
      result = Invoke<Code>(*active.block(), args[0]);
    }
  }
  Py_DECREF(capsule);
  return result;
}

// Returns the function's slot, adding it on first use. The reference is
// borrowed from the function.
Slot* EnsureSlot(PyObject* func) {
  PyObject* capsule = nullptr;
  if (PyObject_GetOptionalAttrString(func, kSlotName, &capsule) < 0) {
    return nullptr;
  }
  if (capsule == nullptr) {
    auto* slot = new (std::nothrow) Slot(nullptr);
    if (slot == nullptr) {
      PyErr_NoMemory();
      return nullptr;
    }
    capsule = PyCapsule_New(slot, kCapsuleName, DropSlot);
    if (capsule == nullptr) {
      delete slot;
      return nullptr;
    }
    if (PyObject_SetAttrString(func, kSlotName, capsule) != 0) {
      Py_DECREF(capsule);
      return nullptr;
    }
  }
  Slot* slot = SlotOf(capsule);
  Py_DECREF(capsule);
  return slot;
}

PyObject* InstallCode(PyObject* /*module*/, PyObject* args) {
  PyObject* func = nullptr;
  long long number = 0;  // NOLINT(google-runtime-int): "L".
  if (PyArg_ParseTuple(args, "O!L", &PyFunction_Type, &func, &number) == 0) {
    return nullptr;
  }
  Slot* slot = EnsureSlot(func);
  if (slot == nullptr) {
    return nullptr;
  }
  const CodeBlock* block = PublishStub(number);
  if (block == nullptr) {
    return nullptr;
  }
  const CodeBlock* old = slot->exchange(block, std::memory_order_acq_rel);
  if (old != nullptr) {
    Cache().Retire(old);
  }
  // Replacing code leaves the vectorcall alone: only the first install, or one
  // after a removal, pays for the stop-the-world that swapping it takes.
  auto* function = reinterpret_cast<PyFunctionObject*>(func);
  if (function->vectorcall != CallCode) {
    PyFunction_SetVectorcall(function, CallCode);
  }
  Py_RETURN_NONE;
}

PyObject* RemoveCode(PyObject* /*module*/, PyObject* func) {
  PyObject* capsule = PyObject_GetAttrString(func, kSlotName);
  if (capsule == nullptr) {
    return nullptr;
  }
  if (const CodeBlock* old =
          SlotOf(capsule)->exchange(nullptr, std::memory_order_acq_rel)) {
    PyFunction_SetVectorcall(reinterpret_cast<PyFunctionObject*>(func),
                             _PyFunction_Vectorcall);
    Cache().Retire(old);
  }
  Py_DECREF(capsule);
  Py_RETURN_NONE;
}

PyObject* ReclaimCode(PyObject* /*module*/, PyObject* /*unused*/) {
  PyInterpreterState* interpreter = PyInterpreterState_Get();
  _PyEval_StopTheWorld(interpreter);
  const std::size_t remaining = Cache().Reclaim();
  _PyEval_StartTheWorld(interpreter);
  return PyLong_FromSize_t(remaining);
}

PyObject* CodeBytes(PyObject* /*module*/, PyObject* /*unused*/) {
  return PyLong_FromSize_t(Cache().bytes_used());
}

PyMethodDef methods[] = {
    {"install_code", InstallCode, METH_VARARGS,
     "install_code(func, number): from now on func(body) runs generated code\n"
     "that returns body(number)."},
    {"remove_code", RemoveCode, METH_O, "Gives a function its own code back."},
    {"reclaim_code", ReclaimCode, METH_NOARGS,
     "Frees replaced code that is not running; returns how many blocks wait."},
    {"code_bytes", CodeBytes, METH_NOARGS, "Bytes of code memory in use."},
    {nullptr, nullptr, 0, nullptr},
};

}  // namespace

bool AddCodeHooks(PyObject* module) {
  return PyModule_AddFunctions(module, methods) == 0;
}

}  // namespace quasar
