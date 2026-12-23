#include "tests/unit/ipc_fixture.hpp"

namespace ome::ipc_test {
namespace {
TEST_F(ShmServer, SameStreamGivesIdenticalEventsThroughTcpAndSharedMemory) {
  const auto requests = stream(6000, 5);
  const auto expected = model_events(requests);
  Process tcp(OME_SERVER_PATH, {"0", "2", (root_ / "tcp").string()});
  ASSERT_TRUE(tcp.first_line().starts_with("PORT "));
  // An 8-record ring wraps hundreds of times and is often full both ways.
  auto shm = start_shm(root_ / "shm", {"--capacity=8"});
  {
    Client over_tcp(static_cast<std::uint16_t>(std::stoi(tcp.first_line().substr(5))));
    ShmClient over_shm(name_);
    const auto tcp_events = pipelined(over_tcp, requests);
    const auto shm_events = pipelined(over_shm, requests);
    ASSERT_EQ(tcp_events.size(), expected.size());
    for (std::size_t i = 0; i < requests.size(); ++i) {
      ASSERT_EQ(shm_events[i], tcp_events[i]) << "request " << i;
      ASSERT_EQ(tcp_events[i], expected[i]) << "request " << i;
    }
  }
  EXPECT_EQ(tcp.stop(), 0);
  EXPECT_EQ(shm->stop(), 0);
  // Both servers journaled the same accepted commands, byte for byte, and
  // checkpointed the same book.
  EXPECT_EQ(file_bytes(root_ / "tcp"), file_bytes(root_ / "shm"));
  EXPECT_EQ(file_bytes(root_ / "tcp.snapshot"), file_bytes(root_ / "shm.snapshot"));
  EXPECT_FALSE(file_bytes(root_ / "shm").empty());
}

TEST_F(ShmServer, IndicesWrapPastTwoToTheSixtyFour) {
  const auto requests = stream(500, 9);
  const auto expected = model_events(requests);
  auto shm = start_shm(root_ / "j", {"--capacity=8", "--start-index=18446744073709551000"});
  ShmClient client(name_);
  EXPECT_EQ(pipelined(client, requests), expected);
}

TEST_F(ShmServer, SessionRulesMatchTcp) {
  auto shm = start_shm(root_ / "j");
  ShmClient client(name_);
  client.ping();
  // A sequence gap is rejected without advancing the expected number.
  client.send_bytes(encode({7, Heartbeat{}}));
  EXPECT_EQ(decode(client.receive_bytes()), (Frame{7, Rejected{0, 0, Reason::Sequence}}));
  EXPECT_EQ(decode(client.receive_bytes()), (Frame{7, Heartbeat{}}));
  client.ping();
  // A malformed frame ends the session.
  client.send_bytes(Bytes{std::byte{1}});
  EXPECT_THROW((void)client.receive_bytes(), std::runtime_error);
  // The same process may attach again and carry on.
  ShmClient again(name_);
  again.ping();
}

// TCP client -> ome_shm_gateway -> shared memory -> ome_shm_server: the
// gateway relays frames unparsed, so clients see what ome_server sends.
TEST_F(ShmServer, GatewayProcessRelaysTcpSessionsUnchanged) {
  const auto requests = stream(3000, 21);
  const auto expected = model_events(requests);
  auto shm = start_shm(root_ / "j", {"--capacity=16"});
  Process gateway(OME_SHM_GATEWAY_PATH, {"0", name_});
  ASSERT_TRUE(gateway.first_line().starts_with("PORT "));
  const auto port = static_cast<std::uint16_t>(std::stoi(gateway.first_line().substr(5)));
  {
    Client first(port);
    EXPECT_EQ(pipelined(first, requests), expected);
    // A second session interleaves with the first through the same rings.
    Client second(port, true);
    NewOrder far{900001, 2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 5, 1, 9};
    EXPECT_TRUE(std::holds_alternative<Accepted>(second.execute(far).at(0)));
    first.ping();
  }
  // The second session asked for cancel-on-disconnect: its order is gone.
  Client third(port);
  NewOrder again{900001, 2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 5, 1, 9};
  bool accepted = false;
  for (int i = 0; i < 100 && !accepted; ++i) {
    accepted = std::holds_alternative<Accepted>(third.execute(again).at(0));
    if (!accepted) std::this_thread::sleep_for(5ms);
  }
  EXPECT_TRUE(accepted);
  // An unauthenticated request makes the matcher close that TCP connection.
  net::Fd raw(::socket(AF_INET, SOCK_STREAM, 0));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::connect(raw.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), 0);
  const auto frame = encode(frame_of(1, Request{again}));
  ASSERT_EQ(::send(raw.get(), frame.data(), frame.size(), MSG_NOSIGNAL), 64);
  std::byte byte{};
  EXPECT_EQ(::recv(raw.get(), &byte, 1, 0), 0);
  EXPECT_EQ(gateway.stop(), 0);
  EXPECT_EQ(shm->stop(), 0);
}
}  // namespace
}  // namespace ome::ipc_test
