#include <gtest/gtest.h>

#include <string>

#include "ome/md/packet.hpp"

namespace ome::md {
namespace {
std::string hex(std::span<const std::byte> bytes) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string out;
  for (auto b : bytes) {
    out += digits[std::to_integer<unsigned>(b) >> 4];
    out += digits[std::to_integer<unsigned>(b) & 15];
  }
  return out;
}
Buffer unhex(const std::string& text) {
  Buffer out;
  for (std::size_t i = 0; i + 1 < text.size(); i += 2)
    out.push_back(static_cast<std::byte>(std::stoul(text.substr(i, 2), nullptr, 16)));
  return out;
}

const Header kHeader{kVersion, 0, 2, 0x29, 5};
const LevelUpdate kLevel{1, Side::Buy, 1000, 7};
const Trade kTrade{1, 995, 3, 101, 102};
// version 1, flags 0, count 2, session 0x29, first sequence 5
const std::string kGoldenHeader = "01000200" "29000000" "0500000000000000";
// length 24, type 1, symbol 1, buy, price 1000, total 7
const std::string kGoldenLevel =
    "1800" "01" "01000000" "00" "e803000000000000" "0700000000000000";
// length 35, type 2, symbol 1, price 995, qty 3, maker 101, taker 102
const std::string kGoldenTrade =
    "2300" "02" "01000000" "e303000000000000" "03000000" "6500000000000000" "6600000000000000";

TEST(MdPacket, GoldenBytes) {
  const std::vector<Message> messages{kLevel, kTrade};
  const auto bytes = encode(kHeader, messages);
  EXPECT_EQ(bytes.size(), kHeaderSize + 24 + 35);
  EXPECT_EQ(hex(bytes), kGoldenHeader + kGoldenLevel + kGoldenTrade);
  EXPECT_EQ(encoded_size(kLevel), 24u);
  EXPECT_EQ(encoded_size(kTrade), 35u);
}

TEST(MdPacket, GoldenHeartbeatAndSnapshot) {
  EXPECT_EQ(hex(encode({kVersion, 0, 0, 7, 42}, {})), "0100000007000000" "2a00000000000000");
  const std::vector<Message> one{LevelUpdate{2, Side::Sell, 65535, 1}};
  EXPECT_EQ(hex(encode({kVersion, kSnapshot | kLastSnapshot, 1, 7, 9}, one)),
            "0103010007000000" "0900000000000000"
            "1800" "01" "02000000" "01" "ffff000000000000" "0100000000000000");
}

TEST(MdPacket, DecodesGolden) {
  auto packet = decode(unhex(kGoldenHeader + kGoldenLevel + kGoldenTrade));
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->header, kHeader);
  ASSERT_EQ(packet->messages.size(), 2u);
  EXPECT_EQ(std::get<LevelUpdate>(packet->messages[0]), kLevel);
  EXPECT_EQ(std::get<Trade>(packet->messages[1]), kTrade);
  EXPECT_FALSE(packet->heartbeat());
  auto heartbeat = decode(encode({kVersion, 0, 0, 7, 42}, {}));
  ASSERT_TRUE(heartbeat);
  EXPECT_TRUE(heartbeat->heartbeat());
}

TEST(MdPacket, RejectsEveryTruncation) {
  const auto bytes = unhex(kGoldenHeader + kGoldenLevel + kGoldenTrade);
  for (std::size_t n = 0; n < bytes.size(); ++n)
    EXPECT_FALSE(decode(std::span(bytes).first(n))) << n;
}

TEST(MdPacket, RejectsMalformedHeadersAndBodies) {
  auto mutate = [](std::size_t at, std::byte value) {
    auto bytes = unhex(kGoldenHeader + kGoldenLevel + kGoldenTrade);
    bytes[at] = value;
    return decode(bytes).has_value();
  };
  EXPECT_FALSE(mutate(0, std::byte{2}));      // version
  EXPECT_FALSE(mutate(1, std::byte{4}));      // unknown flag
  EXPECT_FALSE(mutate(2, std::byte{3}));      // count larger than the bytes
  EXPECT_FALSE(mutate(2, std::byte{1}));      // count smaller: trailing bytes
  EXPECT_FALSE(mutate(16 + 7, std::byte{2}));  // side out of range
  EXPECT_FALSE(mutate(16, std::byte{2}));     // length below the minimum
  EXPECT_FALSE(mutate(16, std::byte{25}));    // length past the body
  auto extra = unhex(kGoldenHeader + kGoldenLevel + kGoldenTrade);
  extra.push_back(std::byte{0});
  EXPECT_FALSE(decode(extra));
}

TEST(MdPacket, SkipsUnknownMessageTypes) {
  // A future type 9 with a 5-byte body between the two known messages.
  auto packet = decode(unhex("01000300" "29000000" "0500000000000000" + kGoldenLevel +
                             "0800" "09" "aabbccddee" + kGoldenTrade));
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->unknown, 1);
  ASSERT_EQ(packet->messages.size(), 2u);
  EXPECT_EQ(std::get<Trade>(packet->messages[1]), kTrade);
}

TEST(MdPacket, BuilderRespectsMtu) {
  PacketBuilder builder(kHeaderSize + 3 * 24 + 10);
  builder.start({kVersion, 0, 0, 1, 1});
  EXPECT_TRUE(builder.add(kLevel));
  EXPECT_TRUE(builder.add(kLevel));
  EXPECT_TRUE(builder.add(kLevel));
  EXPECT_FALSE(builder.add(kLevel));
  EXPECT_FALSE(builder.add(kTrade));
  auto bytes = builder.finish();
  EXPECT_EQ(bytes.size(), kHeaderSize + 3 * 24);
  auto packet = decode(bytes);
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->header.count, 3);
  EXPECT_THROW(PacketBuilder(32), std::invalid_argument);
  builder.start({kVersion, 0, 0, 1, 1});
  EXPECT_THROW(builder.add(LevelUpdate{1, static_cast<Side>(3), 1, 1}), std::invalid_argument);
}
}  // namespace
}  // namespace ome::md
