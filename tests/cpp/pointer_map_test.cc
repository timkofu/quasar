#include "pointer_map.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace quasar {
namespace {

using Map = PointerMap<int>;

// As a writer would: grows first when the map says so. The old tables go to
// `outgrown`, so that readers still in them stay safe until the test ends.
void Add(Map& map, const void* key, int* value,
         std::vector<std::unique_ptr<Map::Table>>& outgrown) {
  if (map.Full()) {
    auto old = map.Grow();
    if (!old.has_value()) {
      FAIL() << "no memory for a table";
    }
    outgrown.push_back(std::move(*old));
  }
  map.Insert(key, value);
}

TEST(PointerMap, FindsWhatWasPutInAndNotWhatWasTakenOut) {
  Map map;
  std::vector<std::unique_ptr<Map::Table>> outgrown;
  int key = 0;
  int other = 0;
  int one = 1;
  int two = 2;
  EXPECT_EQ(map.Find(&key), nullptr);
  EXPECT_EQ(map.Remove(&key), nullptr);
  Add(map, &key, &one, outgrown);
  EXPECT_EQ(map.Find(&key), &one);
  EXPECT_EQ(map.Find(&other), nullptr);
  EXPECT_EQ(map.Remove(&key), &one);
  EXPECT_EQ(map.Find(&key), nullptr);
  EXPECT_EQ(map.Remove(&key), nullptr);
  // The same address again, as a new object that the allocator put there.
  Add(map, &key, &two, outgrown);
  EXPECT_EQ(map.Find(&key), &two);
}

TEST(PointerMap, KeepsEveryEntryAsItGrows) {
  Map map;
  std::vector<std::unique_ptr<Map::Table>> outgrown;
  std::vector<int> keys(10'000);
  for (int& key : keys) {
    Add(map, &key, &key, outgrown);
  }
  for (int& key : keys) {
    ASSERT_EQ(map.Find(&key), &key);
  }
  EXPECT_GE(map.capacity(), 2 * keys.size());
}

// Keys come and go, few at a time: the table must not grow with their number.
TEST(PointerMap, StaysSmallWhenKeysComeAndGo) {
  Map map;
  std::vector<std::unique_ptr<Map::Table>> outgrown;
  std::vector<int> keys(10'000);
  constexpr std::size_t kLive = 8;
  for (std::size_t i = 0; i < keys.size(); ++i) {
    Add(map, &keys[i], &keys[i], outgrown);
    if (i >= kLive) {
      ASSERT_EQ(map.Remove(&keys[i - kLive]), &keys[i - kLive]);
    }
    outgrown.clear();  // no reader here
  }
  EXPECT_LE(map.capacity(), 64U);
}

// Readers look keys up while the writer adds, removes and grows. A reader may
// find a key or not, but never another key's value.
TEST(PointerMap, ReadersSeeOnlyAKeysOwnValue) {
  Map map;
  std::vector<std::unique_ptr<Map::Table>> outgrown;
  std::array<int, 512> keys{};
  std::atomic<bool> done{false};
  std::atomic<int> wrong{0};
  std::vector<std::thread> readers;
  readers.reserve(3);
  for (int r = 0; r < 3; ++r) {
    readers.emplace_back([&] {
      while (!done.load(std::memory_order_relaxed)) {
        for (int& key : keys) {
          const int* const found = map.Find(&key);
          if (found != nullptr && found != &key) {
            wrong.fetch_add(1);
          }
        }
      }
    });
  }
  for (int round = 0; round < 200; ++round) {
    for (std::size_t i = 0; i < keys.size(); ++i) {
      if ((i + static_cast<std::size_t>(round)) % 3 == 0) {
        map.Remove(&keys[i]);
      } else if (map.Find(&keys[i]) == nullptr) {
        Add(map, &keys[i], &keys[i], outgrown);
      }
    }
  }
  done = true;
  for (std::thread& reader : readers) {
    reader.join();
  }
  EXPECT_EQ(wrong.load(), 0);
}

}  // namespace
}  // namespace quasar
