#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>

#include "ome/contracts/types.hpp"

namespace ome {
struct Login {
  bool cancel_on_disconnect = false;
  bool operator==(const Login&) const = default;
};
struct Heartbeat {
  bool operator==(const Heartbeat&) const = default;
};

// The variant order is the wire type number minus one. Append new types at the end.
// RestingOrder (12) appears only in snapshot files, never on a client session.
// SetPhase (13) is a request; PhaseChanged (14) its event. Position (15)
// appears only in snapshot files.
using Message =
    std::variant<Login, NewOrder, CancelOrder, ModifyOrder, Accepted, Fill, Rejected,
                 Heartbeat, Cancelled, Modified, BookUpdate, RestingOrder, SetPhase,
                 PhaseChanged, Position>;
struct Frame {
  std::uint64_t seq;
  Message message;
  bool operator==(const Frame&) const = default;
};
using Bytes = std::array<std::byte, 64>;
static_assert(sizeof(Bytes) == 64);

namespace wire {
template <class T>
constexpr T little(T value) {
  if constexpr (std::endian::native != std::endian::little) {
    auto bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
    std::ranges::reverse(bytes);
    return std::bit_cast<T>(bytes);
  }
  return value;
}

// Both directions share the same field list. No C++ padding or native bool is
// serialized. Check bounds before advancing each span, even on a short header.
struct Writer {
  std::span<std::byte> buffer;
  template <class T>
  void field(T& value) {
    auto v = little(value);
    if (buffer.size() < sizeof(T)) throw std::length_error("oversize frame");
    std::memcpy(buffer.data(), &v, sizeof(T));
    buffer = buffer.subspan(sizeof(T));
  }
};
struct Reader {
  std::span<const std::byte> buffer;
  bool valid = true;
  template <class T>
  void field(T& value) {
    if (buffer.size() < sizeof(T)) {
      valid = false;
      return;
    }
    T v{};
    std::memcpy(&v, buffer.data(), sizeof(T));
    value = little(v);
    buffer = buffer.subspan(sizeof(T));
  }
};

template <class Codec, class T>
bool body(Codec& codec, T& m) {
  auto fields = [&](auto&... values) { (codec.field(values), ...); };
  if constexpr (std::same_as<T, Login>) {
    std::uint8_t flag = m.cancel_on_disconnect;
    fields(flag);
    m.cancel_on_disconnect = flag != 0;
    return flag <= 1;
  } else if constexpr (std::same_as<T, NewOrder>) {
    // `display` follows the original fields, so frames written before icebergs
    // existed (zero in those bytes) decode as ordinary orders.
    fields(m.id, m.symbol, m.side, m.type, m.tif, m.price, m.qty, m.account, m.stp, m.display);
    return m.side <= Side::Sell && m.type <= OrderType::Market && m.tif <= TimeInForce::FOK &&
           m.stp <= Stp::CancelOldest;
  } else if constexpr (std::same_as<T, RestingOrder>) {
    const bool valid = body(codec, m.order);
    codec.field(m.shown);
    return valid;
  } else if constexpr (std::same_as<T, CancelOrder>)
    fields(m.id, m.symbol, m.account);
  else if constexpr (std::same_as<T, ModifyOrder>)
    fields(m.id, m.symbol, m.price, m.qty, m.account);
  else if constexpr (std::same_as<T, Accepted>)
    fields(m.id, m.symbol);
  else if constexpr (std::same_as<T, Fill>)
    fields(m.maker, m.taker, m.symbol, m.price, m.qty);
  else if constexpr (std::same_as<T, Rejected>) {
    fields(m.id, m.symbol, m.reason);
    return m.reason <= Reason::Risk;
  } else if constexpr (std::same_as<T, Cancelled>) {
    fields(m.id, m.symbol, m.qty, m.reason);
    return m.reason <= Reason::Risk;
  } else if constexpr (std::same_as<T, Modified>)
    fields(m.id, m.symbol, m.price, m.qty);
  else if constexpr (std::same_as<T, BookUpdate>) {
    fields(m.symbol, m.side, m.price, m.total, m.best, m.best_total);
    return m.side <= Side::Sell;
  } else if constexpr (std::same_as<T, SetPhase>) {
    fields(m.symbol, m.phase, m.reference);
    return m.phase <= Phase::Auction;
  } else if constexpr (std::same_as<T, PhaseChanged>) {
    fields(m.symbol, m.phase, m.price, m.volume, m.imbalance);
    return m.phase <= Phase::Auction;
  } else if constexpr (std::same_as<T, Position>) {
    fields(m.account, m.symbol, m.qty);
  } else
    static_assert(std::same_as<T, Heartbeat>);
  return true;
}

template <std::size_t... I>
bool parse(std::uint16_t type, Reader& reader, Message& message, std::index_sequence<I...>) {
  return ((type == I + 1 && body(reader, message.emplace<I>())) || ...);
}
}  // namespace wire

[[nodiscard]] inline Bytes encode(const Frame& frame) {
  Bytes bytes{};
  wire::Writer writer{bytes};
  std::uint16_t length = bytes.size();
  auto type = static_cast<std::uint16_t>(frame.message.index() + 1);
  auto seq = frame.seq;
  writer.field(length);
  writer.field(type);
  writer.field(seq);
  if (!std::visit([&](auto m) { return wire::body(writer, m); }, frame.message))
    throw std::invalid_argument("invalid protocol value");
  return bytes;
}
[[nodiscard]] inline std::optional<Frame> decode(std::span<const std::byte> bytes) {
  if (bytes.size() != sizeof(Bytes)) return std::nullopt;
  wire::Reader reader{bytes};
  Frame frame{};
  std::uint16_t length{}, type{};
  reader.field(length);
  reader.field(type);
  reader.field(frame.seq);
  if (length != bytes.size() ||
      !wire::parse(type, reader, frame.message,
                   std::make_index_sequence<std::variant_size_v<Message>>{}) ||
      !reader.valid ||
      std::ranges::any_of(reader.buffer, [](auto v) { return v != std::byte{}; }))
    return std::nullopt;
  return frame;
}
[[nodiscard]] inline std::optional<Request> request_of(const Frame& frame) {
  return std::visit(
      [](const auto& value) -> std::optional<Request> {
        if constexpr (std::is_constructible_v<Request, decltype(value)>) return Request{value};
        return std::nullopt;
      },
      frame.message);
}
template <class... Ts>
[[nodiscard]] inline Frame frame_of(std::uint64_t seq, const std::variant<Ts...>& value) {
  return std::visit([seq](auto m) { return Frame{seq, m}; }, value);
}
}  // namespace ome
