// The code cache: executable memory for compiled code, and when it may be
// freed.
//
// AsmJit's allocator provides the pages, mapped twice, so that no page is ever
// writable and executable at one address and none changes protection while
// threads run. Published code is immutable. Replacing it means publishing a new
// block, pointing the callers at it and retiring the old one.
//
// A retired block may still be running: a thread that called out of it has a
// return address into it. So every entry into compiled code goes through an
// Activation, a thread-local record with no shared write, and Reclaim() frees
// only the retired blocks that no thread has on record. Interpreter frames
// would not do for this: a frame can be gone while its native caller is still
// on the stack, and it does not say which version of the code it entered.
//
// fork() needs care, because the two mappings are shared with the child: code
// freed or written by one process would change under the other. From a fork on,
// parent and child leave every existing page untouched and allocate anew.

#ifndef QUASAR_SRC_CODE_CACHE_H_
#define QUASAR_SRC_CODE_CACHE_H_

#include <asmjit/core.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <vector>

namespace quasar {

// One published piece of machine code. Owned by its CodeCache.
struct CodeBlock {
  const void* entry;
  std::size_t size;          // Of the memory it takes, not of the code alone.
  std::uint64_t generation;  // The number of forks before it was published.
  bool retired = false;      // Guarded by the cache's lock.
};

enum class CodeCacheError : std::uint8_t {
  kUnsupported,  // The kernel cannot serialize the other threads' cores.
  kFull,         // The block would pass the capacity.
  kFailed,       // Mapping, relocating or writing the code failed.
};

// Thread-safe. All caches of a process share one lock, which is never held
// across anything that can block on the interpreter.
class CodeCache {
 public:
  // A capacity for a process that may use `memory` bytes: a 512th of it, so
  // that code is no burden on a small container and a large server is not
  // forever stopping the world to make room.
  static constexpr std::size_t CapacityFor(std::uint64_t memory) {
    return std::clamp<std::uint64_t>(memory / 512, std::uint64_t{4} << 20U,
                                     std::uint64_t{256} << 20U);
  }
  // `capacity` caps the bytes of code memory in use.
  explicit CodeCache(std::size_t capacity);
  // No block may be running or referred to.
  ~CodeCache();
  CodeCache(const CodeCache&) = delete;
  CodeCache& operator=(const CodeCache&) = delete;

  // Copies the code in `code` into executable memory and makes every thread of
  // the process able to run it. The result stays valid until it has been
  // retired and reclaimed.
  std::expected<const CodeBlock*, CodeCacheError> Publish(
      asmjit::CodeHolder& code);

  // Marks `block` as no longer wanted. Nothing may hand it to a new Activation
  // afterwards.
  void Retire(const CodeBlock* block);

  // Frees the retired blocks that are not running and returns how many retired
  // blocks remain.
  //
  // No other thread may be entering or leaving compiled code during the call.
  // In CPython that means stop-the-world.
  std::size_t Reclaim();

  std::size_t bytes_used() const;

 private:
  // Returns the allocator for this generation, or nullptr if the kernel lacks
  // what publishing needs. The lock must be held.
  asmjit::JitAllocator* Allocator();

  const std::size_t capacity_;
  std::size_t bytes_used_ = 0;
  std::uint64_t generation_ = 0;
  // The last one is in use. The others date from before a fork.
  std::vector<std::unique_ptr<asmjit::JitAllocator>> allocators_;
  std::vector<std::unique_ptr<CodeBlock>> blocks_;
};

class Activation;

// What one thread is running: its innermost Activation, in a list of all
// threads that have entered compiled code.
struct ThreadActivations {
  ThreadActivations();
  ~ThreadActivations();
  ThreadActivations(const ThreadActivations&) = delete;
  ThreadActivations& operator=(const ThreadActivations&) = delete;

  const Activation* top = nullptr;
  ThreadActivations* previous = nullptr;
  ThreadActivations* next = nullptr;
};

// Keeps the block read from `slot` alive for as long as this object lives. It
// lives on the native stack around the call into the code.
class Activation {
 public:
  // Reading the slot here, after the thread is known to the reclaimer, leaves
  // no moment in which the block is held but not on record.
  explicit Activation(const std::atomic<const CodeBlock*>& slot)
      : thread_(CurrentThread()),
        previous_(thread_.top),
        block_(slot.load(std::memory_order_acquire)) {
    thread_.top = this;
  }
  ~Activation() { thread_.top = previous_; }
  Activation(const Activation&) = delete;
  Activation& operator=(const Activation&) = delete;

  // Null if the slot was empty.
  const CodeBlock* block() const { return block_; }
  const Activation* previous() const { return previous_; }

 private:
  static ThreadActivations& CurrentThread();

  ThreadActivations& thread_;
  const Activation* const previous_;
  const CodeBlock* const block_;
};

// Calls the code of `block` as a function of type `Function`.
//
// UBSan's function check reads a signature in front of the callee, which
// generated code does not have.
template <typename Function, typename... Args>
__attribute__((no_sanitize("function"))) auto Invoke(const CodeBlock& block,
                                                     Args... args) {
  return reinterpret_cast<Function*>(const_cast<void*>(block.entry))(args...);
}

}  // namespace quasar

#endif  // QUASAR_SRC_CODE_CACHE_H_
