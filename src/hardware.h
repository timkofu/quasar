// The machine Quasar runs on, looked at once at startup. Whatever the compiler
// or the runtime sizes or chooses by the hardware, it takes from here.
//
// Everything is read without privileges, from CPUID and from what Linux puts
// under /sys, /proc and /run. What a system does not tell stays zero or empty.
#ifndef QUASAR_SRC_HARDWARE_H_
#define QUASAR_SRC_HARDWARE_H_

#include <cstddef>
#include <cstdint>
#include <string>

namespace quasar {

// One level of cache. Where cores differ (performance and efficiency cores),
// this is the smallest, since code may run on any of them.
struct Cache {
  std::size_t size = 0;    // bytes
  std::uint32_t line = 0;  // bytes
};

struct Hardware {
  std::string cpu;        // the CPU's name for itself
  unsigned cpus = 1;      // logical CPUs this process can keep busy
  std::uint32_t mhz = 0;  // the fastest clock reported, else the nominal one
  // What the CPU has and the kernel saves on a context switch.
  unsigned general_registers = 16;
  unsigned vector_registers = 16;
  unsigned vector_bits = 128;
  bool avx = false;
  bool avx2 = false;
  bool avx512 = false;  // F, BW, CD, DQ and VL: every element size, every width
  bool apx = false;
  Cache l1d;
  Cache l1i;
  Cache l2;
  Cache l3;
  std::uint64_t memory = 0;        // bytes of RAM
  std::uint64_t memory_limit = 0;  // bytes of it that this process may use
  // The kind of RAM, such as "DDR5", and its speed in megatransfers a second.
  // Only root can read the firmware's tables, so these need udev or the
  // kernel's error detection driver to have published them.
  std::string memory_type;
  std::uint32_t memory_mts = 0;
};

// Looks at the machine. `root` stands in for "/" so that tests can give it a
// file system of their own; the CPU and its affinity are always the real ones.
Hardware DetectHardware(const std::string& root = "");

// This machine, detected on the first call.
const Hardware& Machine();

}  // namespace quasar

#endif  // QUASAR_SRC_HARDWARE_H_
