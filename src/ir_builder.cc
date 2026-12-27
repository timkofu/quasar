#include "ir_builder.h"

#include <opcode.h>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <utility>

namespace quasar::ir {
namespace {

bool IsBackwardJump(std::uint8_t opcode) {
  return opcode == JUMP_BACKWARD || opcode == JUMP_BACKWARD_NO_INTERRUPT;
}

bool IsForwardJump(std::uint8_t opcode) {
  return opcode == JUMP_FORWARD || opcode == POP_JUMP_IF_FALSE ||
         opcode == POP_JUMP_IF_TRUE || opcode == POP_JUMP_IF_NONE ||
         opcode == POP_JUMP_IF_NOT_NONE;
}

bool EndsBlock(std::uint8_t opcode) {
  return IsBackwardJump(opcode) || IsForwardJump(opcode) ||
         opcode == RETURN_VALUE;
}

// Translates one basic block at a time, following the edges from the entry, so
// that each block starts with the stack depth its predecessors leave.
class Builder {
 public:
  Builder(std::span<const Bytecode> code, const CodeShape& shape,
          std::pmr::memory_resource* arena)
      : code_(code),
        shape_(shape),
        function_(arena),
        block_at_(arena),
        first_(arena),
        stack_(arena),
        work_(arena),
        index_at_(arena) {}

  std::expected<Function, Refusal> Run() {
    if (code_.empty()) {
      return std::unexpected(Refusal{.reason = "no instructions"});
    }
    if (shape_.stack_size > std::numeric_limits<std::uint16_t>::max()) {
      return std::unexpected(Refusal{.reason = "stack too deep"});
    }
    FindBlocks();
    if (refusal_.reason == nullptr) {
      function_.blocks[0].reachable = true;
      work_.push_back(0);
    }
    while (refusal_.reason == nullptr && !work_.empty()) {
      const std::uint32_t block = work_.back();
      work_.pop_back();
      TranslateBlock(block);
    }
    if (refusal_.reason != nullptr) {
      return std::unexpected(refusal_);
    }
    return std::move(function_);
  }

 private:
  void Fail(const char* reason, const Bytecode& at) {
    if (refusal_.reason == nullptr) {
      refusal_ = {.reason = reason, .opcode = at.opcode, .offset = at.offset};
    }
  }
  void Fail(const char* reason) { Fail(reason, *current_); }

  // Blocks begin at the entry, at jump targets and after jumps and returns.
  // They are numbered in bytecode order.
  void FindBlocks() {
    index_at_.assign(code_.back().offset + std::size_t{1}, kNone);
    for (std::uint32_t i = 0; i < code_.size(); ++i) {
      index_at_[code_[i].offset - code_[i].extended] = i;
    }
    block_at_.assign(code_.size(), kNone);
    // Leaders are marked first and numbered after.
    block_at_[0] = 0;
    for (std::size_t i = 0; i < code_.size(); ++i) {
      const Bytecode& bytecode = code_[i];
      if (IsForwardJump(bytecode.opcode) || IsBackwardJump(bytecode.opcode)) {
        const std::uint32_t target = IndexAt(bytecode.target);
        if (target == kNone) {
          Fail("jump to where no instruction starts", bytecode);
          return;
        }
        block_at_[target] = 0;
      }
      if (EndsBlock(bytecode.opcode) && i + 1 < code_.size()) {
        block_at_[i + 1] = 0;
      }
    }
    for (std::uint32_t i = 0; i < code_.size(); ++i) {
      if (block_at_[i] != kNone) {
        block_at_[i] = static_cast<std::uint32_t>(function_.blocks.size());
        function_.blocks.push_back(
            {.offset = code_[i].offset - code_[i].extended});
        first_.push_back(i);
      }
    }
  }

  std::uint32_t IndexAt(std::uint32_t offset) const {
    return offset < index_at_.size() ? index_at_[offset] : kNone;
  }

  void TranslateBlock(std::uint32_t id) {
    block_ = id;
    Block& block = function_.blocks[id];
    block.begin = static_cast<std::uint32_t>(function_.instructions.size());
    stack_.clear();
    current_ = &code_[first_[id]];
    for (std::uint16_t i = 0; i < block.params; ++i) {
      boundary_ = false;
      Emit(Op::kParam, i);
    }
    for (std::uint32_t i = first_[id]; refusal_.reason == nullptr; ++i) {
      if (i == code_.size()) {
        Fail("runs past the end of the code");
        return;
      }
      current_ = &code_[i];
      if (i != first_[id] && block_at_[i] != kNone) {
        boundary_ = false;
        Emit(Op::kJump);
        Link(0, block_at_[i]);
        break;
      }
      boundary_ = true;
      Translate(*current_);
      if (function_.instructions.size() > block.begin &&
          Info(function_.instructions.back().op).terminator) {
        break;
      }
    }
    block.end = static_cast<std::uint32_t>(function_.instructions.size());
  }

