#include "hardware.h"

#include <asmjit/core.h>
#include <cpuid.h>
#include <sched.h>
#include <unistd.h>
#include <x86intrin.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace quasar {
namespace {

namespace fs = std::filesystem;

// The files read here are one short line each. Empty if `path` cannot be read.
std::string ReadLine(const std::string& path) {
  std::ifstream file(path);
  std::string line;
  std::getline(file, line);
  return line;
}

// The number at the start of `text`, with the K, M or G that sysfs appends to
// sizes. Zero if there is none.
std::uint64_t ParseNumber(std::string_view text) {
  std::uint64_t value = 0;
  const char* const begin = text.data();
  const char* const end = begin + text.size();
  const auto [rest, error] = std::from_chars(begin, end, value);
  if (error != std::errc{}) {
    return 0;
  }
  if (rest != end) {
    switch (*rest) {
      case 'K':
        return value << 10U;
      case 'M':
        return value << 20U;
      case 'G':
        return value << 30U;
      default:
        break;
    }
  }
  return value;
}

// Calls `visit` with the path of every entry of `directory` whose name starts
// with `prefix`.
template <typename Visit>
void ForEachEntry(const std::string& directory, std::string_view prefix,
                  Visit visit) {
  std::error_code error;
  for (fs::directory_iterator entry(directory, error);
       !error && entry != fs::directory_iterator(); entry.increment(error)) {
    if (entry->path().filename().string().starts_with(prefix)) {
      visit(entry->path().string());
    }
  }
}

// The first CPU of a list such as "0-7,16" that is in `allowed`, or -1.
int FirstAllowed(std::string_view list, const cpu_set_t& allowed) {
  const char* at = list.data();
  const char* const end = list.data() + list.size();
  while (at != end) {
    int first = 0;
    auto [rest, error] = std::from_chars(at, end, first);
    if (error != std::errc{}) {
      break;
    }
    int last = first;
    if (rest != end && *rest == '-') {
      rest = std::from_chars(rest + 1, end, last).ptr;
    }
    for (int cpu = first; cpu <= last && cpu < CPU_SETSIZE; ++cpu) {
      if (CPU_ISSET(static_cast<std::size_t>(cpu), &allowed)) {
        return cpu;
      }
    }
    at = rest != end && *rest == ',' ? rest + 1 : end;
  }
  return -1;
}

void KeepSmaller(Cache& kept, const Cache& found) {
  if (found.size != 0 && (kept.size == 0 || found.size < kept.size)) {
    kept = found;
  }
}

void ReadCaches(const std::string& cpu_directory, Hardware& hardware) {
  // index0, index1, ... one for each cache of the CPU.
  for (int index = 0;; ++index) {
    const std::string directory =
        cpu_directory + "/cache/index" + std::to_string(index);
    const std::string level = ReadLine(directory + "/level");
    if (level.empty()) {
      return;
    }
    const Cache cache{.size = ParseNumber(ReadLine(directory + "/size")),
                      .line = static_cast<std::uint32_t>(ParseNumber(
                          ReadLine(directory + "/coherency_line_size")))};
    if (level == "1") {
      const bool code = ReadLine(directory + "/type") == "Instruction";
      KeepSmaller(code ? hardware.l1i : hardware.l1d, cache);
    } else if (level == "2") {
      KeepSmaller(hardware.l2, cache);
    } else if (level == "3") {
      KeepSmaller(hardware.l3, cache);
    }
  }
}

// What the C library knows from CPUID, for where sysfs does not describe the
// caches.
void AskLibraryForCaches(Hardware& hardware) {
  struct Query {
    Cache Hardware::* cache;
    int size;
    int line;
  };
  constexpr std::array<Query, 4> kQueries = {{
      {&Hardware::l1d, _SC_LEVEL1_DCACHE_SIZE, _SC_LEVEL1_DCACHE_LINESIZE},
      {&Hardware::l1i, _SC_LEVEL1_ICACHE_SIZE, _SC_LEVEL1_ICACHE_LINESIZE},
      {&Hardware::l2, _SC_LEVEL2_CACHE_SIZE, _SC_LEVEL2_CACHE_LINESIZE},
      {&Hardware::l3, _SC_LEVEL3_CACHE_SIZE, _SC_LEVEL3_CACHE_LINESIZE},
  }};
  for (const Query& query : kQueries) {
    Cache& cache = hardware.*query.cache;
    if (cache.size == 0) {
      cache.size = static_cast<std::size_t>(std::max(sysconf(query.size), 0L));
      cache.line =
          static_cast<std::uint32_t>(std::max(sysconf(query.line), 0L));
    }
  }
}

// Measured against the monotonic clock: the time stamp counter ticks at the
// CPU's nominal rate.
std::uint32_t MeasureTimeStampMhz() {
  using Clock = std::chrono::steady_clock;
  const Clock::time_point start = Clock::now();
  const std::uint64_t first = __rdtsc();
  Clock::time_point now = start;
  while (now - start < std::chrono::milliseconds(1)) {
    now = Clock::now();
  }
  const std::uint64_t ticks = __rdtsc() - first;
  const auto microseconds =
      std::chrono::duration_cast<std::chrono::microseconds>(now - start);
  return static_cast<std::uint32_t>(
      ticks / static_cast<std::uint64_t>(microseconds.count()));
}

std::uint32_t ClockMhz(const std::string& cpu_directory) {
  const std::uint64_t khz =
      ParseNumber(ReadLine(cpu_directory + "/cpufreq/cpuinfo_max_freq"));
  if (khz != 0) {
    return static_cast<std::uint32_t>(khz / 1000);
  }
  // CPUID leaf 0x16: the base and the maximum clock in MHz, where the CPU and
  // any hypervisor fill them in.
  unsigned base = 0;
  unsigned maximum = 0;
  unsigned ignored = 0;
  if (__get_cpuid(0x16, &base, &maximum, &ignored, &ignored) != 0) {
    if ((maximum & 0xFFFFU) != 0) {
      return maximum & 0xFFFFU;
    }
    if ((base & 0xFFFFU) != 0) {
      return base & 0xFFFFU;
    }
  }
  return MeasureTimeStampMhz();
}

// Whether the kernel saves APX's extra registers, which AsmJit does not check.
__attribute__((target("xsave"))) bool KernelSavesApx() {
  unsigned eax = 0;
  unsigned ebx = 0;
  unsigned ecx = 0;
  unsigned edx = 0;
  constexpr unsigned kOsxsave = 1U << 27U;
  if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0 || (ecx & kOsxsave) == 0) {
    return false;
  }
  return (_xgetbv(0) & (std::uint64_t{1} << 19U)) != 0;
}

