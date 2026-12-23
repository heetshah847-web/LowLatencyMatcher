#include <csignal>

#include "tests/unit/ipc_fixture.hpp"

namespace ome::ipc_test {
namespace {
TEST_F(ShmServer, MatcherKilledAndRestartedRecoversFromItsJournal) {
  const auto requests = stream(300, 3);
  const auto expected = model_events(requests);
  const auto journal = root_ / "j";
  auto shm = start_shm(journal);
  {
    ShmClient client(name_);
    for (std::size_t i = 0; i < 150; ++i) ASSERT_EQ(client.execute(requests[i]), expected[i]);
    EXPECT_EQ(shm->stop(SIGKILL), -SIGKILL);
    // The gateway notices the matcher is gone instead of hanging.
    EXPECT_THROW((void)client.execute(requests[150]), std::runtime_error);
  }
  // A new matcher recreates the region; acknowledged commands were synced.
  shm = start_shm(journal);
  ShmClient client(name_);
  for (std::size_t i = 150; i < requests.size(); ++i)
    ASSERT_EQ(client.execute(requests[i]), expected[i]) << "request " << i;
  EXPECT_EQ(shm->stop(), 0);
}

// Runs `body` in a forked child that then dies abruptly (SIGKILL), like a
// crashing gateway. Returns once the child is reaped.
template <class Body>
void crash_after(Body body) {
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    try {
      body();
    } catch (...) {
      ::_exit(3);
    }
    ::raise(SIGKILL);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFSIGNALED(status)) << "child failed with " << WEXITSTATUS(status);
}

NewOrder bid(OrderId id) { return {id, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 900, 5, 4}; }

TEST_F(ShmServer, CrashedGatewayIsDetachedAndItsSessionsEnd) {
  auto shm = start_shm(root_ / "j");
  crash_after([&] {
    ShmClient client(name_, true);
    if (!std::holds_alternative<Accepted>(client.execute(bid(77)).at(0))) ::_exit(4);
  });
  crash_after([&] {
    ShmClient client(name_, false);
    if (!std::holds_alternative<Accepted>(client.execute(bid(78)).at(0))) ::_exit(4);
  });
  // A new gateway can attach. Order 77 was cancelled with its session; 78
  // was not asked to be, so it still rests.
  ShmClient client(name_);
  EXPECT_TRUE(std::holds_alternative<Accepted>(client.execute(bid(77)).at(0)));
  EXPECT_EQ(client.execute(bid(78)), (std::vector<Event>{Rejected{78, 1, Reason::Duplicate}}));
}

TEST_F(ShmServer, SecondLiveGatewayIsRefused) {
  auto shm = start_shm(root_ / "j");
  int go[2]{}, ready[2]{};
  ASSERT_EQ(::pipe(go), 0);
  ASSERT_EQ(::pipe(ready), 0);
  const pid_t child = ::fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    char byte = 0;
    try {
      ShmClient holder(name_);
      if (::write(ready[1], "r", 1) != 1 || ::read(go[0], &byte, 1) != 1) ::_exit(5);
    } catch (...) {
      ::_exit(3);
    }
    ::_exit(0);
  }
  char byte = 0;
  ASSERT_EQ(::read(ready[0], &byte, 1), 1);
  EXPECT_THROW(ShmClient(name_, false, {}, 200ms), std::runtime_error);
  ASSERT_EQ(::write(go[1], "g", 1), 1);
  int status = 0;
  ASSERT_EQ(::waitpid(child, &status, 0), child);
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  for (int fd : {go[0], go[1], ready[0], ready[1]}) ::close(fd);
  // Once it detached cleanly the channel is free again.
  ShmClient client(name_);
  client.ping();
}
}  // namespace
}  // namespace ome::ipc_test
