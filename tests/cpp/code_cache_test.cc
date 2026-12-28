#include "code_cache.h"

#include <asmjit/x86.h>
#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <latch>
#include <thread>
#include <vector>

namespace {

using quasar::Activation;
using quasar::CodeBlock;
using quasar::CodeCache;
using quasar::CodeCacheError;

// The published functions call `function(argument)`, so that a test can act
// while the code is running, and then return their number.
using Hook = void(void*);
using Code = int(Hook*, void*);

constexpr std::size_t kCapacity = std::size_t{1U} << 20U;

std::expected<const CodeBlock*, CodeCacheError> Publish(CodeCache& cache,
                                                        int number) {
  asmjit::CodeHolder holder;
  holder.init(asmjit::Environment::host());
  asmjit::x86::Assembler a(&holder);
  a.push(asmjit::x86::rbp);
  a.mov(asmjit::x86::rbp, asmjit::x86::rsp);
  a.mov(asmjit::x86::rax, asmjit::x86::rdi);
  a.mov(asmjit::x86::rdi, asmjit::x86::rsi);
  a.call(asmjit::x86::rax);
  a.mov(asmjit::x86::eax, number);
  a.pop(asmjit::x86::rbp);
  a.ret();
  return cache.Publish(holder);
}

void Nothing(void* /*unused*/) {}

int Call(const std::atomic<const CodeBlock*>& slot, Hook* hook = Nothing,
         void* argument = nullptr) {
  const Activation active(slot);
  return quasar::Invoke<Code>(*active.block(), hook, argument);
}

TEST(CodeCacheTest, SizesItselfByTheMemoryTheProcessMayUse) {
  constexpr std::uint64_t kGiB = std::uint64_t{1} << 30U;
  static_assert(CodeCache::CapacityFor(0) == std::size_t{4} << 20U);
  static_assert(CodeCache::CapacityFor(8 * kGiB) == std::size_t{16} << 20U);
  static_assert(CodeCache::CapacityFor(512 * kGiB) == std::size_t{256} << 20U);
}

TEST(CodeCacheTest, PublishedCodeRuns) {
  CodeCache cache(kCapacity);
  const std::atomic<const CodeBlock*> slot = Publish(cache, 7).value();
  EXPECT_EQ(Call(slot), 7);
  EXPECT_GT(cache.bytes_used(), 0U);
}

TEST(CodeCacheTest, FreesRetiredCodeAndStaysWithinCapacity) {
  CodeCache cache(1024);
  std::vector<const CodeBlock*> blocks;
  auto published = Publish(cache, 1);
  for (; published.has_value(); published = Publish(cache, 1)) {
    blocks.push_back(*published);
  }
  EXPECT_EQ(published.error(), CodeCacheError::kFull);
  EXPECT_LE(cache.bytes_used(), 1024U);
  ASSERT_FALSE(blocks.empty());
  for (const CodeBlock* block : blocks) {
    cache.Retire(block);
  }
  EXPECT_EQ(cache.Reclaim(), 0U);
  EXPECT_EQ(cache.bytes_used(), 0U);
  EXPECT_TRUE(Publish(cache, 2).has_value());
}

TEST(CodeCacheTest, KeepsCodeThatIsRetiredWhileItRuns) {
  CodeCache cache(kCapacity);
  std::atomic<const CodeBlock*> slot = Publish(cache, 1).value();
  struct Context {
    CodeCache& cache;
    std::atomic<const CodeBlock*>& slot;
  } context{cache, slot};
  const auto replace = [](void* argument) {
    auto& [owner, current] = *static_cast<Context*>(argument);
    owner.Retire(current.exchange(Publish(owner, 2).value()));
    EXPECT_EQ(owner.Reclaim(), 1U);
    EXPECT_EQ(Call(current), 2);  // Nested in the old code.
  };
  EXPECT_EQ(Call(slot, replace, &context), 1);
  EXPECT_EQ(cache.Reclaim(), 0U);
  EXPECT_EQ(Call(slot), 2);
}

TEST(CodeCacheTest, KeepsCodeThatAnotherThreadRuns) {
  CodeCache cache(kCapacity);
  const std::atomic<const CodeBlock*> slot = Publish(cache, 3).value();
  struct Gates {
    std::latch inside{1};
    std::latch leave{1};
  } gates;
  std::atomic<int> result{0};
  std::jthread runner([&] {
    result = Call(
        slot,
        [](void* argument) {
          auto& [inside, leave] = *static_cast<Gates*>(argument);
          inside.count_down();
          leave.wait();
        },
        &gates);
  });
  gates.inside.wait();
  cache.Retire(slot.load());
  EXPECT_EQ(cache.Reclaim(), 1U);
  gates.leave.count_down();
  runner.join();
  EXPECT_EQ(result, 3);
  EXPECT_EQ(cache.Reclaim(), 0U);
}

// Pipes order the two processes: the child must still run the code after the
// parent has retired it, and the other way round.
TEST(CodeCacheTest, ForkedProcessesLeaveEachOthersCodeAlone) {
  CodeCache cache(kCapacity);
  std::atomic<const CodeBlock*> slot = Publish(cache, 1).value();
  ASSERT_EQ(Call(slot), 1);  // Puts this thread on record before the fork.
  std::array<int, 2> to_child{};
  std::array<int, 2> to_parent{};
  ASSERT_EQ(pipe(to_child.data()), 0);
  ASSERT_EQ(pipe(to_parent.data()), 0);
  const auto replace = [&](int number) {
    cache.Retire(slot.load());
    slot = Publish(cache, number).value();
    return cache.Reclaim() == 0 && Call(slot) == number;
  };
  char byte = 0;

  const pid_t child = fork();
  ASSERT_NE(child, -1);
  if (child == 0) {
    // The parent goes first.
    bool ok = read(to_child[0], &byte, 1) == 1 && Call(slot) == 1;
    ok = replace(2) && ok;
    ok = write(to_parent[1], &byte, 1) == 1 && ok;
    _exit(ok ? 0 : 1);
  }
  const CodeBlock* const shared = slot.load();
  const std::atomic<const CodeBlock*> old{shared};
  EXPECT_EQ(Call(old), 1);
  // Publish the replacement, but keep `old` to run after the child is done.
  slot = Publish(cache, 3).value();
  EXPECT_EQ(write(to_child[1], &byte, 1), 1);
  EXPECT_EQ(read(to_parent[0], &byte, 1), 1);
  EXPECT_EQ(Call(old), 1);
  EXPECT_EQ(Call(slot), 3);
  cache.Retire(shared);
  EXPECT_EQ(cache.Reclaim(), 0U);
  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  for (const int fd : {to_child[0], to_child[1], to_parent[0], to_parent[1]}) {
    close(fd);
  }
}

}  // namespace
