// A map from addresses to objects that is read without a lock, for a table
// looked up on every call and changed seldom. Find() is a few loads and writes
// nothing, so cores can share the table's cache lines without passing them to
// and fro.
#ifndef QUASAR_SRC_POINTER_MAP_H_
#define QUASAR_SRC_POINTER_MAP_H_

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>

#include "hash.h"

namespace quasar {

// Find() may run while another thread changes the map. The rest must take
// turns, which is the caller's to arrange. A key keeps its slot for as long as
// the table lives, so a reader can at worst find a key without its value.
template <typename T>
class PointerMap {
 public:
  struct Slot {
    std::atomic<const void*> key{nullptr};
    std::atomic<T*> value{nullptr};
  };
  struct Table {
    std::unique_ptr<Slot[]> slots;
    std::size_t mask;
    unsigned bits;  // of a slot index
  };

  PointerMap() = default;
  ~PointerMap() { delete table_.load(std::memory_order_relaxed); }
  PointerMap(const PointerMap&) = delete;
  PointerMap& operator=(const PointerMap&) = delete;

  // The value of `key`, or nullptr. `key` is not null.
  T* Find(const void* key) const {
    const Table* const table = table_.load(std::memory_order_acquire);
    if (table == nullptr) {
      return nullptr;
    }
    // There is always an empty slot, which ends the search.
    for (std::size_t i = Home(*table, key);; i = (i + 1) & table->mask) {
      const Slot& slot = table->slots[i];
      const void* const found = slot.key.load(std::memory_order_acquire);
      if (found == key) {
        return slot.value.load(std::memory_order_acquire);
      }
      if (found == nullptr) {
        return nullptr;
      }
    }
  }

  // True if Grow() must run before the next Insert().
  bool Full() const {
    const Table* const table = table_.load(std::memory_order_relaxed);
    return table == nullptr || (used_ + 1) * 2 > table->mask + 1;
  }

  // Gives `key`, which has no value, this one. The map must not be Full().
  void Insert(const void* key, T* value) {
    Table& table = *table_.load(std::memory_order_relaxed);
    for (std::size_t i = Home(table, key);; i = (i + 1) & table.mask) {
      Slot& slot = table.slots[i];
      const void* const found = slot.key.load(std::memory_order_relaxed);
      if (found == key) {  // removed earlier
        slot.value.store(value, std::memory_order_release);
        return;
      }
      if (found == nullptr) {
        // The value first: a reader that sees the key finds it.
        slot.value.store(value, std::memory_order_relaxed);
        slot.key.store(key, std::memory_order_release);
        ++used_;
        return;
      }
    }
  }

  // Takes the value of `key` out and returns it, or nullptr.
  T* Remove(const void* key) {
    Table* const table = table_.load(std::memory_order_relaxed);
    if (table == nullptr) {
      return nullptr;
    }
    for (std::size_t i = Home(*table, key);; i = (i + 1) & table->mask) {
      Slot& slot = table->slots[i];
      const void* const found = slot.key.load(std::memory_order_relaxed);
      if (found == key) {
        return slot.value.exchange(nullptr, std::memory_order_acq_rel);
      }
      if (found == nullptr) {
        return nullptr;
      }
    }
  }

  // Moves what the map holds to a table with room to spare, leaving removed
  // keys behind. Returns the old table, which may be empty of a first one: the
  // caller frees it when no reader can still be in it. Returns nullopt, with
  // the map unchanged, if there is no memory.
  std::optional<std::unique_ptr<Table>> Grow() {
    Table* const old = table_.load(std::memory_order_relaxed);
    const std::size_t old_size = old == nullptr ? 0 : old->mask + 1;
    std::size_t live = 0;
    for (std::size_t i = 0; i < old_size; ++i) {
      if (old->slots[i].value.load(std::memory_order_relaxed) != nullptr) {
        ++live;
      }
    }
    // A quarter full at most, so as many keys again fit before the next time.
    const std::size_t size =
        std::bit_ceil(std::max<std::size_t>(kSmallest, (live + 1) * 4));
    auto next = std::unique_ptr<Table>(new (std::nothrow) Table{
        .slots = std::unique_ptr<Slot[]>(new (std::nothrow) Slot[size]),
        .mask = size - 1,
        .bits = static_cast<unsigned>(std::countr_zero(size))});
    if (next == nullptr || next->slots == nullptr) {
      return std::nullopt;
    }
    used_ = 0;
    for (std::size_t i = 0; i < old_size; ++i) {
      T* const value = old->slots[i].value.load(std::memory_order_relaxed);
      if (value != nullptr) {
        Put(*next, old->slots[i].key.load(std::memory_order_relaxed), value);
        ++used_;
      }
    }
    table_.store(next.release(), std::memory_order_release);
    return std::unique_ptr<Table>(old);
  }

  // The number of slots, for tests.
  std::size_t capacity() const {
    const Table* const table = table_.load(std::memory_order_relaxed);
    return table == nullptr ? 0 : table->mask + 1;
  }

 private:
  static constexpr std::size_t kSmallest = 64;

  static std::size_t Home(const Table& table, const void* key) {
    return FibonacciHash(reinterpret_cast<std::uintptr_t>(key), table.bits);
  }

  // Into a table no reader sees yet.
  static void Put(Table& table, const void* key, T* value) {
    std::size_t i = Home(table, key);
    while (table.slots[i].key.load(std::memory_order_relaxed) != nullptr) {
      i = (i + 1) & table.mask;
    }
    table.slots[i].value.store(value, std::memory_order_relaxed);
    table.slots[i].key.store(key, std::memory_order_relaxed);
  }

  std::atomic<Table*> table_{nullptr};
  std::size_t used_ = 0;  // Slots with a key, removed ones included.
};

}  // namespace quasar

#endif  // QUASAR_SRC_POINTER_MAP_H_
