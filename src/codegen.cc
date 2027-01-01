#include "codegen.h"

#include <asmjit/x86.h>
#include <opcode.h>

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <utility>
#include <vector>

#include "ir.h"

namespace quasar {
namespace {

namespace x64 = asmjit::x86;
using asmjit::Imm;
using asmjit::Label;
using x64::Mem;

// Stack references of the free-threaded build: bit 0 marks a reference that is
// not owned, and alone it is the null reference.
constexpr std::int32_t kNotOwned = 1;
constexpr std::int32_t kNull = 1;

// Callee-saved, so they hold across the calls into CPython.
constexpr auto kFrame = x64::rbx;
constexpr auto kThreadState = x64::r12;
constexpr auto kBytecode = x64::r13;
constexpr auto kRecord = x64::r14;
constexpr auto kHeld = x64::r15;  // a result while its operands are released

class FirstError final : public asmjit::ErrorHandler {
 public:
  void handle_error(asmjit::Error error, const char* /*message*/,
                    asmjit::BaseEmitter* /*origin*/) override {
    if (error_ == asmjit::Error::kOk) {
      error_ = error;
    }
  }
  asmjit::Error error() const { return error_; }

 private:
  asmjit::Error error_ = asmjit::Error::kOk;
};

// Code out of the way of the fast paths, emitted after all blocks.
struct Cold {
  enum class Kind : std::uint8_t { kDeoptimize, kPeriodic, kUnbound };
  Kind kind = Kind::kDeoptimize;
  const ir::Instruction* instruction = nullptr;
  Label entry;
  Label back;                  // where a periodic check goes on
  std::uint32_t previous = 0;  // as in Exit
};

class Generator {
 public:
  Generator(const ir::Function& function, const CodegenInput& input,
            x64::Assembler& a)
      : function_(function),
        input_(input),
        layout_(input.layout),
        a_(a),
        labels_(function.blocks.get_allocator().resource()),
        cold_(function.blocks.get_allocator().resource()) {}

  void Run() {
    epilogue_ = a_.new_label();
    raise_ = a_.new_label();
    labels_.reserve(function_.blocks.size());
    for (std::size_t i = 0; i < function_.blocks.size(); ++i) {
      labels_.push_back(a_.new_label());
    }
    Prologue();
    Dispatch();
    for (std::uint32_t id = 0; id < function_.blocks.size(); ++id) {
      if (function_.blocks[id].reachable) {
        EmitBlock(id);
      }
    }
    for (const Cold& cold : cold_) {
      EmitCold(cold);
    }
    Exits();
  }

 private:
  void Prologue() {
    a_.endbr64();
    a_.push(x64::rbp);
    a_.mov(x64::rbp, x64::rsp);
    a_.push(kFrame);
    a_.push(kThreadState);
    a_.push(kBytecode);
    a_.push(kRecord);
    a_.push(kHeld);
    a_.sub(x64::rsp, 8);  // calls want rsp on a 16-byte boundary
    a_.mov(kFrame, x64::rdi);
    a_.mov(kThreadState, x64::rsi);
    a_.mov(kBytecode, x64::rdx);
    a_.mov(kRecord, x64::r8);
  }

  // Goes to the start, or into the loop whose header is at the entry offset (in
  // rcx) if the frame's stack has the depth the code expects there.
  void Dispatch() {
    const Label missed = a_.new_label();
    a_.test(x64::rcx, x64::rcx);
    a_.jz(labels_[0]);
    std::pmr::vector<std::pair<std::uint32_t, Label>> entries(
        function_.blocks.get_allocator().resource());
    for (std::uint32_t id = 0; id < function_.blocks.size(); ++id) {
      const ir::Block& block = function_.blocks[id];
      if (block.reachable && block.loop_header) {
        entries.emplace_back(id, a_.new_label());
        a_.cmp(x64::rcx, Imm(block.offset));
        a_.je(entries.back().second);
      }
    }
    a_.bind(missed);
    Leave(ExitStatus::kNotEntered);
    for (const auto& [id, check] : entries) {
      a_.bind(check);
      a_.lea(x64::rax, Slot(function_.blocks[id].params));
      a_.cmp(x64::qword_ptr(kFrame, layout_.frame_stackpointer), x64::rax);
      a_.jne(missed);
      a_.jmp(labels_[id]);
    }
  }

