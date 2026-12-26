#include "code_cache.h"

#include <linux/membarrier.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <mutex>
#include <utility>

namespace quasar {
namespace {

// One lock for every cache and for the list of threads: the fork handlers then
// have a single thing to hold.
constinit std::mutex lock;
constinit ThreadActivations* threads = nullptr;  // Guarded by `lock`.
constinit std::uint64_t forks = 0;               // Guarded by `lock`.
thread_local ThreadActivations* registered = nullptr;

// Holding the lock across fork() keeps the child from inheriting it, or an
// allocator, in the middle of an update.
void BeforeFork() { lock.lock(); }

void AfterForkInParent() {
  ++forks;
  lock.unlock();
}

// The child has only the thread that forked.
void AfterForkInChild() {
  ++forks;
  threads = registered;
  if (registered != nullptr) {
    registered->previous = nullptr;
    registered->next = nullptr;
  }
  lock.unlock();
}

void HandleForks() {
  [[maybe_unused]] static const int installed =
      pthread_atfork(BeforeFork, AfterForkInParent, AfterForkInChild);
}

bool Membarrier(int command) {
  return syscall(SYS_membarrier, command, 0U, 0) == 0;
}

}  // namespace

ThreadActivations::ThreadActivations() {
  HandleForks();
  const std::scoped_lock guard(lock);
  next = threads;
  if (threads != nullptr) {
    threads->previous = this;
  }
  threads = this;
  registered = this;
}

ThreadActivations::~ThreadActivations() {
  const std::scoped_lock guard(lock);
  (previous != nullptr ? previous->next : threads) = next;
  if (next != nullptr) {
    next->previous = previous;
  }
  registered = nullptr;
}

ThreadActivations& Activation::CurrentThread() {
  thread_local ThreadActivations thread;
  return thread;
}

CodeCache::CodeCache(std::size_t capacity) : capacity_(capacity) {
  HandleForks();
}

CodeCache::~CodeCache() = default;

asmjit::JitAllocator* CodeCache::Allocator() {
  if (allocators_.empty() || generation_ != forks) {
    // Registering is what allows the SYNC_CORE barrier later.
    if (!Membarrier(MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE)) {
      return nullptr;
    }
    asmjit::JitAllocator::CreateParams params{};
    // Filled memory is int3: running freed code traps at once.
    params.options = asmjit::JitAllocatorOptions::kUseDualMapping |
                     asmjit::JitAllocatorOptions::kFillUnusedMemory;
    allocators_.push_back(std::make_unique<asmjit::JitAllocator>(&params));
    generation_ = forks;
  }
  return allocators_.back().get();
}

std::expected<const CodeBlock*, CodeCacheError> CodeCache::Publish(
    asmjit::CodeHolder& code) {
  using asmjit::Error;
  if (code.flatten() != Error::kOk ||
      code.resolve_cross_section_fixups() != Error::kOk) {
    return std::unexpected(CodeCacheError::kFailed);
  }
  const std::size_t estimate = code.code_size();

  const std::scoped_lock guard(lock);
  asmjit::JitAllocator* allocator = Allocator();
  if (allocator == nullptr) {
    return std::unexpected(CodeCacheError::kUnsupported);
  }
  if (estimate > capacity_ - bytes_used_) {
    return std::unexpected(CodeCacheError::kFull);
  }
  asmjit::JitAllocator::Span span;
  if (allocator->alloc(asmjit::Out(span), estimate) != Error::kOk) {
    return std::unexpected(CodeCacheError::kFailed);
  }
  // The allocator rounds sizes up.
  const bool fits = span.size() <= capacity_ - bytes_used_;
  const bool written =
      fits &&
      code.relocate_to_base(reinterpret_cast<std::uintptr_t>(span.rx())) ==
          Error::kOk &&
      allocator->write(span,
                       [&](asmjit::JitAllocator::Span& out) noexcept {
                         return code.copy_flattened_data(out.rw(), out.size());
                       }) == Error::kOk &&
      // x86 asks a core to serialize before it runs code another core wrote.
      Membarrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE);
  if (!written) {
    allocator->release(span.rx());
    return std::unexpected(fits ? CodeCacheError::kFailed
                                : CodeCacheError::kFull);
  }
  bytes_used_ += span.size();
  blocks_.push_back(
      std::make_unique<CodeBlock>(span.rx(), span.size(), generation_));
  return blocks_.back().get();
}

void CodeCache::Retire(const CodeBlock* block) {
  const std::scoped_lock guard(lock);
  // The caller only has a const view; the cache owns the record.
  const_cast<CodeBlock*>(block)->retired = true;
}

std::size_t CodeCache::Reclaim() {
  const std::scoped_lock guard(lock);
  std::vector<const CodeBlock*> running;
  for (const ThreadActivations* thread = threads; thread != nullptr;
       thread = thread->next) {
    for (const Activation* active = thread->top; active != nullptr;
         active = active->previous()) {
      running.push_back(active->block());
    }
  }
  std::ranges::sort(running);

  std::size_t remaining = 0;
  std::erase_if(blocks_, [&](const std::unique_ptr<CodeBlock>& block) {
    if (!block->retired) {
      return false;
    }
    if (std::ranges::binary_search(running, block.get())) {
      ++remaining;
      return false;
    }
    // Memory from before a fork stays as it is: the other process may be
    // running it. Its bytes keep counting against the capacity.
    if (block->generation == forks) {
      allocators_.back()->release(const_cast<void*>(block->entry));
      bytes_used_ -= block->size;
    }
    return true;
  });
  return remaining;
}

std::size_t CodeCache::bytes_used() const {
  const std::scoped_lock guard(lock);
  return bytes_used_;
}

}  // namespace quasar
