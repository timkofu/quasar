#include "record.h"

#include <Python.h>

#include <new>

#include "code_cache.h"
#include "hardware.h"
#include "internal/pycore_pystate.h"  // stop-the-world

namespace quasar {
namespace {

// Runs when a code object with a record goes, which can be during garbage
// collection. No frame runs the code by then.
void FreeRecord(void* extra) {
  auto* const record = static_cast<Record*>(extra);
  if (const CodeBlock* block = record->block.load(std::memory_order_acquire)) {
    SharedCodeCache().Retire(block);
  }
  delete record;
}

// Our slot in every code object's co_extra; -1 if all are taken.
Py_ssize_t ExtraIndex() {
  static const Py_ssize_t index =
      PyUnstable_Eval_RequestCodeExtraIndex(FreeRecord);
  return index;
}

}  // namespace

CodeCache& SharedCodeCache() {
  // Never destroyed: threads may still be running its code at exit.
  static auto* const cache =
      new CodeCache(CodeCache::CapacityFor(Machine().memory_limit));
  return *cache;
}

Tally& Counts() {
  static Tally tally;
  return tally;
}

std::size_t ReclaimCode() {
  PyInterpreterState* interp = PyInterpreterState_Get();
  _PyEval_StopTheWorld(interp);
  const std::size_t waiting = SharedCodeCache().Reclaim();
  _PyEval_StartTheWorld(interp);
  return waiting;
}

Record* RecordOf(PyCodeObject* code) {
  void* extra = nullptr;
  // Fails only for what is not a code object.
  PyUnstable_Code_GetExtra(reinterpret_cast<PyObject*>(code), ExtraIndex(),
                           &extra);
  return static_cast<Record*>(extra);
}

Record* EnsureRecord(PyCodeObject* code) {
  if (Record* record = RecordOf(code)) {
    return record;
  }
  const Py_ssize_t index = ExtraIndex();
  if (index < 0) {
    PyErr_SetString(PyExc_RuntimeError, "no co_extra slot is free");
    return nullptr;
  }
  Record* record = nullptr;
  Py_BEGIN_CRITICAL_SECTION(code);
  record = RecordOf(code);  // another thread may have added it
  if (record == nullptr) {
    record = new (std::nothrow) Record;
    if (record == nullptr) {
      PyErr_NoMemory();
    } else if (PyUnstable_Code_SetExtra(reinterpret_cast<PyObject*>(code),
                                        index, record) != 0) {
      delete record;
      record = nullptr;
    }
  }
  Py_END_CRITICAL_SECTION();
  return record;
}

}  // namespace quasar