  // Makes `to` successor `slot` of the block being translated.
  void Link(std::size_t slot, std::uint32_t to) {
    function_.blocks[block_].successors[slot] = to;
    Block& block = function_.blocks[to];
    const auto depth = static_cast<std::uint16_t>(stack_.size());
    if (!block.reachable) {
      block.reachable = true;
      block.params = depth;
      work_.push_back(to);
    } else if (block.params != depth) {
      Fail("stack depth differs between the paths to a block");
    }
  }

  // The block a jump from `bytecode` goes to.
  std::uint32_t Target(const Bytecode& bytecode) const {
    return block_at_[IndexAt(bytecode.target)];
  }

  // The block after the instruction being translated.
  std::uint32_t Next() {
    const auto i = static_cast<std::size_t>(current_ - code_.data()) + 1;
    if (i == code_.size()) {
      Fail("runs past the end of the code");
      return 0;
    }
    return block_at_[i];
  }

  void Emit(Op op, std::uint32_t aux = 0) {
    const OpInfo& info = Info(op);
    const bool reads_down = op == Op::kCopy || op == Op::kSwap;
    const std::size_t needs = reads_down ? aux : info.pops;
    if (refusal_.reason != nullptr) {
      return;
    }
    if (needs > stack_.size() || (reads_down && aux == 0)) {
      Fail("stack underflow");
      return;
    }
    Instruction instruction{
        .op = op,
        .boundary = std::exchange(boundary_, false),
        .extended = current_->extended,
        .depth = static_cast<std::uint16_t>(stack_.size()),
        .aux = aux,
        .offset = current_->offset,
    };
    const auto id = static_cast<std::uint32_t>(function_.instructions.size());
    if (op == Op::kCopy) {
      instruction.operands[0] = stack_[stack_.size() - aux];
    } else if (op == Op::kSwap) {
      std::uint32_t& other = stack_[stack_.size() - aux];
      instruction.operands = {other, stack_.back()};
      std::swap(other, stack_.back());
    } else {
      for (std::size_t i = 0; i < info.pops; ++i) {
        instruction.operands[i] = stack_[stack_.size() - info.pops + i];
      }
    }
    stack_.resize(stack_.size() - info.pops);
    if (info.pushes != 0) {
      stack_.push_back(id);
      if (stack_.size() > shape_.stack_size) {
        Fail("stack deeper than co_stacksize");
        return;
      }
      function_.max_depth = std::max(function_.max_depth,
                                     static_cast<std::uint32_t>(stack_.size()));
    }
    function_.instructions.push_back(instruction);
  }

  // Emits an instruction whose aux must be below `limit`.
  void EmitIndexed(Op op, std::uint32_t index, std::uint32_t limit) {
    if (index < limit) {
      Emit(op, index);
    } else {
      Fail("oparg out of range");
    }
  }

  void Local(Op op, std::uint32_t index) {
    EmitIndexed(op, index, shape_.locals);
  }

  void Jump(const Bytecode& bytecode) {
    Emit(Op::kJump);
    Link(0, Target(bytecode));
  }

  void Branch(const Bytecode& bytecode, bool jump_if) {
    Emit(Op::kBranch, jump_if ? 1 : 0);
    const std::uint32_t next = Next();
    if (refusal_.reason == nullptr) {
      Link(0, Target(bytecode));
      Link(1, next);
    }
  }

