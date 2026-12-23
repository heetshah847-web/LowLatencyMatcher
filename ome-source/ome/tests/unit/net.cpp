#include <gtest/gtest.h>

#include "ome/protocol/codec.hpp"

namespace ome {
namespace {
TEST(Codec, EveryMessage) {
  std::array<Message, std::variant_size_v<Message>> examples{
      Login{true},
      NewOrder{42, 9, Side::Sell, OrderType::Market, TimeInForce::IOC, -7, 5, 17,
               Stp::CancelOldest, 25},
      CancelOrder{42, 7, 3},
      ModifyOrder{47, 2, 3920, 7, 88},
      Accepted{123, 6},
      Fill{5, 4, 3, 1000, 40},
      Rejected{7, 8, Reason::Sequence},
      Heartbeat{},
      Cancelled{1, 2, 3, Reason::User},
      Modified{2, 3, 4, 5},
      BookUpdate{4, Side::Sell, 15, 1ULL << 40, 14, 23},
      RestingOrder{NewOrder{9, 3, Side::Buy, OrderType::Limit, TimeInForce::GTC, 77, 900, 4,
                            Stp::CancelNewest, 300},
                   120},
      SetPhase{5, Phase::Continuous, 1234},
      PhaseChanged{5, Phase::Continuous, 1234, 1ULL << 33, -77},
      Position{8, 3, -(1LL << 40)}};
  for (std::size_t i = 0; i < examples.size(); ++i) {
    Frame original{0x0102030405060708ULL, examples[i]};
    auto bytes = encode(original);
    EXPECT_EQ(bytes[0], std::byte{64});
    EXPECT_EQ(bytes[1], std::byte{});
    EXPECT_EQ(std::to_integer<unsigned>(bytes[2]), i + 1);
    EXPECT_EQ(bytes[3], std::byte{});
    for (int k = 0; k < 8; ++k) EXPECT_EQ(std::to_integer<int>(bytes[4 + k]), 8 - k);
    EXPECT_EQ(decode(bytes), original);
    EXPECT_EQ(request_of(original).has_value(), (i >= 1 && i <= 3) || i == 12);
  }
}
TEST(Codec, RejectMalformed) {
  auto valid = encode({1, Login{}});
  for (std::size_t i = 0; i < valid.size(); ++i)
    EXPECT_FALSE(decode(std::span(valid).first(i)));
  for (auto index : {0, 1, 2, 3, 12, 63}) {
    auto bytes = valid;
    bytes[index] = std::byte{255};
    EXPECT_FALSE(decode(bytes));
  }
  auto message =
      encode({123, NewOrder{10, 2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 1000, 80}});
  for (auto index : {24, 25, 26, 43}) {
    auto bytes = message;
    bytes[index] = std::byte{255};
    EXPECT_FALSE(decode(bytes));
  }
}
TEST(Codec, RiskReasonIsTheLastValidReason) {
  auto bytes = encode({1, Rejected{4, 2, Reason::Risk}});
  EXPECT_TRUE(decode(bytes));
  // Header (12) + id (8) + symbol (4).
  bytes[24] = std::byte{static_cast<unsigned char>(Reason::Risk) + 1};
  EXPECT_FALSE(decode(bytes));
}
TEST(Codec, RejectsAnUnknownPhase) {
  auto request = encode({1, SetPhase{1, Phase::Auction, 0}});
  auto event = encode({1, PhaseChanged{1, Phase::Auction, 0, 0, 0}});
  EXPECT_TRUE(decode(request));
  EXPECT_TRUE(decode(event));
  // Byte 16 is the phase in both: header (12) + symbol (4).
  request[16] = event[16] = std::byte{2};
  EXPECT_FALSE(decode(request));
  EXPECT_FALSE(decode(event));
}
// Frames written before icebergs had zeros where `display` now sits, so they
// must still decode as ordinary orders.
TEST(Codec, NewOrderWithoutDisplayKeepsTheOriginalLayout) {
  const NewOrder plain{10, 2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 1000, 80, 3};
  auto bytes = encode({1, plain});
  for (int index = 44; index < 64; ++index) EXPECT_EQ(bytes[index], std::byte{}) << index;
  bytes[44] = std::byte{7};
  const auto frame = decode(bytes);
  ASSERT_TRUE(frame);
  EXPECT_EQ(std::get<NewOrder>(frame->message).display, 7U);
}
}  // namespace
}  // namespace ome
