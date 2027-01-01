// Hotness counters: which call or loop has run often enough to compile?
//
// A fixed table of atomic counters indexed by a hash of the site, in the manner
// of LuaJIT's hot counts: no allocation, no per-object storage, no lock. Sites
// that share a slot heat it together, so one of them may be reported early.
// That costs a compilation sooner than needed, never correctness.
//
// The counters are shared between threads although compiled hot paths must not
// write shared memory: a site is only counted until it is hot, after which its
// monitoring event is disabled, so the writes per site are bounded. Keeping
// the counts per thread would instead never heat a site that many short-lived
// threads each run a few times.

#ifndef QUASAR_SRC_HOT_COUNTERS_H_
#define QUASAR_SRC_HOT_COUNTERS_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "hash.h"

namespace quasar {

class HotCounters {
 public:
  static constexpr unsigned kSlotBits = 12;

  // Forgets all counts. `threshold` must be at least 1.
  void Reset(std::uint32_t threshold) {
    threshold_.store(threshold, std::memory_order_relaxed);
    for (auto& count : counts_) {
      count.store(0, std::memory_order_relaxed);
    }
  }

  // Counts one execution of `site`. Returns true when that makes it hot, to one
  // caller only, and starts the slot over.
  bool Tick(std::uintptr_t site) {
    const std::uint32_t threshold = threshold_.load(std::memory_order_relaxed);
    auto& count = counts_[Slot(site)];
    // Relaxed is enough: nothing else is published through these counters.
    if (count.fetch_add(1, std::memory_order_relaxed) + 1 < threshold) {
      return false;
    }
    // Several threads can get here at once. Only the one that takes the full
    // count away reports the site.
    return count.exchange(0, std::memory_order_relaxed) >= threshold;
  }

 private:
  static constexpr std::size_t Slot(std::uintptr_t site) {
    return FibonacciHash(site, kSlotBits);
  }

  // Every Tick() reads the threshold: the counts start a cache line further, so
  // that no thread's counting takes that line away from the others.
  std::atomic<std::uint32_t> threshold_{1};
  alignas(64) std::array<std::atomic<std::uint32_t>,
                         std::size_t{1U} << kSlotBits> counts_{};
};

}  // namespace quasar

#endif  // QUASAR_SRC_HOT_COUNTERS_H_
