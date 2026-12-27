#include "ir_verifier.h"

#include <opcode.h>

#include <array>
#include <cstddef>
#include <utility>
#include <vector>

#include "ir_builder.h"  // the limits on aux

namespace quasar::ir {
namespace {

bool AuxInRange(const Instruction& instruction, const CodeShape& shape) {
  const std::uint32_t aux = instruction.aux;
  switch (instruction.op) {
    case Op::kConstant:
      return aux < shape.constants;
    case Op::kSmallInt:
      return aux < kSmallInts;
    case Op::kCommonConstant:
      return aux < kCommonConstants;
    case Op::kLoadLocal:
    case Op::kLoadCheckedLocal:
    case Op::kBorrowLocal:
    case Op::kSwapLocal:
      return aux < shape.locals;
    case Op::kBinaryOp:
      return aux <= NB_OPARG_LAST;
    case Op::kCompare:
      return (aux >> 5U) < 6;
    case Op::kIs:
    case Op::kBranch:
      return aux < 2;
    default:
      return true;
  }
}

// Replays the instruction on `stack`, the values in the frame's stack slots.
const char* Replay(const Instruction& instruction, std::uint32_t id,
                   std::vector<std::uint32_t>& stack) {
  const OpInfo& info = Info(instruction.op);
  const std::size_t size = stack.size();
  std::array<std::uint32_t, 2> expected = {kNone, kNone};
  if (instruction.op == Op::kCopy || instruction.op == Op::kSwap) {
    if (instruction.aux == 0 || instruction.aux > size) {
      return "reads below the stack";
    }
    std::uint32_t& down = stack[size - instruction.aux];
    expected[0] = down;
    if (instruction.op == Op::kSwap) {
      expected[1] = stack.back();
      std::swap(down, stack.back());
    }
  } else {
    if (info.pops > size) {
      return "stack underflow";
    }
    for (std::size_t i = 0; i < info.pops; ++i) {
      expected[i] = stack[size - info.pops + i];
    }
  }
  if (instruction.operands != expected) {
    return "operands are not the values on the stack";
  }
  stack.resize(stack.size() - info.pops);
  if (info.pushes != 0) {
    stack.push_back(id);
  }
  return nullptr;
}

const char* VerifyBlock(const Function& function, std::uint32_t id,
                        const CodeShape& shape,
                        std::vector<std::uint32_t>& stack) {
  const Block& block = function.blocks[id];
  if (block.begin >= block.end || block.end > function.instructions.size()) {
    return "block without instructions";
  }
  stack.clear();
  bool checks = false;  // whether the block has a periodic check
  for (std::uint32_t i = block.begin; i < block.end; ++i) {
    const Instruction& instruction = function.instructions[i];
    const bool param = i - block.begin < block.params;
    if (param != (instruction.op == Op::kParam) ||
        (param && instruction.aux != i - block.begin)) {
      return "parameters do not match the block";
    }
    if (instruction.depth != stack.size()) {
      return "wrong stack depth";
    }
    if (!AuxInRange(instruction, shape)) {
      return "aux out of range";
    }
    if (instruction.op == Op::kPeriodic) {
      // The interpreter takes over there, so the frame must be its own.
      if (!instruction.boundary) {
        return "periodic check inside a bytecode instruction";
      }
      checks = true;
    }
    if (const char* error = Replay(instruction, i, stack)) {
      return error;
    }
    if (stack.size() > function.max_depth) {
      return "stack deeper than the maximum";
    }
    if (Info(instruction.op).terminator != (i == block.end - 1)) {
      return "terminator not at the end of a block";
    }
  }
  const Instruction& last = function.instructions[block.end - 1];
  if (last.op == Op::kReturn && !stack.empty()) {
    return "returns with values left on the stack";
  }
  const std::size_t successors = last.op == Op::kBranch ? 2
                                 : last.op == Op::kJump ? 1
                                                        : 0;
  for (std::size_t i = 0; i < block.successors.size(); ++i) {
    const std::uint32_t successor = block.successors[i];
    if (i >= successors) {
      if (successor != kNone) {
        return "successor that the terminator does not use";
      }
    } else if (successor >= function.blocks.size() ||
               !function.blocks[successor].reachable ||
               function.blocks[successor].params != stack.size()) {
      return "successor missing or with another stack depth";
    } else if (successor <= id && !checks) {
      // Stop-the-world pauses would wait for such a loop forever.
      return "loop without a periodic check";
    }
  }
  return nullptr;
}

}  // namespace

const char* Verify(const Function& function, const CodeShape& shape) {
  if (function.blocks.empty() || !function.blocks[0].reachable ||
      function.blocks[0].params != 0) {
    return "bad entry block";
  }
  if (function.max_depth > shape.stack_size) {
    return "stack deeper than co_stacksize";
  }
  std::vector<std::uint32_t> stack;
  stack.reserve(function.max_depth);
  for (std::uint32_t id = 0; id < function.blocks.size(); ++id) {
    if (!function.blocks[id].reachable) {
      continue;
    }
    if (const char* error = VerifyBlock(function, id, shape, stack)) {
      return error;
    }
  }
  return nullptr;
}

}  // namespace quasar::ir
