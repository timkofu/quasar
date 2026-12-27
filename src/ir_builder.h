// Turns bytecode into IR. What it cannot compile it refuses, so that the code
// keeps running in the interpreter. Any bytecode is accepted as input, since
// code.replace() can make anything: what does not add up is refused.
#ifndef QUASAR_IR_BUILDER_H_
#define QUASAR_IR_BUILDER_H_

#include <cstdint>
#include <expected>
#include <memory_resource>
#include <span>
#include <vector>

#include "ir.h"

namespace quasar::ir {

// Values from CPython's internal headers, checked with static_assert where
// those are included.
inline constexpr std::uint32_t kSmallInts = 1025;      // _PY_NSMALLPOSINTS
inline constexpr std::uint32_t kCommonConstants = 12;  // NUM_COMMON_CONSTANTS
inline constexpr std::uint32_t kUnaryPositive = 5;  // INTRINSIC_UNARY_POSITIVE

// One bytecode instruction, with its EXTENDED_ARG prefixes folded into it.
struct Bytecode {
  std::uint8_t opcode = 0;
  std::uint8_t extended = 0;  // EXTENDED_ARG units before it
  std::uint32_t oparg = 0;
  std::uint32_t offset = 0;      // of the opcode, in code units
  std::uint32_t target = kNone;  // where a jump goes, in code units
};

// Why code was not compiled.
struct Refusal {
  const char* reason = nullptr;
  std::uint8_t opcode = 0;  // of the instruction at fault, if one is
  std::uint32_t offset = 0;
};

// Decodes co_code as PyCode_GetCode() returns it: two bytes per code unit, with
// instrumentation and specialization removed. `caches` holds the number of
// inline cache units that follow each opcode.
std::pmr::vector<Bytecode> Decode(std::span<const std::uint8_t> code,
                                  std::span<const std::uint8_t, 256> caches,
                                  std::pmr::memory_resource* arena);

// The function's instructions live in `arena`.
std::expected<Function, Refusal> Build(std::span<const Bytecode> code,
                                       const CodeShape& shape,
                                       std::pmr::memory_resource* arena);

}  // namespace quasar::ir

#endif  // QUASAR_IR_BUILDER_H_