  void EmitBlock(std::uint32_t id) {
    const ir::Block& block = function_.blocks[id];
    a_.bind(labels_[id]);
    std::uint32_t skip_after = ir::kNone;
    Label skip;
    // Every block ends at a boundary or at a jump into one, where what ran code
    // has been looked after.
    ran_code_ = false;
    // Which instruction ran before a block depends on the way into it.
    previous_ = 0;
    current_ = 0;
    for (std::uint32_t i = block.begin; i < block.end; ++i) {
      const ir::Instruction& in = function_.instructions[i];
      if (in.boundary) {
        previous_ = current_;
        current_ = in.offset + 1;
      }
      if (input_.stress && in.boundary) {
        a_.lock().dec(x64::qword_ptr(kRecord, layout_.record_countdown));
        a_.jz(AddCold(Cold::Kind::kDeoptimize, in));
      }
      // The jump that stands for falling through to the next block is between
      // bytecode instructions too.
      if (ran_code_ && (in.boundary || in.op == ir::Op::kJump)) {
        ran_code_ = false;
        // The periodic check covers this, and a return has one.
        if (in.op != ir::Op::kPeriodic && in.op != ir::Op::kReturn) {
          CheckWatched(in);
        }
      }
      if (in.op == ir::Op::kBinaryOp && StoresBack(block, i)) {
        skip_after = i + 2;
        skip = a_.new_label();
        TryAppend(in, function_.instructions[i + 1].aux, skip);
      }
      Lower(id, in);
      if (i == skip_after) {
        a_.bind(skip);
        ran_code_ = true;  // by the helper, on the path that skipped here
      }
    }
  }

  void Lower(std::uint32_t id, const ir::Instruction& in) {
    const std::uint32_t depth = in.depth;
    switch (in.op) {
      case ir::Op::kParam:
        break;  // the value is in its slot already
      case ir::Op::kConstant:
        PushBorrowed(depth, input_.constants.consts[in.aux]);
        break;
      case ir::Op::kSmallInt:
        PushBorrowed(depth, input_.constants.small_int_zero +
                                in.aux * input_.constants.small_int_size);
        break;
      case ir::Op::kCommonConstant:
        PushBorrowed(depth, input_.constants.common[in.aux]);
        break;
      case ir::Op::kLoadLocal:
        Duplicate(Local(in.aux), depth);
        break;
      case ir::Op::kLoadCheckedLocal:
        a_.cmp(Local(in.aux), Imm(kNull));
        a_.je(AddCold(Cold::Kind::kUnbound, in));
        Duplicate(Local(in.aux), depth);
        break;
      case ir::Op::kBorrowLocal:
        a_.mov(x64::rax, Local(in.aux));
        a_.or_(x64::rax, Imm(kNotOwned));
        a_.mov(Slot(depth), x64::rax);
        break;
      case ir::Op::kSwapLocal:
        Exchange(Slot(depth - 1), Local(in.aux));
        break;
      case ir::Op::kPop:
        Release(depth - 1, in);
        break;
      case ir::Op::kCopy:
        Duplicate(Slot(depth - in.aux), depth);
        break;
      case ir::Op::kSwap:
        Exchange(Slot(depth - 1), Slot(depth - in.aux));
        break;
      case ir::Op::kBinaryOp:
        BinaryOp(in);
        break;
      case ir::Op::kPositive:
        Unary(in, input_.helpers.positive);
        break;
      case ir::Op::kNegative:
        Unary(in, input_.helpers.negative);
        break;
      case ir::Op::kInvert:
        Unary(in, input_.helpers.invert);
        break;
      case ir::Op::kNot:
        Not(in);
        break;
      case ir::Op::kToBool:
        ToBool(in);
        break;
      case ir::Op::kCompare:
        Compare(in);
        break;
      case ir::Op::kIs:
        Is(in);
        break;
      case ir::Op::kIsNone:
        IsNone(in);
        break;
      case ir::Op::kPeriodic:
        CheckPeriodic(in);
        break;
      case ir::Op::kJump:
        Jump(id, function_.blocks[id].successors[0]);
        break;
      case ir::Op::kBranch:
        Branch(id, in);
        break;
      case ir::Op::kReturn:
        Return(in);
        break;
    }
  }

