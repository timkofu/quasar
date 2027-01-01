#include "record.h"

#include <Python.h>

#include <memory>
#include <new>
#include <utility>

#include "code_cache.h"
#include "hardware.h"
#include "internal/pycore_pystate.h"  // stop-the-world
#include "pointer_map.h"

namespace quasar {
namespace {

// The records, by code object. CPython's own place for this, co_extra, will not
// do: a code object that carries extra data cannot be given to another
// interpreter, and CPython calls every user's free function on it.
struct Records {
  PyMutex writers{};
  PointerMap<Record> map;
};

Records& AllRecords() {
  // Never destroyed: code objects go during finalization too.
  static auto* const records = new Records;
  return *records;
}

// Runs as any code object goes, which can be during garbage collection, and is
// the only moment its record can. No frame runs the code by then.
int OnCodeEvent(PyCodeEvent event, PyCodeObject* code) {
  if (event != PY_CODE_EVENT_DESTROY) {
    return 0;
  }
  Records& records = AllRecords();
  if (records.map.Find(code) == nullptr) {
    return 0;  // no one else can add one now
  }
  PyMutex_Lock(&records.writers);
  Record* const record = records.map.Remove(code);
  PyMutex_Unlock(&records.writers);
  if (record != nullptr) {
    if (const CodeBlock* block =
            record->block.load(std::memory_order_acquire)) {
      SharedCodeCache().Retire(block);
    }
    delete record;
  }
  return 0;
}

// False, with an exception set, if CPython has no code watcher to spare.
bool WatchCodeObjects() {
  static const int watcher = PyCode_AddWatcher(OnCodeEvent);
  if (watcher < 0) {
    PyErr_SetString(PyExc_RuntimeError, "no code watcher is free");
    return false;
  }
  return true;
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

Record* RecordOf(PyCodeObject* code) { return AllRecords().map.Find(code); }

Record* EnsureRecord(PyCodeObject* code) {
  if (Record* record = RecordOf(code)) {
    return record;
  }
  if (!WatchCodeObjects()) {
    return nullptr;
  }
  std::unique_ptr<Record> fresh(new (std::nothrow) Record);
  if (fresh == nullptr) {
    PyErr_NoMemory();
    return nullptr;
  }
  Records& records = AllRecords();
  std::unique_ptr<PointerMap<Record>::Table> outgrown;
  PyMutex_Lock(&records.writers);
  Record* record = records.map.Find(code);  // another thread may have added it
  if (record == nullptr) {
    if (records.map.Full()) {
      if (auto old = records.map.Grow()) {
        outgrown = std::move(*old);
      }
    }
    if (!records.map.Full()) {
      record = fresh.release();
      records.map.Insert(code, record);
    }
  }
  PyMutex_Unlock(&records.writers);
  if (outgrown != nullptr) {
    // A thread is inside a table only between two of its safe points, so once
    // all have stopped, none is in the old one.
    PyInterpreterState* interp = PyInterpreterState_Get();
    _PyEval_StopTheWorld(interp);
    _PyEval_StartTheWorld(interp);
  }
  if (record == nullptr) {
    PyErr_NoMemory();
  }
  return record;
}

}  // namespace quasar
