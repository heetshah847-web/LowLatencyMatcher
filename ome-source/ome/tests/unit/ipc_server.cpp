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

}  // namespace
}  // namespace ome::ipc_test
