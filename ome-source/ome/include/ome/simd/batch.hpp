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

#if defined(__x86_64__) && defined(__GNUC__)
#define OME_SIMD_X86 1
namespace avx2 {
// 8 orders per step: two 4-lane price vectors and one 8-lane quantity vector.
// PDEP spreads the 8-bit result mask into eight 0/1 bytes.
__attribute__((target("avx2,bmi2,popcnt"))) inline std::size_t validate_orders(
    const Price* price, const Quantity* qty, std::size_t n, std::uint8_t* ok,
    OrderLimits limits = {}) noexcept {
  const __m256i zero = _mm256_setzero_si256();
  const __m256i max_price = _mm256_set1_epi64x(limits.max_price);
  const __m256i max_qty = _mm256_set1_epi32(static_cast<int>(limits.max_qty));
  std::size_t valid = 0, i = 0;
  for (; i + 8 <= n; i += 8) {
    const __m256i p0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(price + i));
    const __m256i p1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(price + i + 4));
    const __m256i q = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(qty + i));
    const __m256i g0 =
        _mm256_andnot_si256(_mm256_cmpgt_epi64(p0, max_price), _mm256_cmpgt_epi64(p0, zero));
    const __m256i g1 =
        _mm256_andnot_si256(_mm256_cmpgt_epi64(p1, max_price), _mm256_cmpgt_epi64(p1, zero));
    const __m256i gq = _mm256_andnot_si256(_mm256_cmpeq_epi32(q, zero),
                                           _mm256_cmpeq_epi32(_mm256_min_epu32(q, max_qty), q));
    const unsigned pm = static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(g0))) |
                        static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(g1))) << 4;
    const unsigned m = pm & static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(gq)));
    const std::uint64_t bytes = _pdep_u64(m, 0x0101010101010101ULL);
    __builtin_memcpy(ok + i, &bytes, sizeof bytes);
    valid += static_cast<std::size_t>(__builtin_popcount(m));
  }
  return valid + scalar::validate_orders(price + i, qty + i, n - i, ok + i, limits);
}

// 8 words (one cache line) per step.
__attribute__((target("avx2"))) inline std::size_t first_nonzero(const std::uint64_t* words,
                                                                 std::size_t n) noexcept {
  const __m256i zero = _mm256_setzero_si256();
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(words + i));
    const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(words + i + 4));
    const __m256i any = _mm256_or_si256(a, b);
    if (_mm256_testz_si256(any, any)) continue;
    const unsigned zeros =
        static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(a, zero)))) |
        static_cast<unsigned>(_mm256_movemask_pd(_mm256_castsi256_pd(_mm256_cmpeq_epi64(b, zero))))
            << 4;
    return i + static_cast<std::size_t>(__builtin_ctz(~zeros & 0xFFU));
  }
  return i + scalar::first_nonzero(words + i, n - i);
}
}  // namespace avx2

namespace avx512 {
// 16 orders per step; the 16-bit mask becomes bytes with one masked move.
__attribute__((target("avx512f,avx512bw,avx512vl,popcnt"))) inline std::size_t
validate_orders(const Price* price, const Quantity* qty, std::size_t n, std::uint8_t* ok,
                OrderLimits limits = {}) noexcept {
  const __m512i zero = _mm512_setzero_si512();
  const __m512i max_price = _mm512_set1_epi64(limits.max_price);
  const __m512i max_qty = _mm512_set1_epi32(static_cast<int>(limits.max_qty));
  const __m128i one = _mm_set1_epi8(1);
  std::size_t valid = 0, i = 0;
  for (; i + 16 <= n; i += 16) {
    const __m512i p0 = _mm512_loadu_si512(price + i);
    const __m512i p1 = _mm512_loadu_si512(price + i + 8);
    const __m512i q = _mm512_loadu_si512(qty + i);
    const unsigned g0 = static_cast<unsigned>(_mm512_cmpgt_epi64_mask(p0, zero) &
                                              ~_mm512_cmpgt_epi64_mask(p0, max_price));
    const unsigned g1 = static_cast<unsigned>(_mm512_cmpgt_epi64_mask(p1, zero) &
                                              ~_mm512_cmpgt_epi64_mask(p1, max_price));
    const unsigned gq = _mm512_cmpneq_epu32_mask(q, zero) & _mm512_cmple_epu32_mask(q, max_qty);
    const auto m = static_cast<__mmask16>(((g0 & 0xFFU) | (g1 & 0xFFU) << 8) & gq);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(ok + i), _mm_maskz_mov_epi8(m, one));
    valid += static_cast<std::size_t>(__builtin_popcount(m));
  }
  return valid + scalar::validate_orders(price + i, qty + i, n - i, ok + i, limits);
}

// 16 words (two cache lines) per step.
__attribute__((target("avx512f"))) inline std::size_t first_nonzero(const std::uint64_t* words,
                                                                   std::size_t n) noexcept {
  std::size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    const __m512i a = _mm512_loadu_si512(words + i);
    const __m512i b = _mm512_loadu_si512(words + i + 8);
    const unsigned m = static_cast<unsigned>(_mm512_test_epi64_mask(a, a)) |
                       static_cast<unsigned>(_mm512_test_epi64_mask(b, b)) << 8;
    if (m) return i + static_cast<std::size_t>(__builtin_ctz(m));
  }
  return i + scalar::first_nonzero(words + i, n - i);
}
}  // namespace avx512
#endif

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
