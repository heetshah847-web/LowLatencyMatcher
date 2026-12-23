#pragma once
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include "ome/md/publisher.hpp"
#include "ome/md/subscriber.hpp"

// Recovery wire format, used over TCP. A request is 16 bytes:
//   0  u8   kind (1 retransmit, 2 snapshot)
//   1  u8   zero x3
//   4  u32  count (retransmit)
//   8  u64  first sequence (retransmit)
// The response is zero or more frames of [u32 length][packet], ending with a
// frame of length 0. Packets use the feed format of packet.hpp: incremental
// packets for a retransmit, snapshot-flagged packets for a snapshot. An empty
// response means the request cannot be served (history gone, or malformed).
namespace ome::md {
constexpr std::size_t kRequestSize = 16;
// Server-side cap on one retransmit, so one request cannot pin the publisher.
constexpr std::uint32_t kMaxRetransmit = 1 << 16;

inline std::array<std::byte, kRequestSize> encode(const RecoveryRequest& r) {
  std::array<std::byte, kRequestSize> bytes{};
  wire::Writer writer{bytes};
  auto kind = static_cast<std::uint8_t>(r.kind);
  std::array<std::uint8_t, 3> zero{};
  auto count = r.count;
  auto from = r.from;
  writer.field(kind);
  for (auto& z : zero) writer.field(z);
  writer.field(count);
  writer.field(from);
  return bytes;
}
[[nodiscard]] inline std::optional<RecoveryRequest> decode_request(
    std::span<const std::byte> bytes) {
  if (bytes.size() != kRequestSize) return std::nullopt;
  wire::Reader reader{bytes};
  std::uint8_t kind{};
  std::array<std::uint8_t, 3> zero{};
  RecoveryRequest r;
  reader.field(kind);
  for (auto& z : zero) reader.field(z);
  reader.field(r.count);
  reader.field(r.from);
  if (kind < 1 || kind > 2 || zero != std::array<std::uint8_t, 3>{}) return std::nullopt;
  r.kind = static_cast<RecoveryRequest::Kind>(kind);
  return r;
}

// Answers a request from the publisher's state. Caller holds the publisher's lock.
inline std::vector<Buffer> serve(const Publisher& publisher, const RecoveryRequest& r) {
  if (r.kind == RecoveryRequest::Kind::Snapshot) return publisher.snapshot();
  return publisher.retransmit(r.from, std::min(r.count, kMaxRetransmit));
}
}  // namespace ome::md
