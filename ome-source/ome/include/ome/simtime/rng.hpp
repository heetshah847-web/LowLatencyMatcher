#pragma once
#include <cstdint>

// Seeded randomness for the latency simulator (P42).
//
// The standard <random> distributions are implementation-defined, so the same
// seed can give different numbers under libstdc++ and libc++. Every draw here
// is integer arithmetic on SplitMix64, so a seed reproduces bit for bit on any
// compiler and platform.
namespace ome::simtime {

// Simulated time in nanoseconds since the start of a run.
using Nanos = std::int64_t;

class Rng {
 public:
  explicit constexpr Rng(std::uint64_t seed) : state_(seed) {}

  constexpr std::uint64_t next() {
    std::uint64_t z = (state_ += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  // Uniform on [0, bound). Rejection sampling removes the modulo bias, so a
  // small bound is exactly uniform. Returns 0 for a bound of 0.
  constexpr std::uint64_t below(std::uint64_t bound) {
    if (bound == 0) return 0;
    const std::uint64_t limit = ~std::uint64_t{0} - (~std::uint64_t{0} % bound);
    for (;;) {
      const auto x = next();
      if (x < limit) return x % bound;
    }
  }

  // Uniform on the inclusive range [lo, hi]. Requires lo <= hi.
  constexpr std::int64_t between(std::int64_t lo, std::int64_t hi) {
    const auto span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo);
    if (span == ~std::uint64_t{0}) return static_cast<std::int64_t>(next());
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(lo) + below(span + 1));
  }

  // True with probability ppm / 1,000,000. Integer, so no floating-point
  // rounding can differ between builds.
  constexpr bool chance(std::uint32_t ppm) { return below(1'000'000) < ppm; }

  // An independent stream for a named consumer, such as one participant's
  // order-entry link. Streams derived from the same seed never share state,
  // so adding a consumer does not shift the numbers any other one sees.
  [[nodiscard]] static constexpr Rng stream(std::uint64_t seed, std::uint64_t id) {
    Rng mix(seed ^ (id * 0xd1b54a32d192ed03ULL));
    mix.next();
    return Rng(mix.next());
  }

 private:
  std::uint64_t state_;
};

}  // namespace ome::simtime
