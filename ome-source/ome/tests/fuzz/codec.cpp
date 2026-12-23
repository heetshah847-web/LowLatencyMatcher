#include "ome/protocol/codec.hpp"

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  auto bytes = std::as_bytes(std::span(data, size));
  if (auto frame = ome::decode(bytes); frame && ome::decode(ome::encode(*frame)) != frame)
    __builtin_trap();
  // Also exercise payload handling before the fuzzer learns the header.
  ome::Bytes packet{};
  std::ranges::copy(bytes.first(std::min(size, packet.size())), packet.begin());
  packet[0] = std::byte{64};
  packet[1] = {};
  packet[2] = std::byte{static_cast<unsigned char>(
      std::to_integer<unsigned>(packet[2]) % std::variant_size_v<ome::Message> + 1)};
  packet[3] = {};
  if (auto frame = ome::decode(packet); frame && ome::encode(*frame) != packet)
    __builtin_trap();
  return 0;
}
