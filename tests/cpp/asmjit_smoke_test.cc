// A smoke test for the JIT's foundation, not for Quasar's own logic. It shows
// that, on the machine running the tests:
//   * AsmJit builds with our toolchain and flags,
//   * the OS lets the process map memory as executable, and
//   * code generated at run time executes and returns the right value.
// If this fails nothing built on top can be trusted, and the cause is easier to
// find here than inside the extension module.

#include <asmjit/x86.h>
#include <gtest/gtest.h>

namespace {

using asmjit::Error;

TEST(AsmJitSmokeTest, GeneratedFunctionRuns) {
  // Dual mapping (a writable and an executable view of the same pages) is how
  // Quasar will manage code memory, so the smoke test uses it as well.
  asmjit::JitAllocator::CreateParams params{};
  params.options = asmjit::JitAllocatorOptions::kUseDualMapping;
  asmjit::JitRuntime runtime(&params);

  asmjit::CodeHolder code;
  ASSERT_TRUE(code.init(runtime.environment()) == Error::kOk);

  // int f() { return 42; }
  asmjit::x86::Assembler assembler(&code);
  assembler.mov(asmjit::x86::eax, 42);
  assembler.ret();

  int (*function)() = nullptr;
  ASSERT_TRUE(runtime.add(&function, &code) == Error::kOk);
  ASSERT_NE(function, nullptr);
  EXPECT_EQ(function(), 42);
  EXPECT_TRUE(runtime.release(function) == Error::kOk);
}

}  // namespace
