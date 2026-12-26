#include "feedback.h"

#include <algorithm>
#include <cassert>
#include <cstddef>

#include "internal/pycore_opcode_metadata.h"  // _PyOpcode_Caches, _Deopt
#include "opcode_ids.h"                       // MIN_INSTRUMENTED_OPCODE

namespace quasar {

void SnapshotFeedback(PyThreadState* tstate, PyCodeObject* code,
                      std::span<_Py_CODEUNIT> out) {
  const auto size = static_cast<std::size_t>(Py_SIZE(code));
  assert(out.size() == size);
  // Null if this thread has no copy of the code yet. The main copy is not a
  // substitute: it belongs to the main thread, which may be rewriting it.
  const _Py_CODEUNIT* own = _PyCode_GetTLBCFast(tstate, code);

  std::size_t length = 0;
  for (std::size_t i = 0; i < size; i += length) {
    // The instruction without instrumentation or specialization. It decides
    // the length, whatever this thread's copy says.
    const _Py_CODEUNIT base = _Py_GetBaseCodeUnit(code, static_cast<int>(i));
    length = 1U + _PyOpcode_Caches[base.op.code];
    const auto instruction = out.subspan(i, length);
    std::ranges::fill(instruction, _Py_CODEUNIT{});
    instruction.front() = base;

    if (own == nullptr) {
      continue;
    }
    const _Py_CODEUNIT seen = own[i];
    // Instrumented opcodes are never specialized ones.
    if (seen.op.code >= MIN_INSTRUMENTED_OPCODE ||
        seen.op.code == base.op.code ||
        _PyOpcode_Deopt[seen.op.code] != base.op.code) {
      continue;
    }
    instruction.front().op.code = seen.op.code;
    // Skip the counter, the first cache entry.
    for (std::size_t j = 2; j < length; ++j) {
      instruction[j] = own[i + j];
    }
  }
}

}  // namespace quasar
