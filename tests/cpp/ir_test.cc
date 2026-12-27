#include "ir.h"

#include <gtest/gtest.h>
#include <opcode.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory_resource>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir_builder.h"
#include "ir_verifier.h"

namespace {

using quasar::ir::Block;
using quasar::ir::Build;
using quasar::ir::CodeShape;
using quasar::ir::Decode;
using quasar::ir::Function;
using quasar::ir::Info;
using quasar::ir::Instruction;
using quasar::ir::kNone;
using quasar::ir::Op;
using quasar::ir::Refusal;
using quasar::ir::Verify;

using Assembly = std::vector<std::pair<std::uint8_t, std::uint8_t>>;

constexpr CodeShape kShape = {.locals = 4, .constants = 2, .stack_size = 8};

// Without inline caches, so that offsets in the tests are instruction numbers.
constexpr std::array<std::uint8_t, 256> kNoCaches{};

std::uint8_t Pair(unsigned first, unsigned second) {
  return static_cast<std::uint8_t>((first << 4U) | second);
}

std::vector<std::uint8_t> Bytes(const Assembly& assembly) {
  std::vector<std::uint8_t> bytes;
  for (const auto& [opcode, oparg] : assembly) {
    bytes.push_back(opcode);
    bytes.push_back(oparg);
  }
  return bytes;
}

std::expected<Function, Refusal> BuildFrom(const Assembly& assembly,
                                           CodeShape shape = kShape) {
  auto* arena = std::pmr::new_delete_resource();
  const std::vector<std::uint8_t> bytes = Bytes(assembly);
  return Build(Decode(bytes, kNoCaches, arena), shape, arena);
}

// The names of a block's instructions, without its parameters.
std::vector<std::string_view> Names(const Function& function,
                                    std::size_t block) {
  std::vector<std::string_view> names;
  const Block& b = function.blocks.at(block);
  for (std::uint32_t i = b.begin + b.params; i < b.end; ++i) {
    names.push_back(Info(function.instructions[i].op).name);
  }
  return names;
}

// i = 0; while i < n: i += 1; return i, with n in local 0 and i in local 1.
const Assembly kLoop = {
    {RESUME, 0},         {LOAD_SMALL_INT, 0},
    {STORE_FAST, 1},     {LOAD_FAST_BORROW_LOAD_FAST_BORROW, Pair(1, 0)},
    {COMPARE_OP, 16},    {POP_JUMP_IF_FALSE, 6},
    {NOT_TAKEN, 0},      {LOAD_FAST_BORROW, 1},
    {LOAD_SMALL_INT, 1}, {BINARY_OP, NB_INPLACE_ADD},
    {STORE_FAST, 1},     {JUMP_BACKWARD, 9},
    {LOAD_FAST, 1},      {RETURN_VALUE, 0},
};

TEST(IrBuilderTest, BuildsALoop) {
  const std::expected<Function, Refusal> function = BuildFrom(kLoop);
  ASSERT_TRUE(function.has_value()) << function.error().reason;
  EXPECT_EQ(Verify(*function, kShape), nullptr);
  ASSERT_EQ(function->blocks.size(), 4U);
  using Ops = std::vector<std::string_view>;
  EXPECT_EQ(Names(*function, 0),
            (Ops{"periodic", "small_int", "swap_local", "pop", "jump"}));
  EXPECT_EQ(Names(*function, 1),
            (Ops{"borrow_local", "borrow_local", "compare", "branch"}));
  EXPECT_EQ(Names(*function, 2),
            (Ops{"borrow_local", "small_int", "binary_op", "swap_local", "pop",
                 "periodic", "jump"}));
  EXPECT_EQ(Names(*function, 3), (Ops{"load_local", "return"}));
  EXPECT_TRUE(function->blocks[1].loop_header);
  EXPECT_FALSE(function->blocks[2].loop_header);
  // Jumps if the condition is false, else falls through.
  EXPECT_EQ(function->blocks[1].successors,
            (std::array<std::uint32_t, 2>{3, 2}));
  EXPECT_EQ(function->blocks[2].successors[0], 1U);
  EXPECT_EQ(function->max_depth, 2U);
}

TEST(IrBuilderTest, TheInterpreterCanTakeOverOnlyBetweenBytecodes) {
  const std::expected<Function, Refusal> function = BuildFrom(kLoop);
  ASSERT_TRUE(function.has_value());
  // swap_local, pop: both from the STORE_FAST at offset 2.
  const Block& entry = function->blocks[0];
  const Instruction& swap = function->instructions[entry.begin + 2];
  const Instruction& pop = function->instructions[entry.begin + 3];
  EXPECT_EQ(swap.offset, 2U);
  EXPECT_EQ(pop.offset, 2U);
  EXPECT_TRUE(swap.boundary);
  EXPECT_FALSE(pop.boundary);
}

// CPython releases the old value of the stored local only after the load.
TEST(IrBuilderTest, StoreThenLoadReleasesTheOldValueLast) {
  const std::expected<Function, Refusal> function =
      BuildFrom({{RESUME, 0},
                 {LOAD_FAST, 0},
                 {STORE_FAST_LOAD_FAST, Pair(1, 1)},
                 {RETURN_VALUE, 0}});
  ASSERT_TRUE(function.has_value()) << function.error().reason;
  EXPECT_EQ(Verify(*function, kShape), nullptr);
  using Ops = std::vector<std::string_view>;
  EXPECT_EQ(Names(*function, 0), (Ops{"periodic", "load_local", "swap_local",
                                      "load_local", "swap", "pop", "return"}));
  // The result is what the load made, not the old value.
  const Instruction& result = function->instructions.back();
  EXPECT_EQ(function->instructions[result.operands[0]].op, Op::kLoadLocal);
  EXPECT_EQ(function->instructions[result.operands[0]].aux, 1U);
}

TEST(IrBuilderTest, FollowsValuesThroughSwapsAndCopies) {
  const std::expected<Function, Refusal> function =
      BuildFrom({{RESUME, 0},
                 {LOAD_FAST, 0},
                 {LOAD_FAST, 1},
                 {SWAP, 2},
                 {COPY, 2},
                 {POP_TOP, 0},
                 {STORE_FAST_STORE_FAST, Pair(2, 3)},
                 {LOAD_FAST, 2},
                 {RETURN_VALUE, 0}});
  ASSERT_TRUE(function.has_value()) << function.error().reason;
  EXPECT_EQ(Verify(*function, kShape), nullptr);
  EXPECT_EQ(function->max_depth, 3U);
}

TEST(IrBuilderTest, TestsForNoneBeforeBranching) {
  const std::expected<Function, Refusal> function =
      BuildFrom({{RESUME, 0},
                 {LOAD_FAST_BORROW, 0},
                 {POP_JUMP_IF_NOT_NONE, 2},
                 {LOAD_COMMON_CONSTANT, 7},
                 {RETURN_VALUE, 0},
                 {LOAD_FAST, 0},
                 {RETURN_VALUE, 0}});
  ASSERT_TRUE(function.has_value()) << function.error().reason;
  EXPECT_EQ(Verify(*function, kShape), nullptr);
  using Ops = std::vector<std::string_view>;
  EXPECT_EQ(Names(*function, 0),
            (Ops{"periodic", "borrow_local", "is_none", "branch"}));
  EXPECT_EQ(function->instructions[function->blocks[0].end - 1].aux, 0U);
}

struct RefusedCode {
  const char* reason;
  Assembly assembly;
};

TEST(IrBuilderTest, RefusesWhatItCannotCompile) {
  const std::array cases = {
      RefusedCode{"unsupported instruction",
                  {{RESUME, 0}, {LOAD_FAST, 0}, {CALL, 0}, {RETURN_VALUE, 0}}},
      RefusedCode{"jump to where no instruction starts",
                  {{RESUME, 0}, {JUMP_FORWARD, 9}, {RETURN_VALUE, 0}}},
      RefusedCode{"stack underflow", {{RESUME, 0}, {POP_TOP, 0}}},
      RefusedCode{"stack underflow",
                  {{RESUME, 0}, {LOAD_SMALL_INT, 1}, {SWAP, 2}}},
      RefusedCode{"stack depth differs between the paths to a block",
                  {{RESUME, 0},
                   {LOAD_SMALL_INT, 1},
                   {POP_JUMP_IF_TRUE, 1},
                   {LOAD_SMALL_INT, 2},
                   {RETURN_VALUE, 0}}},
      RefusedCode{"runs past the end of the code",
                  {{RESUME, 0}, {LOAD_SMALL_INT, 1}}},
      RefusedCode{"loops back to the start of the function",
                  {{RESUME, 0}, {JUMP_BACKWARD, 2}}},
      RefusedCode{"oparg out of range",
                  {{RESUME, 0}, {LOAD_FAST, 4}, {RETURN_VALUE, 0}}},
      RefusedCode{"returns with more than the result on the stack",
                  {{RESUME, 0},
                   {LOAD_SMALL_INT, 1},
                   {LOAD_SMALL_INT, 1},
                   {RETURN_VALUE, 0}}},
      RefusedCode{"unsupported instruction",  // a fourth prefix
                  {{RESUME, 0},
                   {EXTENDED_ARG, 1},
                   {EXTENDED_ARG, 1},
                   {EXTENDED_ARG, 1},
                   {EXTENDED_ARG, 1},
                   {LOAD_CONST, 0},
                   {RETURN_VALUE, 0}}},
      RefusedCode{"unsupported intrinsic",
                  {{RESUME, 0}, {LOAD_FAST, 0}, {CALL_INTRINSIC_1, 1}}},
  };
  for (const RefusedCode& refused : cases) {
    const std::expected<Function, Refusal> function =
        BuildFrom(refused.assembly);
    ASSERT_FALSE(function.has_value()) << refused.reason;
    EXPECT_STREQ(function.error().reason, refused.reason);
  }
  const std::expected<Function, Refusal> deep =
      BuildFrom({{RESUME, 0}, {LOAD_SMALL_INT, 1}, {LOAD_SMALL_INT, 1}},
                {.locals = 0, .constants = 0, .stack_size = 1});
  ASSERT_FALSE(deep.has_value());
  EXPECT_STREQ(deep.error().reason, "stack deeper than co_stacksize");
}

TEST(IrBuilderTest, NamesTheInstructionItRefuses) {
  const std::expected<Function, Refusal> function =
      BuildFrom({{RESUME, 0}, {LOAD_FAST, 0}, {CALL, 0}, {RETURN_VALUE, 0}});
  ASSERT_FALSE(function.has_value());
  EXPECT_EQ(function.error().opcode, CALL);
  EXPECT_EQ(function.error().offset, 2U);
}

TEST(IrDecodeTest, FoldsExtendedArgsAndSkipsCaches) {
  std::array<std::uint8_t, 256> caches{};
  caches[BINARY_OP] = 2;
  caches[JUMP_BACKWARD] = 1;
  const std::vector<std::uint8_t> bytes = Bytes({{EXTENDED_ARG, 1},
                                                 {LOAD_CONST, 2},
                                                 {BINARY_OP, 0},
                                                 {CACHE, 0},
                                                 {CACHE, 0},
                                                 {JUMP_BACKWARD, 7},
                                                 {CACHE, 0},
                                                 {JUMP_FORWARD, 3}});
  const auto decoded = Decode(bytes, caches, std::pmr::new_delete_resource());
  ASSERT_EQ(decoded.size(), 4U);
  EXPECT_EQ(decoded[0].oparg, 258U);
  EXPECT_EQ(decoded[0].offset, 1U);
  EXPECT_EQ(decoded[0].extended, 1U);
  EXPECT_EQ(decoded[2].offset, 5U);
  EXPECT_EQ(decoded[2].target, 0U);  // 7 back from the instruction after it
  EXPECT_EQ(decoded[3].target, 11U);
  EXPECT_EQ(decoded[1].target, kNone);
}

// Wrapped around, this would be a jump to itself with no periodic check.
TEST(IrDecodeTest, ForwardJumpsDoNotWrapAround) {
  const std::vector<std::uint8_t> bytes = Bytes({{RESUME, 0},
                                                 {EXTENDED_ARG, 255},
                                                 {EXTENDED_ARG, 255},
                                                 {EXTENDED_ARG, 255},
                                                 {JUMP_FORWARD, 252}});
  const auto decoded =
      Decode(bytes, kNoCaches, std::pmr::new_delete_resource());
  ASSERT_EQ(decoded.size(), 2U);
  EXPECT_EQ(decoded[1].target, kNone);
}

TEST(IrVerifierTest, FindsBrokenInvariants) {
  const std::expected<Function, Refusal> built = BuildFrom(kLoop);
  ASSERT_TRUE(built.has_value());
  {
    Function function = *built;
    const Block& body = function.blocks[2];
    function.instructions[body.begin + 2].operands[0] = 0;
    EXPECT_STREQ(Verify(function, kShape),
                 "operands are not the values on the stack");
  }
  {
    Function function = *built;
    --function.blocks[3].end;  // drops the return
    EXPECT_STREQ(Verify(function, kShape),
                 "terminator not at the end of a block");
  }
  {
    Function function = *built;
    function.blocks[1].successors[0] = kNone;
    EXPECT_STREQ(Verify(function, kShape),
                 "successor missing or with another stack depth");
  }
  {
    Function function = *built;
    function.instructions[function.blocks[0].begin + 1].aux = 9999;
    EXPECT_STREQ(Verify(function, kShape), "aux out of range");
  }
  {
    Function function = *built;
    function.blocks[1].successors[1] = 1;  // to itself
    EXPECT_STREQ(Verify(function, kShape), "loop without a periodic check");
  }
  {
    Function function = *built;
    function.instructions[function.blocks[0].begin].boundary = false;
    EXPECT_STREQ(Verify(function, kShape),
                 "periodic check inside a bytecode instruction");
  }
}

// Whatever the builder is given, it either refuses or returns valid IR. The
// sanitizer builds check that it does so without reading out of bounds.
TEST(IrBuilderTest, RandomCodeIsRefusedOrValid) {
  constexpr std::array<std::uint8_t, 24> kOpcodes = {
      RESUME,
      LOAD_CONST,
      LOAD_SMALL_INT,
      LOAD_FAST,
      LOAD_FAST_LOAD_FAST,
      STORE_FAST,
      STORE_FAST_STORE_FAST,
      STORE_FAST_LOAD_FAST,
      POP_TOP,
      COPY,
      SWAP,
      BINARY_OP,
      COMPARE_OP,
      TO_BOOL,
      POP_JUMP_IF_FALSE,
      POP_JUMP_IF_NONE,
      JUMP_FORWARD,
      JUMP_BACKWARD,
      RETURN_VALUE,
      EXTENDED_ARG,
      UNARY_NOT,
      IS_OP,
      NOP,
      CALL,
  };
  // minstd_rand with `%`, rather than a distribution: the same cases with
  // every standard library, and no unsigned wrap for the sanitizers to report.
  // NOLINTNEXTLINE(bugprone-random-generator-seed): the same cases every run
  std::minstd_rand random(1);
  const auto pick = [&random](std::size_t count) { return random() % count; };
  int built = 0;
  for (int trial = 0; trial < 200'000; ++trial) {
    Assembly assembly = {{RESUME, 0}};
    for (std::size_t i = pick(24) + 1; i > 0; --i) {
      assembly.emplace_back(kOpcodes[pick(kOpcodes.size())],
                            static_cast<std::uint8_t>(pick(7)));
    }
    assembly.emplace_back(RETURN_VALUE, 0);
    const std::expected<Function, Refusal> function = BuildFrom(assembly);
    if (function.has_value()) {
      ++built;
      ASSERT_EQ(Verify(*function, kShape), nullptr)
          << Verify(*function, kShape) << " in trial " << trial;
    }
  }
  EXPECT_GT(built, 1000);
}

}  // namespace
