#pragma once
#include <array>
#include <cmath>
#include <cstdint>

namespace ome::sim {
__extension__ using U128 = unsigned __int128;  // GCC and Clang; silences -Wpedantic.

// SplitMix64: used only to expand one 64-bit seed into generator state.
constexpr std::uint64_t splitmix64(std::uint64_t& state) {
  auto z = (state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}

// xoshiro256** with every distribution written out here. The <random>
// distributions are implementation-defined, so the same seed would produce
// different streams under libstdc++, libc++ and MSVC. The integer draws below
// are bit-exact everywhere. geometric() and exponential() call std::log,
// which glibc rounds correctly; another libm could differ in the last bit and,
// very rarely, change one draw.
class Random {
 public:
  explicit constexpr Random(std::uint64_t seed) {
    for (auto& s : state_) s = splitmix64(seed);
  }
  constexpr std::uint64_t next() {
    const auto result = rotl(state_[1] * 5, 7) * 9;
    const auto t = state_[1] << 17;
    state_[2] ^= state_[0];
    state_[3] ^= state_[1];
    state_[1] ^= state_[2];
    state_[0] ^= state_[3];
    state_[2] ^= t;
    state_[3] = rotl(state_[3], 45);
    return result;
  }
  // Uniform in [0, n), n > 0, without modulo bias (Lemire's multiply-shift
  // with rejection of the short final interval).
  constexpr std::uint64_t below(std::uint64_t n) {
    auto m = static_cast<U128>(next()) * n;
    auto low = static_cast<std::uint64_t>(m);
    if (low < n) {
      const auto threshold = (0 - n) % n;
      while (low < threshold) {
        m = static_cast<U128>(next()) * n;
        low = static_cast<std::uint64_t>(m);
      }
    }
    return static_cast<std::uint64_t>(m >> 64);
  }
  // True with probability per_million / 1,000,000.
  constexpr bool chance(std::uint32_t per_million) { return below(1'000'000) < per_million; }
  // Uniform in [0, 1) with 53 random bits.
  constexpr double unit() { return static_cast<double>(next() >> 11) * 0x1.0p-53; }
  // Failures before the first success, success probability p in (0, 1].
  // Mean (1 - p) / p. Inverse transform: floor(log(U) / log(1 - p)).
  std::uint64_t geometric(double p) {
    if (p >= 1.0) return 0;
    const double u = 1.0 - unit();  // (0, 1], so log(u) is finite.
    return static_cast<std::uint64_t>(std::floor(std::log(u) / std::log1p(-p)));
  }
  // Exponentially distributed with the given mean.
  double exponential(double mean) { return -mean * std::log(1.0 - unit()); }

 private:
  static constexpr std::uint64_t rotl(std::uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
  }
  std::array<std::uint64_t, 4> state_{};
};

}  // namespace ome::sim
