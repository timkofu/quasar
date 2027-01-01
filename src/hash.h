// Fibonacci hashing, for tables keyed by addresses.
#ifndef QUASAR_SRC_HASH_H_
#define QUASAR_SRC_HASH_H_

#include <cstddef>
#include <cstdint>

namespace quasar {

// The top `bits` bits (1 to 64) of `key` times 2^64 over the golden ratio. They
// mix all the bits of the key; addresses differ mostly in their middle ones.
constexpr std::size_t FibonacciHash(std::uint64_t key, unsigned bits) {
  // Multiplied in 128 bits and truncated on purpose, so that the integer
  // sanitizer does not read the wrap-around as a mistake.
  const auto product = static_cast<std::uint64_t>(
      static_cast<unsigned __int128>(key) * 0x9E3779B97F4A7C15U);
  return product >> (64U - bits);
}

}  // namespace quasar

#endif  // QUASAR_SRC_HASH_H_