void DetectCpu(Hardware& hardware) {
  const asmjit::CpuInfo& info = asmjit::CpuInfo::host();
  hardware.cpu = info.brand();
  // AsmJit reports the vector extensions only if the kernel saves their state.
  const auto& features = info.features().x86();
  hardware.avx = features.has_avx();
  hardware.avx2 = features.has_avx2();
  hardware.avx512 = features.has_avx512_f() && features.has_avx512_bw() &&
                    features.has_avx512_cd() && features.has_avx512_dq() &&
                    features.has_avx512_vl();
  hardware.apx = features.has_apx_f() && KernelSavesApx();
  hardware.general_registers = hardware.apx ? 32 : 16;
  hardware.vector_registers = hardware.avx512 ? 32 : 16;
  hardware.vector_bits = hardware.avx512 ? 512 : hardware.avx ? 256 : 128;
}

// The tightest limits of the process's cgroup and the ones above it. Only
// cgroup v2 is looked at, the one current distributions use.
void ApplyCgroupLimits(const std::string& root, Hardware& hardware) {
  const std::string mount = root + "/sys/fs/cgroup";
  std::ifstream membership(root + "/proc/self/cgroup");
  std::string line;
  std::string group;
  while (std::getline(membership, line)) {
    if (line.starts_with("0::")) {
      group = line.substr(3);
    }
  }
  while (group.ends_with('/')) {
    group.pop_back();
  }
  while (true) {
    const std::string directory = mount + group;
    // "max" parses as zero: no limit at this level.
    const std::uint64_t bytes =
        ParseNumber(ReadLine(directory + "/memory.max"));
    if (bytes != 0) {
      hardware.memory_limit = std::min(hardware.memory_limit, bytes);
    }
    // "<quota> <period>" in microseconds: how many CPUs' worth of time.
    const std::string cpu = ReadLine(directory + "/cpu.max");
    const std::uint64_t quota = ParseNumber(cpu);
    const std::size_t space = cpu.find(' ');
    const std::uint64_t period =
        space == std::string::npos
            ? 0
            : ParseNumber(std::string_view(cpu).substr(space + 1));
    if (quota != 0 && period != 0) {
      const std::uint64_t whole = (quota + period - 1) / period;
      hardware.cpus =
          static_cast<unsigned>(std::min<std::uint64_t>(hardware.cpus, whole));
    }
    const std::size_t slash = group.rfind('/');
    if (slash == std::string::npos) {
      return;
    }
    group.resize(slash);
  }
}

