// What Quasar keeps for each code object it has compiled or refused, and the
// code cache that compiled code lives in.
#ifndef QUASAR_SRC_RECORD_H_
#define QUASAR_SRC_RECORD_H_

#include <Python.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "code_cache.h"
#include "ir_builder.h"

namespace quasar {

// A record lives as long as its code object, and so outlives every frame that
// runs the code. Compiled code reads `version` and decrements `countdown`
// itself.
struct Record {
  // kBusy is held by the one thread compiling or discarding.
  enum class State : std::uint8_t { kNew, kBusy, kCompiled, kRefused };

  std::atomic<const CodeBlock*> block{nullptr};
  // The eval_breaker value (the instrumentation version, with no request
  // pending) under which no tool was last found watching the code.
  std::atomic<std::uintptr_t> version{0};
  // Stress: bytecode boundaries left before compiled code deoptimizes, and,
  // if above 0, the number of boundaries over which the next one is then set.
  std::atomic<std::int64_t> countdown{0};
  std::atomic<std::uint32_t> stress{0};
  std::atomic<State> state{State::kNew};
  // Why the code is not compiled; written before state becomes kRefused.
  ir::Refusal refusal;
};

// Counts since the process started, for tests and reports.
struct Tally {
  std::atomic<std::uint64_t> compiled{0};
  std::atomic<std::uint64_t> refused{0};
  std::atomic<std::uint64_t> deopts{0};
};

// The process's code cache, sized by the machine.
CodeCache& SharedCodeCache();

Tally& Counts();

// Frees the retired code that no thread is running and returns how many blocks
// still wait. Stops the world.
std::size_t ReclaimCode();

// The record of `code`, or nullptr if it has none. Takes no lock.
Record* RecordOf(PyCodeObject* code);

// The record of `code`, added if it has none. nullptr with an exception set.
Record* EnsureRecord(PyCodeObject* code);

}  // namespace quasar

#endif  // QUASAR_SRC_RECORD_H_
