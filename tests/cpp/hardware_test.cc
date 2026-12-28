#include "hardware.h"

#include <gtest/gtest.h>
#include <sched.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace quasar {
namespace {

namespace fs = std::filesystem;

std::vector<int> AllowedCpus() {
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  sched_getaffinity(0, sizeof(allowed), &allowed);
  std::vector<int> cpus;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(static_cast<std::size_t>(cpu), &allowed)) {
      cpus.push_back(cpu);
    }
  }
  return cpus;
}

// A file system of the test's own, standing in for "/".
class HardwareTest : public ::testing::Test {
 protected:
  void SetUp() override {
    root_ = ::testing::TempDir() + "quasar_hardware_" +
            std::to_string(getpid()) + "_" +
            ::testing::UnitTest::GetInstance()->current_test_info()->name();
    fs::remove_all(root_);
  }
  void TearDown() override { fs::remove_all(root_); }

  void Put(const std::string& path, std::string_view content) const {
    const fs::path file = root_ + path;
    fs::create_directories(file.parent_path());
    std::ofstream(file) << content;
  }

  // Describes a cache of `cpu` the way sysfs does.
  void PutCache(int cpu, int index, std::string_view level,
                std::string_view type, std::string_view size) const {
    const std::string directory = "/sys/devices/system/cpu/cpu" +
                                  std::to_string(cpu) + "/cache/index" +
                                  std::to_string(index);
    Put(directory + "/level", level);
    Put(directory + "/type", type);
    Put(directory + "/size", size);
    Put(directory + "/coherency_line_size", "64");
  }

  std::string root_;
};

TEST_F(HardwareTest, ReadsTheCaches) {
  const int cpu = AllowedCpus().front();
  PutCache(cpu, 0, "1", "Data", "48K");
  PutCache(cpu, 1, "1", "Instruction", "32K");
  PutCache(cpu, 2, "2", "Unified", "2048K");
  PutCache(cpu, 3, "3", "Unified", "30M");

  const Hardware hardware = DetectHardware(root_);

  EXPECT_EQ(hardware.l1d.size, 48U << 10U);
  EXPECT_EQ(hardware.l1i.size, 32U << 10U);
  EXPECT_EQ(hardware.l2.size, 2U << 20U);
  EXPECT_EQ(hardware.l3.size, 30U << 20U);
  EXPECT_EQ(hardware.l1d.line, 64U);
}

TEST_F(HardwareTest, KeepsTheSmallestCachesOfAHybridCpu) {
  const std::vector<int> cpus = AllowedCpus();
  if (cpus.size() < 2) {
    GTEST_SKIP() << "needs two CPUs";
  }
  Put("/sys/devices/cpu_core/cpus", std::to_string(cpus[0]));
  Put("/sys/devices/cpu_atom/cpus", std::to_string(cpus[1]));
  PutCache(cpus[0], 0, "1", "Data", "48K");
  PutCache(cpus[0], 1, "2", "Unified", "1280K");
  PutCache(cpus[1], 0, "1", "Data", "32K");
  PutCache(cpus[1], 1, "2", "Unified", "4096K");

  const Hardware hardware = DetectHardware(root_);

  EXPECT_EQ(hardware.l1d.size, 32U << 10U);
  EXPECT_EQ(hardware.l2.size, 1280U << 10U);
}

TEST_F(HardwareTest, AppliesTheLimitsOfTheCgroupAndItsParents) {
  Put("/proc/meminfo", "MemTotal:       16318480 kB\nMemFree: 1 kB\n");
  Put("/proc/self/cgroup", "0::/a/b\n");
  Put("/sys/fs/cgroup/a/b/memory.max", "max");
  Put("/sys/fs/cgroup/a/memory.max", "1073741824");
  Put("/sys/fs/cgroup/a/b/cpu.max", "max 100000");
  Put("/sys/fs/cgroup/cpu.max", "50000 100000");

  const Hardware hardware = DetectHardware(root_);

  EXPECT_EQ(hardware.memory, 16318480ULL << 10U);
  EXPECT_EQ(hardware.memory_limit, 1ULL << 30U);
  EXPECT_EQ(hardware.cpus, 1U);
}

TEST_F(HardwareTest, TakesTheClockAndTheMemoryFromWhatTheSystemPublishes) {
  Put("/sys/devices/system/cpu/cpu" + std::to_string(AllowedCpus().front()) +
          "/cpufreq/cpuinfo_max_freq",
      "4800000");
  Put("/run/udev/data/+dmi:id",
      "E:MEMORY_ARRAY_NUM_DEVICES=2\n"
      "E:MEMORY_DEVICE_0_PRESENT=0\n"
      "E:MEMORY_DEVICE_1_TYPE=DDR5\n"
      "E:MEMORY_DEVICE_1_TYPE_DETAIL=Synchronous\n"
      "E:MEMORY_DEVICE_1_SPEED_MTS=6400\n"
      "E:MEMORY_DEVICE_1_CONFIGURED_SPEED_MTS=5600\n");

  const Hardware hardware = DetectHardware(root_);

  EXPECT_EQ(hardware.mhz, 4800U);
  EXPECT_EQ(hardware.memory_type, "DDR5");
  EXPECT_EQ(hardware.memory_mts, 5600U);
}

TEST_F(HardwareTest, TakesTheMemoryTypeFromTheErrorDetectionDriver) {
  Put("/sys/devices/system/edac/mc/mc0/dimm0/dimm_mem_type",
      "Load-Reduced-DDR4-SDRAM");

  EXPECT_EQ(DetectHardware(root_).memory_type, "DDR4");
}

TEST_F(HardwareTest, SaysNothingAboutMemoryTheSystemDoesNotDescribe) {
  const Hardware hardware = DetectHardware(root_);

  EXPECT_EQ(hardware.memory, 0U);
  EXPECT_EQ(hardware.memory_type, "");
  EXPECT_EQ(hardware.memory_mts, 0U);
}

TEST(MachineTest, DescribesThisOne) {
  const Hardware& machine = Machine();

  EXPECT_EQ(&machine, &Machine());
  EXPECT_FALSE(machine.cpu.empty());
  EXPECT_GE(machine.cpus, 1U);
  EXPECT_LE(machine.cpus, AllowedCpus().size());
  EXPECT_GT(machine.mhz, 100U);
  EXPECT_LT(machine.mhz, 10000U);
  EXPECT_GT(machine.l1d.size, 0U);
  EXPECT_GE(machine.l2.size, machine.l1d.size);
  EXPECT_EQ(machine.l1d.line, 64U);
  EXPECT_GT(machine.memory, 0U);
  EXPECT_LE(machine.memory_limit, machine.memory);
  // Each level builds on the one below it.
  EXPECT_TRUE(!machine.avx512 || machine.avx2);
  EXPECT_TRUE(!machine.avx2 || machine.avx);
  EXPECT_EQ(machine.vector_bits, machine.avx512 ? 512U
                                 : machine.avx  ? 256U
                                                : 128U);
}

}  // namespace
}  // namespace quasar
