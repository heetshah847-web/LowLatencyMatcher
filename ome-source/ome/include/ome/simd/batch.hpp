#pragma once

#include <cstddef>
#include <cstdint>

#include "ome/contracts/types.hpp"

#if defined(__x86_64__) && defined(__GNUC__)
#include <immintrin.h>
#endif

// P23 SIMD lab: two batch operations with independent inputs.
//
//   validate_orders  checks price in [1, kMaxPrice] and qty in [1, max_qty]
//                    for each order of a structure-of-arrays batch, writes one
//                    0/1 byte per order and returns the number of valid orders
//   first_nonzero    returns the index of the first non-zero 64-bit word of
//                    a bitmap, or n if every word is zero (the scan behind
//                    "next non-empty price level")
//
// Each has a scalar version and, on x86-64, AVX2 and AVX-512 versions built
// with function target attributes. The whole program can therefore stay at
// the baseline ISA, and best_isa() picks the widest version this CPU
// supports at run time. Every version must give identical results; see
// tests/unit/simd_batch.cpp.
namespace ome::simd {

enum class Isa : std::uint8_t { Scalar, Avx2, Avx512 };

[[nodiscard]] constexpr const char* name(Isa isa) noexcept {
  switch (isa) {
    case Isa::Scalar:
      return "scalar";
    case Isa::Avx2:
      return "avx2";
    case Isa::Avx512:
      return "avx512";
  }
  return "?";
}

struct OrderLimits {
  Price max_price = kMaxPrice;
  Quantity max_qty = 1'000'000'000;
};

namespace scalar {
inline std::size_t validate_orders(const Price* price, const Quantity* qty, std::size_t n,
                                   std::uint8_t* ok, OrderLimits limits = {}) noexcept {
  std::size_t valid = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const bool good = price[i] >= 1 && price[i] <= limits.max_price && qty[i] >= 1 &&
                      qty[i] <= limits.max_qty;
    ok[i] = good;
    valid += good;
  }
  return valid;
}

inline std::size_t first_nonzero(const std::uint64_t* words, std::size_t n) noexcept {
  for (std::size_t i = 0; i < n; ++i)
    if (words[i]) return i;
  return n;
}
}  // namespace scalar


// True if this CPU and build can run `isa`. Scalar is always available.
[[nodiscard]] inline bool supported(Isa isa) noexcept {
  switch (isa) {
    case Isa::Scalar:
      return true;
#ifdef OME_SIMD_X86
    case Isa::Avx2:
      return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi2") &&
             __builtin_cpu_supports("popcnt");
    case Isa::Avx512:
      return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
             __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("popcnt");
#else
    case Isa::Avx2:
    case Isa::Avx512:
      return false;
#endif
  }
  return false;
}

// The widest supported ISA, capped by `cap` (for example from OME_SIMD).
[[nodiscard]] inline Isa best_isa(Isa cap = Isa::Avx512) noexcept {
  for (Isa isa : {Isa::Avx512, Isa::Avx2})
    if (isa <= cap && supported(isa)) return isa;
  return Isa::Scalar;
}

// Run-time dispatch. Asking for an unsupported ISA falls back to scalar
// instead of executing illegal instructions.
inline std::size_t validate_orders(Isa isa, const Price* price, const Quantity* qty,
                                   std::size_t n, std::uint8_t* ok,
                                   OrderLimits limits = {}) noexcept {
#ifdef OME_SIMD_X86
  if (isa == Isa::Avx512 && supported(isa))
    return avx512::validate_orders(price, qty, n, ok, limits);
  if (isa == Isa::Avx2 && supported(isa)) return avx2::validate_orders(price, qty, n, ok, limits);
#else
  (void)isa;
#endif
  return scalar::validate_orders(price, qty, n, ok, limits);
}

inline std::size_t first_nonzero(Isa isa, const std::uint64_t* words, std::size_t n) noexcept {
#ifdef OME_SIMD_X86
  if (isa == Isa::Avx512 && supported(isa)) return avx512::first_nonzero(words, n);
  if (isa == Isa::Avx2 && supported(isa)) return avx2::first_nonzero(words, n);
#else
  (void)isa;
#endif
  return scalar::first_nonzero(words, n);
}

}  // namespace ome::simd
