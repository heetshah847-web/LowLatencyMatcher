#include <gtest/gtest.h>

#include "ome/protocol/codec.hpp"

namespace ome {
namespace {
TEST(Codec, EveryMessage) {
  std::array<Message, std::variant_size_v<Message>> examples{
      Login{true},
      NewOrder{42, 9, Side::Sell, OrderType::Market, TimeInForce::IOC, -7, 5, 17,
               Stp::CancelOldest},
      CancelOrder{42, 7, 3},
      ModifyOrder{47, 2, 3920, 7, 88},
      Accepted{123, 6},
      Fill{5, 4, 3, 1000, 40},
      Rejected{7, 8, Reason::Sequence},
      Heartbeat{},
      Cancelled{1, 2, 3, Reason::User},
      Modified{2, 3, 4, 5},
      BookUpdate{4, Side::Sell, 15, 1ULL << 40, 14, 23}};
  for (std::size_t i = 0; i < examples.size(); ++i) {
    Frame original{0x0102030405060708ULL, examples[i]};
    auto bytes = encode(original);
    EXPECT_EQ(bytes[0], std::byte{64});
    EXPECT_EQ(bytes[1], std::byte{});
    EXPECT_EQ(std::to_integer<unsigned>(bytes[2]), i + 1);
    EXPECT_EQ(bytes[3], std::byte{});
    for (int k = 0; k < 8; ++k) EXPECT_EQ(std::to_integer<int>(bytes[4 + k]), 8 - k);
    EXPECT_EQ(decode(bytes), original);
    EXPECT_EQ(request_of(original).has_value(), i >= 1 && i <= 3);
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
}  // namespace
}  // namespace ome