  void Translate(const Bytecode& bytecode) {
    const std::uint32_t oparg = bytecode.oparg;
    switch (bytecode.opcode) {
      case NOP:
      case NOT_TAKEN:
        break;
      case RESUME:
        Emit(Op::kPeriodic);
        break;
      case LOAD_CONST:
        EmitIndexed(Op::kConstant, oparg, shape_.constants);
        break;
      case LOAD_SMALL_INT:
        EmitIndexed(Op::kSmallInt, oparg, kSmallInts);
        break;
      case LOAD_COMMON_CONSTANT:
        EmitIndexed(Op::kCommonConstant, oparg, kCommonConstants);
        break;
      case LOAD_FAST:
        Local(Op::kLoadLocal, oparg);
        break;
      case LOAD_FAST_CHECK:
        Local(Op::kLoadCheckedLocal, oparg);
        break;
      case LOAD_FAST_BORROW:
        Local(Op::kBorrowLocal, oparg);
        break;
      case LOAD_FAST_LOAD_FAST:
        Local(Op::kLoadLocal, oparg >> 4U);
        Local(Op::kLoadLocal, oparg & 15U);
        break;
      case LOAD_FAST_BORROW_LOAD_FAST_BORROW:
        Local(Op::kBorrowLocal, oparg >> 4U);
        Local(Op::kBorrowLocal, oparg & 15U);
        break;
      // The stores release the old value only where CPython does, since that
      // can run a finalizer that sees the frame.
      case STORE_FAST:
        Local(Op::kSwapLocal, oparg);
        Emit(Op::kPop);
        break;
      case STORE_FAST_LOAD_FAST:
        Local(Op::kSwapLocal, oparg >> 4U);
        Local(Op::kLoadLocal, oparg & 15U);
        Emit(Op::kSwap, 2);
        Emit(Op::kPop);
        break;
      case STORE_FAST_STORE_FAST:
        Local(Op::kSwapLocal, oparg >> 4U);
        Emit(Op::kPop);
        Local(Op::kSwapLocal, oparg & 15U);
        Emit(Op::kPop);
        break;
      case POP_TOP:
        Emit(Op::kPop);
        break;
      case COPY:
        Emit(Op::kCopy, oparg);
        break;
      case SWAP:
        Emit(Op::kSwap, oparg);
        break;
      case BINARY_OP:
        EmitIndexed(Op::kBinaryOp, oparg, NB_OPARG_LAST + 1);
        break;
      case CALL_INTRINSIC_1:
        if (oparg == kUnaryPositive) {
          Emit(Op::kPositive);
        } else {
          Fail("unsupported intrinsic");
        }
        break;
      case UNARY_NEGATIVE:
        Emit(Op::kNegative);
        break;
      case UNARY_INVERT:
        Emit(Op::kInvert);
        break;
      case UNARY_NOT:
        Emit(Op::kNot);
        break;
      case TO_BOOL:
        Emit(Op::kToBool);
        break;
      case COMPARE_OP:
        // Bits 5 and up: the comparison; 6 of them (Py_LT to Py_GE).
        if ((oparg >> 5U) < 6) {
          Emit(Op::kCompare, oparg);
        } else {
          Fail("oparg out of range");
        }
        break;
      case IS_OP:
        EmitIndexed(Op::kIs, oparg, 2);
        break;
      case JUMP_FORWARD:
        Jump(bytecode);
        break;
      case JUMP_BACKWARD: {
        const std::uint32_t target = Target(bytecode);
        if (target == 0) {
          Fail("loops back to the start of the function");
          break;
        }
        function_.blocks[target].loop_header = true;
        Emit(Op::kPeriodic);
        Jump(bytecode);
        break;
      }
      case POP_JUMP_IF_FALSE:
        Branch(bytecode, false);
        break;
      case POP_JUMP_IF_TRUE:
        Branch(bytecode, true);
        break;
      case POP_JUMP_IF_NONE:
        Emit(Op::kIsNone);
        Branch(bytecode, true);
        break;
      case POP_JUMP_IF_NOT_NONE:
        Emit(Op::kIsNone);
        Branch(bytecode, false);
        break;
      case RETURN_VALUE:
        if (stack_.size() == 1) {
          Emit(Op::kReturn);
        } else {
          Fail("returns with more than the result on the stack");
        }
        break;
      default:
        Fail("unsupported instruction");
        break;
    }
  }

  std::span<const Bytecode> code_;
  CodeShape shape_;
  Function function_;
  // The block that each bytecode instruction starts, or kNone.
  std::pmr::vector<std::uint32_t> block_at_;
  // The first bytecode instruction of each block.
  std::pmr::vector<std::uint32_t> first_;
  // The value in each stack slot.
  std::pmr::vector<std::uint32_t> stack_;
  std::pmr::vector<std::uint32_t> work_;
  // The bytecode instruction that starts at each code unit, or kNone.
  std::pmr::vector<std::uint32_t> index_at_;
  const Bytecode* current_ = nullptr;
  std::uint32_t block_ = 0;
  bool boundary_ = false;
  Refusal refusal_;
};

}  // namespace

std::pmr::vector<Bytecode> Decode(std::span<const std::uint8_t> code,
                                  std::span<const std::uint8_t, 256> caches,
                                  std::pmr::memory_resource* arena) {
  std::pmr::vector<Bytecode> decoded(arena);
  decoded.reserve(code.size() / 2);
  std::uint32_t oparg = 0;
  std::uint8_t extended = 0;
  for (std::size_t unit = 0; unit < code.size() / 2; ++unit) {
    const std::uint8_t opcode = code[2 * unit];
    oparg = (oparg << 8U) | code[(2 * unit) + 1];
    // An oparg has 32 bits, so it takes three prefixes at most. One more stays
    // as an instruction of its own, which Build() refuses.
    if (opcode == EXTENDED_ARG && extended < 3) {
      ++extended;
      continue;
    }
    const auto offset = static_cast<std::uint32_t>(unit);
    const std::uint32_t next = offset + 1 + caches[opcode];
    Bytecode bytecode{.opcode = opcode,
                      .extended = extended,
                      .oparg = oparg,
                      .offset = offset};
    if (IsForwardJump(opcode) && oparg < kNone - next) {
      bytecode.target = next + oparg;
    } else if (IsBackwardJump(opcode) && oparg <= next) {
      bytecode.target = next - oparg;
    }
    decoded.push_back(bytecode);
    oparg = 0;
    extended = 0;
    unit += caches[opcode];
  }
  return decoded;
}

std::expected<Function, Refusal> Build(std::span<const Bytecode> code,
                                       const CodeShape& shape,
                                       std::pmr::memory_resource* arena) {
  return Builder(code, shape, arena).Run();
}

}  // namespace quasar::ir