  // Calls CPython's function for the operator, then releases the operands,
  // right one first, as the interpreter does.
  void BinaryOp(const ir::Instruction& in) {
    Sync(in);
    LoadObject(x64::rdi, in.depth - 2);
    LoadObject(x64::rsi, in.depth - 1);
    CallOut(input_.constants.binary_ops[in.aux]);
    a_.test(x64::rax, x64::rax);
    a_.jz(raise_);
    Replace(in, 2);
  }

  void Unary(const ir::Instruction& in, std::uintptr_t function) {
    Sync(in);
    LoadObject(x64::rdi, in.depth - 1);
    CallOut(function);
    a_.test(x64::rax, x64::rax);
    a_.jz(raise_);
    Replace(in, 1);
  }

  void Compare(const ir::Instruction& in) {
    Sync(in);
    LoadObject(x64::rdi, in.depth - 2);
    LoadObject(x64::rsi, in.depth - 1);
    a_.mov(x64::edx, Imm(in.aux >> 5U));
    CallOut(input_.helpers.rich_compare);
    a_.test(x64::rax, x64::rax);
    a_.jz(raise_);
    if ((in.aux & 16U) != 0) {
      // The result's truth, which is part of the same instruction.
      a_.mov(kHeld, x64::rax);
      a_.mov(x64::rdi, x64::rax);
      CallOut(input_.helpers.is_true);
      a_.mov(x64::dword_ptr(x64::rsp), x64::eax);
      a_.mov(x64::rdi, kHeld);
      CallOut(input_.helpers.decref);
      a_.cmp(x64::dword_ptr(x64::rsp), Imm(0));
      a_.jl(raise_);
      a_.mov(x64::rax, Imm(Bool(false)));
      a_.mov(x64::rcx, Imm(Bool(true)));
      a_.cmovg(x64::rax, x64::rcx);
    }
    Replace(in, 2);
  }

  void Not(const ir::Instruction& in) {
    a_.mov(x64::rax, Slot(in.depth - 1));
    a_.or_(x64::rax, Imm(kNotOwned));
    a_.mov(x64::rcx, Imm(Bool(false)));
    a_.cmp(x64::rax, x64::rcx);
    a_.mov(x64::rax, x64::rcx);
    a_.mov(x64::rcx, Imm(Bool(true)));
    a_.cmove(x64::rax, x64::rcx);
    a_.mov(Slot(in.depth - 1), x64::rax);
  }

  void ToBool(const ir::Instruction& in) {
    Sync(in);
    LoadObject(x64::rdi, in.depth - 1);
    CallOut(input_.helpers.is_true);
    a_.mov(kHeld.r32(), x64::eax);
    Release(in.depth - 1, in);
    SetStackPointer(in.depth - 1);  // where an error leaves it
    a_.test(kHeld.r32(), kHeld.r32());
    a_.js(raise_);
    a_.mov(x64::rax, Imm(Bool(false)));
    a_.mov(x64::rcx, Imm(Bool(true)));
    a_.cmovnz(x64::rax, x64::rcx);
    a_.mov(Slot(in.depth - 1), x64::rax);
  }

  void Is(const ir::Instruction& in) {
    LoadObject(x64::rax, in.depth - 2);
    LoadObject(x64::rcx, in.depth - 1);
    a_.mov(kHeld, Imm(Bool(false)));
    a_.mov(x64::rdx, Imm(Bool(true)));
    a_.cmp(x64::rax, x64::rcx);
    if (in.aux == 0) {
      a_.cmove(kHeld, x64::rdx);
    } else {
      a_.cmovne(kHeld, x64::rdx);
    }
    Release(in.depth - 1, in);
    Release(in.depth - 2, in);
    a_.mov(Slot(in.depth - 2), kHeld);
  }

