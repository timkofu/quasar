#include "hot_counters.h"

#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

namespace {

TEST(HotCountersTest, ReportsOnceEveryThresholdTicks) {
  quasar::HotCounters counters;
  counters.Reset(3);
  for (int round = 0; round < 2; ++round) {
    EXPECT_FALSE(counters.Tick(1));
    EXPECT_FALSE(counters.Tick(1));
    EXPECT_TRUE(counters.Tick(1));
  }
}

TEST(HotCountersTest, ResetForgetsCounts) {
  quasar::HotCounters counters;
  counters.Reset(2);
  EXPECT_FALSE(counters.Tick(1));
  counters.Reset(2);
  EXPECT_FALSE(counters.Tick(1));
}

TEST(HotCountersTest, RacingThreadsNeverReportTooOften) {
  constexpr int kThreads = 4;
  constexpr int kTicks = 10000;
  constexpr int kThreshold = 100;
  quasar::HotCounters counters;
  counters.Reset(kThreshold);
  std::atomic<int> reports{0};
  {
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i) {
      threads.emplace_back([&] {
        for (int tick = 0; tick < kTicks; ++tick) {
          reports += counters.Tick(1) ? 1 : 0;
        }
      });
    }
  }
  // Each report takes at least a threshold's worth of ticks with it.
  EXPECT_GE(reports.load(), 1);
  EXPECT_LE(reports.load(), kThreads * kTicks / kThreshold);
}

}  // namespace
