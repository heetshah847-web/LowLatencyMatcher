#include <gtest/gtest.h>
#include <arpa/inet.h>

#include <mutex>
#include <numeric>

#include "ome/md/net.hpp"

namespace ome::md {
namespace {
TEST(MdRecovery, RequestGoldenBytes) {
  const auto bytes = encode(RecoveryRequest{RecoveryRequest::Kind::Retransmit, 0x0102, 7});
  const std::array<std::uint8_t, kRequestSize> golden{1, 0, 0, 0, 7, 0, 0, 0,
                                                      2, 1, 0, 0, 0, 0, 0, 0};
  for (std::size_t i = 0; i < kRequestSize; ++i)
    EXPECT_EQ(std::to_integer<std::uint8_t>(bytes[i]), golden[i]) << i;
  EXPECT_EQ(decode_request(bytes),
            (RecoveryRequest{RecoveryRequest::Kind::Retransmit, 0x0102, 7}));
  auto snapshot = encode(RecoveryRequest{RecoveryRequest::Kind::Snapshot});
  EXPECT_EQ(std::to_integer<int>(snapshot[0]), 2);
  auto bad = bytes;
  bad[0] = std::byte{3};
  EXPECT_FALSE(decode_request(bad));
  bad = bytes;
  bad[2] = std::byte{1};
  EXPECT_FALSE(decode_request(bad));
  EXPECT_FALSE(decode_request(std::span(bytes).first(15)));
}

struct Tcp : testing::Test {
  std::mutex lock;
  std::vector<Buffer> sent;
  Publisher publisher{
      3, [this](std::span<const std::byte> b) { sent.emplace_back(b.begin(), b.end()); }, 256};
  RecoveryServer server{0, [this](const RecoveryRequest& r) {
                          std::lock_guard guard(lock);
                          return serve(publisher, r);
                        }};
  void publish(int n) {
    std::lock_guard guard(lock);
    for (int i = 0; i < n; ++i) {
      publisher.publish(LevelUpdate{1 + i % 3u, i % 2 ? Side::Buy : Side::Sell,
                                    i % 2 ? 100 - i % 40 : 200 + i % 40,
                                    static_cast<std::uint64_t>(i % 9)});
      publisher.flush();
    }
  }
};

TEST_F(Tcp, ServesRetransmitAndSnapshot) {
  publish(300);
  TcpRecovery client(server.port());
  auto again = client.request({RecoveryRequest::Kind::Retransmit, 100, 20});
  ASSERT_EQ(again.size(), 1u);
  auto packet = decode(again[0]);
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->header.seq, 100u);
  EXPECT_EQ(packet->header.count, 20);
  EXPECT_TRUE(client.request({RecoveryRequest::Kind::Retransmit, 2, 20}).empty());  // Expired.
  EXPECT_EQ(client.failures(), 0u);  // An empty answer is not a transport failure.
  auto snap = client.request({RecoveryRequest::Kind::Snapshot});
  EXPECT_EQ(snap, publisher.snapshot());
  EXPECT_EQ(server.requests(), 3u);
}

TEST_F(Tcp, SubscribersRecoverOverTcp) {
  TcpRecovery a(server.port()), b(server.port());
  Subscriber first(&a), second(&b);
  publish(50);
  first.on_packet(sent[10]);  // Joins by snapshot.
  publish(250);               // Wraps past the 256-message history.
  for (std::size_t i = 60; i < sent.size(); i += 2) first.on_packet(sent[i]);  // Half lost.
  {
    std::lock_guard guard(lock);
    publisher.heartbeat();  // Reveals the lost last packet.
  }
  first.on_packet(sent.back());
  second.on_packet(sent.back());
  first.poll();
  second.poll();
  EXPECT_FALSE(first.stale());
  EXPECT_FALSE(second.stale());
  EXPECT_EQ(first.book(), publisher.book());
  EXPECT_EQ(second.book(), publisher.book());
  EXPECT_GT(first.health().retransmitted, 0u);
  EXPECT_EQ(first.health().recovery_failures, 0u);
}

TEST_F(Tcp, DropsMalformedRequestsAndKeepsServing) {
  net::Fd raw(::socket(AF_INET, SOCK_STREAM, 0));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(server.port());
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::connect(raw.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  std::array<std::byte, kRequestSize> junk{};
  junk.fill(std::byte{0x7f});
  ASSERT_EQ(::send(raw.get(), junk.data(), junk.size(), 0), 16);
  std::byte b{};
  EXPECT_EQ(::recv(raw.get(), &b, 1, 0), 0);  // Server closed the connection.
  publish(3);
  TcpRecovery client(server.port());
  EXPECT_EQ(client.request({RecoveryRequest::Kind::Snapshot}).size(), 1u);
}

TEST(MdRecovery, ClientReportsUnreachableServer) {
  std::uint16_t port = 0;
  {
    RecoveryServer gone(0, [](const RecoveryRequest&) { return std::vector<Buffer>{}; });
    port = gone.port();
  }
  TcpRecovery client(port, "127.0.0.1", 500);
  EXPECT_TRUE(client.request({RecoveryRequest::Kind::Snapshot}).empty());
  EXPECT_EQ(client.failures(), 1u);
  Subscriber sub(&client);
  sub.poll();
  EXPECT_TRUE(sub.stale());
  EXPECT_EQ(sub.health().recovery_failures, 1u);
}

TEST(MdUdp, ParsesEndpoints) {
  const auto e = parse_endpoint("239.255.29.1:29001");
  EXPECT_EQ(e.host, "239.255.29.1");
  EXPECT_EQ(e.port, 29001);
  EXPECT_TRUE(is_multicast(e.host));
  EXPECT_FALSE(is_multicast("127.0.0.1"));
  EXPECT_THROW(parse_endpoint("localhost"), std::invalid_argument);
  EXPECT_THROW(parse_endpoint("host:1"), std::invalid_argument);
  EXPECT_THROW(parse_endpoint("127.0.0.1:70000"), std::invalid_argument);
}

// Sends `count` tagged datagrams and returns the tags each receiver saw.
std::vector<std::vector<int>> exchange(UdpSender& sender, std::vector<UdpReceiver*> receivers,
                                       int count) {
  for (int i = 0; i < count; ++i) {
    const std::array<std::byte, 2> tag{std::byte(i & 0xff), std::byte(i >> 8)};
    sender.send(tag);
  }
  std::vector<std::vector<int>> seen(receivers.size());
  for (std::size_t r = 0; r < receivers.size(); ++r)
    for (auto bytes = receivers[r]->receive(1000); !bytes.empty();
         bytes = receivers[r]->receive(200))
      seen[r].push_back(std::to_integer<int>(bytes[0]) | std::to_integer<int>(bytes[1]) << 8);
  return seen;
}

TEST(MdUdp, MulticastReachesEveryReceiver) {
  UdpReceiver a("239.255.29.1", 29101), b("239.255.29.1", 29101);
  UdpReceiver other_group("239.255.29.2", 29101);
  UdpSender sender({{"239.255.29.1", 29101}});
  const auto seen = exchange(sender, {&a, &b, &other_group}, 200);
  std::vector<int> all(200);
  std::iota(all.begin(), all.end(), 0);
  EXPECT_EQ(seen[0], all);
  EXPECT_EQ(seen[1], all);
  EXPECT_TRUE(seen[2].empty());  // Bound to its own group, so it sees nothing.
  EXPECT_EQ(sender.sent(), 200u);
  EXPECT_EQ(sender.errors(), 0u);
}

TEST(MdUdp, UnicastFanOutIsTheFallback) {
  UdpReceiver a("127.0.0.1", 0), b("127.0.0.1", 0);
  UdpSender sender({{"127.0.0.1", a.port()}, {"127.0.0.1", b.port()}});
  const auto seen = exchange(sender, {&a, &b}, 50);
  EXPECT_EQ(seen[0].size(), 50u);
  EXPECT_EQ(seen[1].size(), 50u);
  EXPECT_EQ(sender.sent(), 100u);
}
}  // namespace
}  // namespace ome::md