  void IsNone(const ir::Instruction& in) {
    const std::uint32_t top = in.depth - 1;
    const Label none = a_.new_label();
    const Label done = a_.new_label();
    LoadObject(x64::rax, top);
    a_.mov(x64::rcx, Imm(input_.constants.none));
    a_.cmp(x64::rax, x64::rcx);
    a_.je(none);
    Release(top, in);
    a_.mov(x64::rax, Imm(Bool(false)));
    a_.jmp(done);
    a_.bind(none);
    a_.mov(x64::rax, Imm(Bool(true)));
    a_.bind(done);
    a_.mov(Slot(top), x64::rax);
  }

  // The interpreter's periodic checks. Without them stop-the-world would wait
  // for a loop forever, and delayed memory frees would pile up.
  void CheckPeriodic(const ir::Instruction& in) {
    const Label done = a_.new_label();
    const Label slow = AddCold(Cold::Kind::kPeriodic, in, done);
    // A quiescent state: the code holds nothing that delayed frees protect.
    a_.mov(x64::rax, x64::qword_ptr(kThreadState, layout_.tstate_qsbr));
    a_.mov(x64::rcx, x64::qword_ptr(x64::rax, layout_.qsbr_shared));
    a_.mov(x64::rcx, x64::qword_ptr(x64::rcx, layout_.shared_write_sequence));
    a_.mov(x64::qword_ptr(x64::rax, layout_.qsbr_seq), x64::rcx);
    // Pending requests and changes to monitoring both show in eval_breaker.
    a_.mov(x64::rax, x64::qword_ptr(kThreadState, layout_.tstate_eval_breaker));
    a_.cmp(x64::rax, x64::qword_ptr(kRecord, layout_.record_version));
    a_.jne(slow);
    CheckLocalEvents(slow, done);
  }

  // After something that can run any code: a tool may have begun to watch.
  // Compiled code raises no events, so then the interpreter takes over, before
  // the instruction `in` begins.
  void CheckWatched(const ir::Instruction& in) {
    const Label done = a_.new_label();
    const Label slow = AddCold(Cold::Kind::kPeriodic, in, done);
    // The version only: requests wait for the periodic checks, as they do in
    // the interpreter.
    a_.mov(x64::rax, x64::qword_ptr(kThreadState, layout_.tstate_eval_breaker));
    a_.xor_(x64::rax, x64::qword_ptr(kRecord, layout_.record_version));
    a_.cmp(x64::rax, Imm(input_.constants.request_bits));
    a_.ja(slow);
    CheckLocalEvents(slow, done);
  }

  // Events set on this code alone do not change the version. Ends at `done`.
  void CheckLocalEvents(const Label& slow, const Label& done) {
    a_.mov(x64::rax, Imm(input_.constants.monitoring));
    a_.mov(x64::rax, x64::qword_ptr(x64::rax));
    a_.test(x64::rax, x64::rax);
    a_.jz(done);
    a_.mov(x64::rcx, x64::qword_ptr(x64::rax));
    a_.or_(x64::rcx, x64::qword_ptr(x64::rax, 8));
    a_.jnz(slow);
    a_.bind(done);
  }

  void Branch(std::uint32_t id, const ir::Instruction& in) {
    const ir::Block& block = function_.blocks[id];
    a_.mov(x64::rax, Slot(in.depth - 1));
    a_.or_(x64::rax, Imm(kNotOwned));
    a_.mov(x64::rcx, Imm(Bool(in.aux != 0)));
    a_.cmp(x64::rax, x64::rcx);
    a_.je(labels_[block.successors[0]]);
    Jump(id, block.successors[1]);
  }

  void Jump(std::uint32_t from, std::uint32_t to) {
    std::uint32_t next = from + 1;
    while (next < function_.blocks.size() &&
           !function_.blocks[next].reachable) {
      ++next;
    }
    if (to != next) {
      a_.jmp(labels_[to]);
    }
  }

  // The result stays on the frame's stack: the caller takes it from there, and
  // after on-stack replacement the interpreter runs the RETURN_VALUE itself.
  void Return(const ir::Instruction& in) {
    // Compiled code raises no events, so a tool that began to watch returns
    // while this ran must get this one from the interpreter.
    CheckPeriodic(in);
    Sync(in);
    Leave(ExitStatus::kReturned);
  }

