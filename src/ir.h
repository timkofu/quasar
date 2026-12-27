// The compiler's intermediate representation: basic blocks of SSA instructions
// built from bytecode. Nothing here needs Python.h, so it is built, verified
// and tested without an interpreter.
//
// One invariant keeps this first tier simple and lets the interpreter take over
// with nothing to rebuild: the live values of a block are the frame's operand
// stack in the interpreter's order, so the value k places from the bottom lives
// in stack slot k. A block's
// parameters are the stack it is entered with and a jump passes the whole stack
// on, so no edge needs moves. Locals stay in the frame.
#ifndef QUASAR_IR_H_
#define QUASAR_IR_H_

#include <array>
#include <cstdint>
#include <memory_resource>
#include <string_view>
#include <utility>
#include <vector>

namespace quasar::ir {

enum class Op : std::uint8_t {
  kParam,     // a stack value the block is entered with; aux: its position
  kConstant,  // co_consts[aux]
  kSmallInt,  // the small int aux
  kCommonConstant,    // the interpreter's common constant aux
  kLoadLocal,         // local aux, as a new reference
  kLoadCheckedLocal,  // the same, raising UnboundLocalError if it is unbound
  kBorrowLocal,       // local aux, borrowed
  kSwapLocal,         // exchanges the top value with local aux
  kPop,               // releases the top value
  kCopy,      // a new reference to the value aux places down (1: the top)
  kSwap,      // exchanges the top value with the one aux places down
  kBinaryOp,  // BINARY_OP aux
  kPositive,  // +x
  kNegative,  // -x
  kInvert,    // ~x
  kNot,       // not x, where x is a bool
  kToBool,    // bool(x)
  kCompare,   // COMPARE_OP, with its oparg as aux
  kIs,        // x is y; aux 1: x is not y
  kIsNone,    // x is None
  kPeriodic,  // the interpreter's periodic checks: entry and back edges
  kJump,      // to successors[0]
  kBranch,    // pops a bool: successors[0] if it equals aux, else successors[1]
  kReturn,    // pops the result
};

// How many values an instruction takes from the top of the stack and leaves
// there. kCopy also reads one further down and kSwap only moves values.
struct OpInfo {
  std::string_view name;
  std::uint8_t pops = 0;
  std::uint8_t pushes = 0;
  bool terminator = false;
};

// Indexed by Op.
inline constexpr auto kOps = std::to_array<OpInfo>({
    {"param", 0, 1},        {"constant", 0, 1},
    {"small_int", 0, 1},    {"common_constant", 0, 1},
    {"load_local", 0, 1},   {"load_checked_local", 0, 1},
    {"borrow_local", 0, 1}, {"swap_local", 1, 1},
    {"pop", 1, 0},          {"copy", 0, 1},
    {"swap", 0, 0},         {"binary_op", 2, 1},
    {"positive", 1, 1},     {"negative", 1, 1},
    {"invert", 1, 1},       {"not", 1, 1},
    {"to_bool", 1, 1},      {"compare", 2, 1},
    {"is", 2, 1},           {"is_none", 1, 1},
    {"periodic", 0, 0},     {"jump", 0, 0, true},
    {"branch", 1, 0, true}, {"return", 1, 0, true},
});
static_assert(kOps.size() == std::to_underlying(Op::kReturn) + 1);

constexpr const OpInfo& Info(Op op) { return kOps[std::to_underlying(op)]; }

inline constexpr std::uint32_t kNone = ~std::uint32_t{0};

struct Instruction {
  Op op = Op::kParam;
  // True for the first instruction from a bytecode instruction: the frame is
  // then exactly as the interpreter would have it, so it can take over there.
  bool boundary = false;
  std::uint8_t extended = 0;  // EXTENDED_ARG units before the bytecode
  std::uint16_t depth = 0;    // values on the stack before it
  std::uint32_t aux = 0;
  std::uint32_t offset = 0;  // of its bytecode instruction, in code units
  // Indexes of the instructions whose values it uses, deepest first.
  std::array<std::uint32_t, 2> operands = {kNone, kNone};
};

struct Block {
  std::uint32_t begin = 0;  // its instructions are [begin, end)
  std::uint32_t end = 0;
  std::uint32_t offset = 0;  // of its first bytecode instruction
  std::uint16_t params = 0;  // stack depth on entry
  bool reachable = false;
  // Entered by a back edge: on-stack replacement can enter here too.
  bool loop_header = false;
  std::array<std::uint32_t, 2> successors = {kNone, kNone};
};

struct Function {
  explicit Function(std::pmr::memory_resource* arena)
      : instructions(arena), blocks(arena) {}

  std::pmr::vector<Instruction> instructions;
  // In bytecode order, so that fall-through edges need no jumps. Block 0 is the
  // entry.
  std::pmr::vector<Block> blocks;
  std::uint32_t max_depth = 0;
};

// What the IR needs to know about the code object.
struct CodeShape {
  std::uint32_t locals = 0;      // co_nlocalsplus
  std::uint32_t constants = 0;   // len(co_consts)
  std::uint32_t stack_size = 0;  // co_stacksize
};

}  // namespace quasar::ir

#endif  // QUASAR_IR_H_
