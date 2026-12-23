#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#include "ome/contracts/types.hpp"
#include "ome/protocol/codec.hpp"

// Sequenced market-data packets, in the spirit of MoldUDP64. Every message in
// the incremental feed carries an implicit sequence number: the packet header
// holds the first one and the message count. Little endian, no padding.
//
//   header (16 bytes)
//     0  u8   version (1)
//     1  u8   flags: bit 0 snapshot, bit 1 last snapshot packet
//     2  u16  message count
//     4  u32  session (publisher instance; changes on restart)
//     8  u64  sequence of the first message (incremental), or the last
//             sequence the snapshot covers (snapshot packets)
//   message, repeated `count` times
//     0  u16  length of the whole message including this field
//     2  u8   type
//     3  ...  fields in declaration order
//
// A packet with count 0 and no snapshot flag is a heartbeat; its sequence is
// the next one the publisher will assign.
namespace ome::md {
using Buffer = std::vector<std::byte>;
constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kHeaderSize = 16;
constexpr std::size_t kDefaultMtu = 1400;  // Fits an Ethernet frame with IP and UDP headers.
enum Flags : std::uint8_t { kSnapshot = 1, kLastSnapshot = 2 };

// The absolute visible quantity at one price. Total 0 removes the level, so
// applying the same update twice is harmless.
struct LevelUpdate {
  Symbol symbol{};
  Side side{};
  Price price{};
  std::uint64_t total{};
  bool operator==(const LevelUpdate&) const = default;
};
struct Trade {
  Symbol symbol{};
  Price price{};
  Quantity qty{};
  OrderId maker{}, taker{};
  bool operator==(const Trade&) const = default;
};
// The variant index is the wire type minus one. Append new types at the end.
using Message = std::variant<LevelUpdate, Trade>;

struct Header {
  std::uint8_t version = kVersion;
  std::uint8_t flags = 0;
  std::uint16_t count = 0;
  std::uint32_t session = 0;
  std::uint64_t seq = 0;
  bool operator==(const Header&) const = default;
};
struct Packet {
  Header header;
  std::vector<Message> messages;
  // Messages of an unknown type, skipped by length.
  std::uint16_t unknown = 0;
  [[nodiscard]] bool heartbeat() const { return !header.count && !(header.flags & kSnapshot); }
  bool operator==(const Packet&) const = default;
};

inline LevelUpdate level_of(const BookUpdate& u) {
  return {u.symbol, u.side, u.price, u.total};
}
inline Trade trade_of(const Fill& f) { return {f.symbol, f.price, f.qty, f.maker, f.taker}; }

namespace detail {
template <class Codec, class T>
bool payload(Codec& codec, T& m) {
  auto fields = [&](auto&... values) { (codec.field(values), ...); };
  if constexpr (std::same_as<T, LevelUpdate>) {
    fields(m.symbol, m.side, m.price, m.total);
    return m.side <= Side::Sell;
  } else {
    static_assert(std::same_as<T, Trade>);
    fields(m.symbol, m.price, m.qty, m.maker, m.taker);
    return true;
  }
}
struct Count {
  std::size_t n = 0;
  template <class V>
  constexpr void field(V&) {
    n += sizeof(V);
  }
};
template <class T>
constexpr std::size_t body_size() {
  Count count;
  T value{};
  payload(count, value);
  return count.n;
}
template <class Codec>
void header(Codec& codec, Header& h) {
  codec.field(h.version);
  codec.field(h.flags);
  codec.field(h.count);
  codec.field(h.session);
  codec.field(h.seq);
}
template <std::size_t... I>
bool parse(std::uint8_t type, wire::Reader& reader, Message& m, std::index_sequence<I...>) {
  return ((type == I + 1 && payload(reader, m.emplace<I>())) || ...);
}
}  // namespace detail

// Encoded size of one message, including its 3-byte prefix.
inline std::size_t encoded_size(const Message& m) {
  return 3 + std::visit(
                 [](const auto& v) { return detail::body_size<std::decay_t<decltype(v)>>(); },
                 m);
}

// Appends messages into one packet without exceeding `mtu` bytes.
class PacketBuilder {
 public:
  explicit PacketBuilder(std::size_t mtu = kDefaultMtu) : mtu_(mtu) {
    if (mtu < kHeaderSize + 64) throw std::invalid_argument("mtu too small");
    buffer_.reserve(mtu);
  }
  void start(const Header& header) {
    header_ = header;
    header_.count = 0;
    buffer_.assign(kHeaderSize, std::byte{});
  }
  // False when the message does not fit; the packet is unchanged.
  bool add(const Message& m) {
    const auto size = encoded_size(m);
    if (buffer_.size() + size > mtu_ || header_.count == UINT16_MAX) return false;
    const auto at = buffer_.size();
    buffer_.resize(at + size);
    wire::Writer writer{std::span(buffer_).subspan(at)};
    auto length = static_cast<std::uint16_t>(size);
    auto type = static_cast<std::uint8_t>(m.index() + 1);
    writer.field(length);
    writer.field(type);
    if (!std::visit([&](auto v) { return detail::payload(writer, v); }, m)) {
      buffer_.resize(at);
      throw std::invalid_argument("invalid market data value");
    }
    ++header_.count;
    return true;
  }
  [[nodiscard]] std::uint16_t count() const { return header_.count; }
  [[nodiscard]] const Header& header() const { return header_; }
  Header& header() { return header_; }
  // Writes the header and returns the finished bytes, valid until start().
  std::span<const std::byte> finish() {
    wire::Writer writer{std::span(buffer_).first(kHeaderSize)};
    detail::header(writer, header_);
    return buffer_;
  }