  // `s += t` and `s = s + t` on a local: the interpreter appends to the str in
  // place, which keeps building one linear, so compiled code must too.
  bool StoresBack(const ir::Block& block, std::uint32_t i) const {
    const ir::Instruction& in = function_.instructions[i];
    return (in.aux == NB_ADD || in.aux == NB_INPLACE_ADD) &&
           i + 2 < block.end &&
           function_.instructions[i + 1].op == ir::Op::kSwapLocal &&
           function_.instructions[i + 1].boundary &&
           function_.instructions[i + 2].op == ir::Op::kPop;
  }

  // Goes to `done` if the helper did the add and the store that follow.
  void TryAppend(const ir::Instruction& in, std::uint32_t local,
                 const Label& done) {
    const Label generic = a_.new_label();
    LoadObject(x64::rax, in.depth - 2);
    a_.mov(x64::rcx, Imm(input_.constants.unicode_type));
    a_.cmp(x64::qword_ptr(x64::rax, layout_.object_type), x64::rcx);
    a_.jne(generic);
    SetInstrPtr(in.offset);
    SetStackPointer(in.depth - 2);  // the helper takes both operands
    a_.lea(x64::rdi, Slot(in.depth - 2));
    a_.lea(x64::rsi, Local(local));
    CallOut(input_.helpers.append);
    a_.test(x64::eax, x64::eax);
    a_.js(raise_);
    a_.jnz(done);
    a_.bind(generic);
  }

  Label AddCold(Cold::Kind kind, const ir::Instruction& in,
                const Label& back = {}) {
    const Label entry = a_.new_label();
    cold_.push_back(
        {.kind = kind,
         .instruction = &in,
         .entry = entry,
         .back = back,
         // Before a boundary instruction, or, for the jump that stands for
         // falling through, after the last one of the block.
         .previous = in.boundary ? previous_ : current_});
    return entry;
  }

  void EmitCold(const Cold& cold) {
    const ir::Instruction& in = *cold.instruction;
    // Where the interpreter takes the whole instruction up again.
    const std::uint32_t resume = in.offset - in.extended;
    a_.bind(cold.entry);
    switch (cold.kind) {
      case Cold::Kind::kDeoptimize:
        SetStackPointer(in.depth);
        Deoptimize(resume, cold.previous);
        break;
      case Cold::Kind::kUnbound:
        Sync(in);
        a_.mov(x64::rdi, kFrame);
        a_.mov(x64::esi, Imm(in.aux));
        Call(input_.helpers.unbound_local);
        a_.jmp(raise_);
        break;
      case Cold::Kind::kPeriodic:
        Sync(in);
        a_.mov(x64::rdi, kThreadState);
        a_.mov(x64::rsi, kRecord);
        a_.mov(x64::rdx, kFrame);
        Call(input_.helpers.periodic);
        a_.cmp(x64::al, Imm(std::to_underlying(Periodic::kContinue)));
        a_.je(cold.back);
        a_.cmp(x64::al, Imm(std::to_underlying(Periodic::kRaise)));
        a_.je(raise_);
        Deoptimize(resume, cold.previous);
        break;
    }
  }

  // Leaves for the interpreter, which is to go on at `resume`.
  void Deoptimize(std::uint32_t resume, std::uint32_t previous) {
    SetInstrPtr(resume);
    a_.mov(x64::rax, Imm(std::uint64_t{previous} << 32U |
                         std::to_underlying(ExitStatus::kDeoptimized)));
    a_.jmp(epilogue_);
  }

  void Exits() {
    a_.bind(raise_);
    Leave(ExitStatus::kRaised);
    a_.bind(epilogue_);
    a_.add(x64::rsp, 8);
    a_.pop(kHeld);
    a_.pop(kRecord);
    a_.pop(kBytecode);
    a_.pop(kThreadState);
    a_.pop(kFrame);
    a_.pop(x64::rbp);
    a_.ret();
  }

  void Leave(ExitStatus status) {
    a_.mov(x64::eax, Imm(std::to_underlying(status)));
    a_.jmp(epilogue_);
  }

  Mem Local(std::uint32_t index) const {
    return x64::qword_ptr(kFrame, layout_.frame_localsplus +
                                      static_cast<std::int32_t>(8 * index));
  }
  Mem Slot(std::uint32_t depth) const { return Local(input_.locals + depth); }

