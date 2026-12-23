#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>

#include "tests/reference/differential.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  static ome::reference::Differential<> diff;
  while (size > 0) {
    std::array<std::uint8_t, 8> token{};
    static_assert(sizeof(token) == sizeof(std::uint64_t));
    auto n = std::min(size, token.size());
    std::memcpy(token.data(), data, n);
    diff.step(std::bit_cast<std::uint64_t>(token));
    size -= n;
    data += n;
  }
  diff.check();
  diff.reset();
  return 0;
}