// The kind of memory and its speed as udev read them from the firmware's
// tables (SMBIOS) when it ran as root.
void ReadUdevMemory(const std::string& root, Hardware& hardware) {
  std::ifstream database(root + "/run/udev/data/+dmi:id");
  std::string line;
  while (std::getline(database, line)) {
    // E:MEMORY_DEVICE_<slot>_<property>=<value>
    if (!line.starts_with("E:MEMORY_DEVICE_")) {
      continue;
    }
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    const std::string_view key = std::string_view(line).substr(0, equals);
    const std::string_view value = std::string_view(line).substr(equals + 1);
    if (key.ends_with("_TYPE") && value != "Unknown" &&
        hardware.memory_type.empty()) {
      hardware.memory_type = value;
    } else if (key.ends_with("_CONFIGURED_SPEED_MTS")) {
      hardware.memory_mts = std::max(
          hardware.memory_mts, static_cast<std::uint32_t>(ParseNumber(value)));
    }
  }
}

// The error detection driver, which machines with ECC memory load, names each
// DIMM's type, as in "Registered-DDR5".
void ReadEdacMemory(const std::string& root, Hardware& hardware) {
  ForEachEntry(
      root + "/sys/devices/system/edac/mc", "mc",
      [&](const std::string& controller) {
        ForEachEntry(controller, "dimm", [&](const std::string& dimm) {
          const std::string type = ReadLine(dimm + "/dimm_mem_type");
          std::size_t at = type.find("DDR");
          if (at == std::string::npos || !hardware.memory_type.empty()) {
            return;
          }
          at = at >= 2 && type.compare(at - 2, 2, "LP") == 0 ? at - 2 : at;
          const std::size_t end = type.find('-', at);
          hardware.memory_type = type.substr(at, end - at);
        });
      });
}

void DetectMemory(const std::string& root, Hardware& hardware) {
  std::ifstream meminfo(root + "/proc/meminfo");
  std::string line;
  while (std::getline(meminfo, line)) {
    // "MemTotal:       16318480 kB"
    constexpr std::string_view kTotal = "MemTotal:";
    if (line.starts_with(kTotal)) {
      const std::size_t digit = line.find_first_not_of(' ', kTotal.size());
      if (digit != std::string::npos) {
        hardware.memory = ParseNumber(std::string_view(line).substr(digit))
                          << 10U;
      }
    }
  }
  hardware.memory_limit = hardware.memory;
  ReadUdevMemory(root, hardware);
  if (hardware.memory_type.empty()) {
    ReadEdacMemory(root, hardware);
  }
}

}  // namespace

Hardware DetectHardware(const std::string& root) {
  Hardware hardware;
  DetectCpu(hardware);
  DetectMemory(root, hardware);

  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  // Fails on machines with more CPUs than a cpu_set_t holds.
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
    const auto online = sysconf(_SC_NPROCESSORS_ONLN);
    for (int cpu = 0; cpu < CPU_SETSIZE && cpu < online; ++cpu) {
      CPU_SET(static_cast<std::size_t>(cpu), &allowed);
    }
  }
  hardware.cpus = static_cast<unsigned>(std::max(CPU_COUNT(&allowed), 1));
  ApplyCgroupLimits(root, hardware);

  // Intel's hybrid CPUs list each kind of core: look at one of each. Elsewhere
  // one CPU is as good as another.
  const std::string cpus = root + "/sys/devices/system/cpu/cpu";
  int first = -1;
  for (const char* kind :
       {"/sys/devices/cpu_core/cpus", "/sys/devices/cpu_atom/cpus"}) {
    const int cpu = FirstAllowed(ReadLine(root + kind), allowed);
    if (cpu >= 0) {
      ReadCaches(cpus + std::to_string(cpu), hardware);
      first = first < 0 ? cpu : first;
    }
  }
  if (first < 0) {
    for (int cpu = 0; cpu < CPU_SETSIZE && first < 0; ++cpu) {
      if (CPU_ISSET(static_cast<std::size_t>(cpu), &allowed)) {
        first = cpu;
      }
    }
    ReadCaches(cpus + std::to_string(std::max(first, 0)), hardware);
  }
  AskLibraryForCaches(hardware);
  hardware.mhz = ClockMhz(cpus + std::to_string(std::max(first, 0)));
  return hardware;
}

const Hardware& Machine() {
  // Never destroyed: threads may still be running at exit.
  static const auto* const machine = new Hardware(DetectHardware());
  return *machine;
}

}  // namespace quasar
