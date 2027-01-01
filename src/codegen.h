// x64 code for the IR.
//
// The generated code keeps every value in the frame's stack slots, where the
// garbage collector looks for it. The frame's instr_ptr and stackpointer are
// written only where they are read: before a call that can run any code, and on
// the way out.
//
// Nothing here needs Python.h: the runtime passes in the layout of the
// structures the code reads and the addresses of what it calls.
#ifndef QUASAR_SRC_CODEGEN_H_
#define QUASAR_SRC_CODEGEN_H_

#include <asmjit/core.h>

#include <cstddef>
#include <cstdint>
#include <span>

#include "ir.h"

namespace quasar {

// Why compiled code returned.
enum class ExitStatus : std::uint8_t {
  kReturned,     // the result is on top of the frame's stack
  kDeoptimized,  // the interpreter is to go on from the frame
  kRaised,      // an exception is set; the frame is at the instruction at fault
  kNotEntered,  // nothing ran: no entry fits the frame's state
};

// What compiled code returns, in rax. Values are not part of it: they are in
// the frame.
struct Exit {
  ExitStatus status = ExitStatus::kNotEntered;
  // After kDeoptimized: 1 + the code unit of the instruction that ran before
  // the one the frame is left at, or 0 if that is not known. The interpreter
  // needs it to raise a line event that falls between the two.
  std::uint32_t previous = 0;
};

// The code builds it in rax by hand.
static_assert(sizeof(Exit) == sizeof(std::uint64_t) &&
              offsetof(Exit, status) == 0 && offsetof(Exit, previous) == 4);

// The type of compiled code. `entry_offset` is 0 to start a call, or the code
// unit of a loop header to enter the frame's loop there. `bytecode` is the one
// the frame's instr_ptr points into.
using CompiledCode = Exit(void* frame, void* tstate, const void* bytecode,
                          std::uint64_t entry_offset, void* record);

// Byte offsets of what generated code reads and writes.
struct Layout {
  std::int32_t frame_instr_ptr = 0;
  std::int32_t frame_stackpointer = 0;
  std::int32_t frame_localsplus = 0;
  std::int32_t object_type = 0;
  std::int32_t tstate_eval_breaker = 0;
  std::int32_t tstate_qsbr = 0;
  std::int32_t qsbr_seq = 0;
  std::int32_t qsbr_shared = 0;
  std::int32_t shared_write_sequence = 0;
  std::int32_t record_version = 0;    // the eval_breaker to expect
  std::int32_t record_countdown = 0;  // boundaries left, when stressed
};

// What a periodic check that found something asks for.
enum class Periodic : std::uint8_t { kContinue, kDeoptimize, kRaise };

// Addresses of the functions generated code calls, all System V. An object is a
// PyObject*, a ref a _PyStackRef.
struct Helpers {
  std::uintptr_t incref = 0;    // void(object)
  std::uintptr_t decref = 0;    // void(object); may run any code
  std::uintptr_t positive = 0;  // object(object), null on error
  std::uintptr_t negative = 0;
  std::uintptr_t invert = 0;
  std::uintptr_t is_true = 0;        // int(object), -1 on error
  std::uintptr_t rich_compare = 0;   // object(object, object, int)
  std::uintptr_t unbound_local = 0;  // void(frame, int): raises
  // int(ref* operands, ref* local): appends operands[1] to the str in the local
  // in place. 0 if that does not apply, 1 done, -1 with an exception set.
  std::uintptr_t append = 0;
  std::uintptr_t periodic = 0;  // Periodic(tstate, record, frame)
};

// Objects and addresses the generated code embeds. All outlive the code.
struct Constants {
  std::span<const std::uintptr_t> consts;      // co_consts
  std::span<const std::uintptr_t> common;      // the common constants
  std::span<const std::uintptr_t> binary_ops;  // by BINARY_OP's oparg
  std::uintptr_t small_int_zero = 0;  // the interpreter's small ints lie in a
  std::size_t small_int_size = 0;     // row: n is n of these further on
  std::uintptr_t none = 0;
  std::uintptr_t false_object = 0;
  std::uintptr_t true_object = 0;
  std::uintptr_t unicode_type = 0;
  // The bits of eval_breaker that are requests; those above are the
  // instrumentation version.
  std::uint32_t request_bits = 0;
  std::uintptr_t monitoring = 0;  // of the code's _co_monitoring pointer
};

struct CodegenInput {
  const Layout& layout;
  const Helpers& helpers;
  const Constants& constants;
  std::uint32_t locals = 0;  // co_nlocalsplus
  // Count record_countdown down at every bytecode boundary and deoptimize where
  // it reaches zero, to exercise every way out.
  bool stress = false;
};

// Emits the code of `function`, which must have passed Verify(), into `code`,
// which must be initialized and empty.
asmjit::Error Generate(const ir::Function& function, const CodegenInput& input,
                       asmjit::CodeHolder& code);

}  // namespace quasar

#endif  // QUASAR_SRC_CODEGEN_H_