 private:
  std::size_t mtu_;
  Header header_;
  Buffer buffer_;
};

inline Buffer encode(const Header& header, std::span<const Message> messages,
                     std::size_t mtu = 65507) {
  PacketBuilder builder(mtu);
  builder.start(header);
  for (const auto& m : messages)
    if (!builder.add(m)) throw std::length_error("packet exceeds mtu");
  auto bytes = builder.finish();
  return {bytes.begin(), bytes.end()};
}

// Rejects a wrong version, unknown flags, a count that disagrees with the
// bytes, bad enum values and trailing bytes. Unknown message types are
// skipped by length and counted.
[[nodiscard]] inline bool decode(std::span<const std::byte> bytes, Packet& out) {
  out.messages.clear();
  out.unknown = 0;
  wire::Reader reader{bytes};
  detail::header(reader, out.header);
  if (!reader.valid || out.header.version != kVersion ||
      (out.header.flags & ~(kSnapshot | kLastSnapshot)))
    return false;
  out.messages.reserve(out.header.count);
  for (unsigned i = 0; i < out.header.count; ++i) {
    std::uint16_t length{};
    std::uint8_t type{};
    reader.field(length);
    reader.field(type);
    if (!reader.valid || length < 3 || length - 3u > reader.buffer.size()) return false;
    wire::Reader body{reader.buffer.first(length - 3u)};
    reader.buffer = reader.buffer.subspan(length - 3u);
    Message m;
    if (type == 0 || type > std::variant_size_v<Message>) {
      ++out.unknown;
      continue;
    }
    constexpr auto types = std::make_index_sequence<std::variant_size_v<Message>>{};
    if (!detail::parse(type, body, m, types) ||
        !body.valid || !body.buffer.empty())
      return false;
    out.messages.push_back(m);
  }
  return reader.buffer.empty();
}
[[nodiscard]] inline std::optional<Packet> decode(std::span<const std::byte> bytes) {
  Packet packet;
  if (!decode(bytes, packet)) return std::nullopt;
  return packet;
}
}  // namespace ome::md