  std::uint64_t Bool(bool value) const {
    const Constants& constants = input_.constants;
    return (value ? constants.true_object : constants.false_object) |
           std::uint64_t{kNotOwned};
  }

  void Call(std::uintptr_t function) {
    a_.mov(x64::rax, Imm(function));
    a_.call(x64::rax);
  }

  // A call that can run any code.
  void CallOut(std::uintptr_t function) {
    Call(function);
    ran_code_ = true;
  }

  void SetInstrPtr(std::uint32_t offset) {
    a_.lea(x64::rax,
           x64::ptr(kBytecode, static_cast<std::int32_t>(2 * offset)));
    a_.mov(x64::qword_ptr(kFrame, layout_.frame_instr_ptr), x64::rax);
  }

  void SetStackPointer(std::uint32_t depth) {
    a_.lea(x64::rax, Slot(depth));
    a_.mov(x64::qword_ptr(kFrame, layout_.frame_stackpointer), x64::rax);
  }

  // The frame as the interpreter would have it while running `in`, for a call
  // that can run code.
  void Sync(const ir::Instruction& in) {
    SetInstrPtr(in.offset);
    SetStackPointer(in.depth);
  }

  void LoadObject(const x64::Gp& reg, std::uint32_t depth) {
    a_.mov(reg, Slot(depth));
    a_.and_(reg, Imm(~std::uint64_t{kNotOwned}));
  }

  void PushBorrowed(std::uint32_t depth, std::uintptr_t object) {
    a_.mov(x64::rax, Imm(object | std::uintptr_t{kNotOwned}));
    a_.mov(Slot(depth), x64::rax);
  }

  // Copies the value in `from` to slot `depth` as a new reference.
  void Duplicate(const Mem& from, std::uint32_t depth) {
    const Label done = a_.new_label();
    a_.mov(x64::rdi, from);
    a_.mov(Slot(depth), x64::rdi);
    a_.test(x64::dil, Imm(kNotOwned));
    a_.jnz(done);
    Call(input_.helpers.incref);
    a_.bind(done);
  }

  // Drops the value in slot `depth`, which the stack no longer has. Releasing
  // it can run any code, so the frame is brought up to date first.
  void Release(std::uint32_t depth, const ir::Instruction& in) {
    const Label done = a_.new_label();
    a_.mov(x64::rdi, Slot(depth));
    a_.test(x64::dil, Imm(kNotOwned));
    a_.jnz(done);
    SetInstrPtr(in.offset);
    SetStackPointer(depth);
    CallOut(input_.helpers.decref);
    a_.bind(done);
  }

  // With the result in rax: releases the top `count` values and puts it there.
  void Replace(const ir::Instruction& in, std::uint32_t count) {
    a_.mov(kHeld, x64::rax);
    for (std::uint32_t i = 1; i <= count; ++i) {
      Release(in.depth - i, in);
    }
    a_.mov(Slot(in.depth - count), kHeld);
  }

  void Exchange(const Mem& left, const Mem& right) {
    a_.mov(x64::rax, left);
    a_.mov(x64::rcx, right);
    a_.mov(left, x64::rcx);
    a_.mov(right, x64::rax);
  }

  const ir::Function& function_;
  const CodegenInput& input_;
  const Layout& layout_;
  x64::Assembler& a_;
  std::pmr::vector<Label> labels_;  // by block
  std::pmr::vector<Cold> cold_;
  Label epilogue_;
  Label raise_;
  bool ran_code_ = false;  // since the last check of what is watching
  // In the block being emitted: 1 + the code unit of the current bytecode
  // instruction and of the one before it, 0 where not known.
  std::uint32_t current_ = 0;
  std::uint32_t previous_ = 0;
};

}  // namespace

asmjit::Error Generate(const ir::Function& function, const CodegenInput& input,
                       asmjit::CodeHolder& code) {
  FirstError errors;
  code.set_error_handler(&errors);
  x64::Assembler a(&code);
  Generator(function, input, a).Run();
  code.reset_error_handler();  // `errors` goes away
  return errors.error();
}

}  // namespace quasar
