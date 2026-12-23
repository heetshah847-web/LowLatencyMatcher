#include <gtest/gtest.h>

#include <random>

#include "ome/protocol/fix.hpp"

namespace ome::fix {
namespace {
using namespace std::string_literals;
// Golden bytes computed independently (sum of bytes mod 256) and checked in.
const auto kHeartbeat =
    from_printable("8=FIX.4.4|9=52|35=0|49=CLIENT|56=OME|34=1|52=20261223-10:00:00.000|10=086|");
const auto kNewOrder = from_printable(
    "8=FIX.4.4|9=98|35=D|49=CLIENT|56=OME|34=2|52=20261223-10:00:00.000|11=ord-1|55=1|54=1|38=5|"
    "40=2|44=1000|59=1|1=7|10=005|");
const auto kLogon = from_printable(
    "8=FIX.4.4|9=64|35=A|49=CLIENT|56=OME|34=1|52=20261223-10:00:00.000|98=0|108=30|10=131|");

Message header(std::string_view type, int seq) {
  Message m(type);
  m.set(tag::SenderCompID, "CLIENT").set(tag::TargetCompID, "OME").set(tag::MsgSeqNum, seq);
  m.set(tag::SendingTime, "20261223-10:00:00.000");
  return m;
}

TEST(FixCodec, SerializesGoldenBytes) {
  EXPECT_EQ(printable(serialize(header(msg::Heartbeat, 1))), printable(kHeartbeat));
  auto logon = header(msg::Logon, 1).set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30);
  EXPECT_EQ(printable(serialize(logon)), printable(kLogon));
}

TEST(FixCodec, HeaderFieldsAreWrittenFirstInFixedOrder) {
  // Body fields set before header fields still follow the header on the wire.
  Message m(msg::NewOrderSingle);
  m.set(tag::ClOrdID, "ord-1").set(tag::Symbol, 1).set(tag::Side, '1').set(tag::OrderQty, 5);
  m.set(tag::OrdType, '2').set(tag::Price, 1000).set(tag::TimeInForce, '1').set(tag::Account, 7);
  m.set(tag::SendingTime, "20261223-10:00:00.000").set(tag::MsgSeqNum, 2);
  m.set(tag::TargetCompID, "OME").set(tag::SenderCompID, "CLIENT");
  EXPECT_EQ(printable(serialize(m)), printable(kNewOrder));
}

TEST(FixCodec, ParsesGoldenBytes) {
  auto parsed = parse(kNewOrder);
  ASSERT_EQ(parsed.status, Status::Ok) << parsed.error;
  EXPECT_EQ(parsed.consumed, kNewOrder.size());
  const auto& m = parsed.message;
  EXPECT_EQ(m.type(), msg::NewOrderSingle);
  EXPECT_EQ(m.get(tag::ClOrdID), "ord-1");
  EXPECT_EQ(m.get_int<int>(tag::MsgSeqNum), 2);
  EXPECT_EQ(m.get_int<std::int64_t>(tag::Price), 1000);
  EXPECT_EQ(m.get_int<std::uint32_t>(tag::Account), 7u);
  EXPECT_FALSE(m.has(tag::Text));
}

TEST(FixCodec, RoundTripKeepsEveryField) {
  auto m = header(msg::ExecutionReport, 9);
  m.set(tag::Text, "has spaces = and | pipes").set(tag::OrderID, 42ULL).set(tag::PossDupFlag, true);
  auto parsed = parse(serialize(m));
  ASSERT_EQ(parsed.status, Status::Ok);
  // The parser returns fields in wire order; compare by tag.
  for (const auto& f : m.fields()) EXPECT_EQ(parsed.message.get(f.tag), f.value) << f.tag;
  EXPECT_EQ(parsed.message.fields().size(), m.fields().size());
  EXPECT_TRUE(parsed.message.flag(tag::PossDupFlag));
}

TEST(FixCodec, EveryProperPrefixIsIncomplete) {
  for (std::size_t n = 0; n < kNewOrder.size(); ++n) {
    auto parsed = parse(std::string_view(kNewOrder).substr(0, n));
    ASSERT_EQ(parsed.status, Status::Incomplete) << n;
    EXPECT_EQ(parsed.consumed, 0u);
  }
}

TEST(FixCodec, ParsesBackToBackMessages) {
  const auto stream = kLogon + kNewOrder + kHeartbeat;
  std::string_view rest = stream;
  std::vector<std::string> types;
  while (!rest.empty()) {
    auto parsed = parse(rest);
    ASSERT_EQ(parsed.status, Status::Ok);
    types.emplace_back(parsed.message.type());
    rest.remove_prefix(parsed.consumed);
  }
  EXPECT_EQ(types, (std::vector<std::string>{"A", "D", "0"}));
}

TEST(FixCodec, BadChecksumIsGarbledAndSkipsTheWholeMessage) {
  auto bad = kNewOrder;
  bad[bad.size() - 2] = bad[bad.size() - 2] == '9' ? '8' : '9';
  auto parsed = parse(bad + kHeartbeat);
  EXPECT_EQ(parsed.status, Status::Garbled);
  EXPECT_EQ(parsed.consumed, kNewOrder.size());
  EXPECT_EQ(parsed.error, "CheckSum mismatch");
}

TEST(FixCodec, CorruptedBodyIsDetectedByChecksum) {
  auto bad = kNewOrder;
  bad[bad.find("44=1000") + 3] = '2';
  EXPECT_EQ(parse(bad).status, Status::Garbled);
}

TEST(FixCodec, LeadingJunkResynchronisesAtTheNextMessage) {
  const auto stream = "garbage 8=FIX.4.2"s + kHeartbeat;
  auto parsed = parse(stream);
  ASSERT_EQ(parsed.status, Status::Garbled);
  EXPECT_EQ(parsed.consumed, stream.size() - kHeartbeat.size());
  EXPECT_EQ(parse(std::string_view(stream).substr(parsed.consumed)).status, Status::Ok);
}

TEST(FixCodec, JunkKeepsAPossiblePrefixAtTheEnd) {
  // "8=FI" might be the start of a message still arriving.
  auto parsed = parse("xyz8=FI");
  ASSERT_EQ(parsed.status, Status::Garbled);
  EXPECT_EQ(parsed.consumed, 3u);
}

TEST(FixCodec, RejectsBadBodyLength) {
  for (auto text : {"8=FIX.4.4|9=0|35=0|10=000|", "8=FIX.4.4|9=-5|35=0|10=000|",
                    "8=FIX.4.4|9=052|35=0|10=000|", "8=FIX.4.4|9=99999|35=0|10=000|",
                    "8=FIX.4.4|9=|35=0|10=000|", "8=FIX.4.4|9=4097|"}) {
    auto parsed = parse(from_printable(text));
    EXPECT_EQ(parsed.status, Status::Garbled) << text;
    EXPECT_GE(parsed.consumed, 1u);
  }
  // A long digit run without SOH cannot become valid.
  EXPECT_EQ(parse(from_printable("8=FIX.4.4|9=12345")).status, Status::Garbled);
  EXPECT_EQ(parse(from_printable("8=FIX.4.4|9=1234")).status, Status::Incomplete);
}

TEST(FixCodec, BodyLengthThatMissesTheTrailerIsGarbled) {
  // Claim one byte less than the real body, so the trailer lands mid-field.
  auto text = printable(kHeartbeat);
  text.replace(text.find("9=52"), 4, "9=51");
  EXPECT_EQ(parse(from_printable(text)).status, Status::Garbled);
}

// Builds a frame with a correct length and checksum around any body, to test
// field-level validation behind the framing checks.
std::string frame(std::string body) {
  body = from_printable(body);
  std::string m = "8=FIX.4.4\x01" "9=" + std::to_string(body.size()) + "\x01" + body;
  unsigned sum = 0;
  for (char c : m) sum += static_cast<unsigned char>(c);
  char trailer[8];
  std::snprintf(trailer, sizeof trailer, "10=%03u\x01", sum % 256);
  return m + trailer;
}

TEST(FixCodec, RejectsMalformedFields) {
  ASSERT_EQ(parse(frame("35=0|34=1|")).status, Status::Ok);
  for (auto body : {"35=0|=1|", "35=0|34|", "35=0|34=|", "35=0|x4=1|", "35=0|034=1|",
                    "35=0|-4=1|", "35=0|10=000|", "34=1|35=0|", "35=0|9=5|", "35=0|8=FIX|"}) {
    auto parsed = parse(frame(body));
    EXPECT_EQ(parsed.status, Status::Garbled) << body;
    EXPECT_EQ(parsed.consumed, frame(body).size()) << body;
  }
}

TEST(FixCodec, IntegerFieldsAreStrict) {
  Message m("0");
  for (auto [text, ok] : std::initializer_list<std::pair<const char*, bool>>{
           {"12", true}, {"-3", true}, {"+3", false}, {"1.5", false}, {"", false},
           {" 1", false}, {"99999999999999999999", false}}) {
    m.set(1000, std::string(text));
    EXPECT_EQ(m.get_int<std::int64_t>(1000).has_value(), ok) << text;
  }
  m.set(1000, "-1");
  EXPECT_FALSE(m.get_int<std::uint32_t>(1000).has_value());
  m.set(1000, "4294967296");
  EXPECT_FALSE(m.get_int<std::uint32_t>(1000).has_value());
}

TEST(FixCodec, SerializeRefusesUnencodableFields) {
  EXPECT_THROW((void)serialize(Message{}), std::invalid_argument);
  EXPECT_THROW((void)serialize(Message("0").set(58, "")), std::invalid_argument);
  EXPECT_THROW((void)serialize(Message("0").set(58, "a\x01" "b")), std::invalid_argument);
  EXPECT_THROW((void)serialize(Message("0").set(10, "000")), std::invalid_argument);
  EXPECT_THROW((void)serialize(Message("0").add(0, "x")), std::invalid_argument);
}

TEST(FixCodec, SetReplacesAndEraseRemoves) {
  Message m("0");
  m.set(58, "a").set(58, "b").add(58, "c");
  EXPECT_EQ(m.get(58), "b");
  EXPECT_EQ(m.fields().size(), 3u);
  m.erase(58);
  EXPECT_FALSE(m.has(58));
}

TEST(FixCodec, AdminTypes) {
  for (auto t : {"0", "1", "2", "3", "4", "5", "A"}) EXPECT_TRUE(msg::is_admin(t)) << t;
  for (auto t : {"8", "9", "D", "F", "G", "AA", ""}) EXPECT_FALSE(msg::is_admin(t)) << t;
}

TEST(FixCodec, UtcTimestamp) {
  using namespace std::chrono;
  const auto t = sys_days{2026y / December / 23} + 9h + 5min + 7s + 42ms;
  EXPECT_EQ(utc_timestamp(t), "20261223-09:05:07.042");
  EXPECT_EQ(utc_timestamp(sys_days{1999y / January / 1}), "19990101-00:00:00.000");
}

// Random bytes, random splits and random corruption must never crash, loop or
// accept a message whose checksum does not hold.
TEST(FixCodec, RandomStreamsTerminateAndOnlyAcceptValidFrames) {
  std::mt19937 rng(7);
  const std::string pieces[] = {kHeartbeat, kNewOrder, kLogon, "8=FIX.4.4\x01", "9=12\x01",
                                "35=0\x01", "10=000\x01", "\x01", "=", "8=FIX"};
  for (int round = 0; round < 2000; ++round) {
    std::string stream;
    const int count = std::uniform_int_distribution(1, 8)(rng);
    for (int i = 0; i < count; ++i) stream += pieces[rng() % std::size(pieces)];
    if (rng() % 2 && !stream.empty()) stream[rng() % stream.size()] = static_cast<char>(rng());
    std::string_view rest = stream;
    int steps = 0;
    while (!rest.empty()) {
      auto parsed = parse(rest);
      if (parsed.status == Status::Incomplete) break;
      ASSERT_GE(parsed.consumed, 1u);
      ASSERT_LE(parsed.consumed, rest.size());
      if (parsed.status == Status::Ok) {
        // Re-encoding a parsed message reproduces its bytes exactly when the
        // header order already matched ours, and always parses again.
        ASSERT_EQ(parse(serialize(parsed.message)).status, Status::Ok);
      }
      rest.remove_prefix(parsed.consumed);
      ASSERT_LT(++steps, 10000);
    }
  }
}
}  // namespace
}  // namespace ome::fix
