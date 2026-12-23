#include <gtest/gtest.h>
#include <poll.h>
#include <sys/wait.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <thread>

#include "ome/core/matching_engine.hpp"
#include "ome/net/client.hpp"
#include "ome/persist/snapshot.hpp"

namespace ome {
namespace {
using namespace std::chrono_literals;

class Server : public testing::Test {
 protected:
  void SetUp() override {
    auto path = (std::filesystem::temp_directory_path() / "ome-network-XXXXXX").string();
    ASSERT_NE(::mkdtemp(path.data()), nullptr);
    root_ = path;
    journal_ = root_ / "orders";
    start();
  }
  void TearDown() override {
    if (pid_ > 0) terminate(SIGTERM);
    if (!root_.empty()) std::filesystem::remove_all(root_);
  }
  void start() {
    int pipe_fd[2]{};
    ASSERT_EQ(::pipe(pipe_fd), 0);
    net::Fd reader(pipe_fd[0]), writer(pipe_fd[1]);
    pid_ = ::fork();
    if (pid_ == 0) {
      ::dup2(writer.get(), STDOUT_FILENO);
      ::close(reader.get());
      ::close(writer.get());
      std::vector<std::string> args{OME_SERVER_PATH, "0", "2", journal_.string()};
      args.insert(args.end(), extra_.begin(), extra_.end());
      std::vector<char*> argv;
      for (auto& arg : args) argv.push_back(arg.data());
      argv.push_back(nullptr);
      ::execv(OME_SERVER_PATH, argv.data());
      ::_exit(127);
    }
    ASSERT_GT(pid_, 0);
    writer = net::Fd{};
    pollfd desc{reader.get(), POLLIN, 0};
    ASSERT_GT(::poll(&desc, 1, 15000), 0);
    std::array<char, 128> line{};
    auto n = ::read(reader.get(), line.data(), line.size() - 1);
    ASSERT_GT(n, 0);
    ASSERT_TRUE(std::string_view(line.data(), n).starts_with("PORT "));
    port_ = std::stoi(line.data() + 5);
    ASSERT_GT(port_, 0);
    // Keep stdout open while the server writes its final latency line.
    output_ = std::move(reader);
  }
  void terminate(int signal) {
    ASSERT_GT(pid_, 0);
    ASSERT_EQ(::kill(pid_, signal), 0);
    int status = 0;
    ASSERT_EQ(::waitpid(pid_, &status, 0), pid_);
    pid_ = -1;
    if (signal == SIGTERM) {
      ASSERT_TRUE(WIFEXITED(status));
      EXPECT_EQ(WEXITSTATUS(status), 0);
    } else {
      ASSERT_TRUE(WIFSIGNALED(status));
      EXPECT_EQ(WTERMSIG(status), signal);
    }
  }
  net::Fd connect_socket() const {
    net::Fd socket(net::checked(::socket(AF_INET, SOCK_STREAM, 0), "socket"));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    timeval timeout{5, 0};
    net::checked(
        ::setsockopt(socket.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)),
        "timeout");
    net::checked(::connect(socket.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
                 "connect");
    return socket;
  }
  static void send_bytes(const net::Fd& socket, std::span<const std::byte> bytes) {
    ASSERT_EQ(::send(socket.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(bytes.size()));
  }
  static Frame read_frame(const net::Fd& socket) {
    Bytes bytes{};
    if (::recv(socket.get(), bytes.data(), bytes.size(), MSG_WAITALL) != ssize_t(bytes.size()))
      throw std::runtime_error("short reply");
    return decode(bytes).value();
  }
  // Restart with extra server arguments (allocation, risk), kept for later
  // restarts.
  void restart(std::vector<std::string> extra) {
    terminate(SIGTERM);
    std::filesystem::remove(journal_);
    std::filesystem::remove(journal_.string() + ".snapshot");
    extra_ = std::move(extra);
    start();
  }
  std::uint16_t port_{};
  std::filesystem::path journal_, root_;
  std::vector<std::string> extra_;

 private:
  pid_t pid_ = -1;
  net::Fd output_;
};

NewOrder bid(OrderId id, Symbol symbol = 1) {
  return {id, symbol, Side::Buy, OrderType::Limit, TimeInForce::GTC, 987, 10, 42};
}

TEST_F(Server, FragmentationLoginHeartbeatSequenceAndBadFrames) {
  auto socket = connect_socket();
  auto login = encode({1, Login{}});
  send_bytes(socket, std::span(login).first(7));
  std::this_thread::sleep_for(2ms);
  send_bytes(socket, std::span(login).subspan(7));
  EXPECT_EQ(read_frame(socket), (Frame{1, Heartbeat{}}));
  send_bytes(socket, encode({3, bid(1)}));
  EXPECT_EQ(read_frame(socket), (Frame{3, Rejected{0, 0, Reason::Sequence}}));
  EXPECT_EQ(read_frame(socket), (Frame{3, Heartbeat{}}));
  send_bytes(socket, encode({2, Heartbeat{}}));
  EXPECT_EQ(read_frame(socket), (Frame{2, Heartbeat{}}));
  send_bytes(socket, Bytes{});
  std::byte byte{};
  EXPECT_EQ(::recv(socket.get(), &byte, 1, 0), 0);
  for (unsigned i = 0; i < 10; ++i) {
    auto broken = connect_socket();
    send_bytes(broken, std::span(login).first(i + 1));
  }
  auto unauthenticated = connect_socket();
  send_bytes(unauthenticated, encode({1, bid(1)}));
  EXPECT_EQ(::recv(unauthenticated.get(), &byte, 1, 0), 0);
  Client client(port_);
  client.ping();
  EXPECT_TRUE(std::holds_alternative<Accepted>(client.execute(bid(1)).at(0)));
}

TEST_F(Server, CancelOnDisconnectAndCrossShardIds) {
  Client next(port_);
  {
    Client first(port_, true);
    ASSERT_TRUE(std::holds_alternative<Accepted>(first.execute(bid(9)).at(0)));
    EXPECT_EQ(next.execute(bid(9, 2)),
              (std::vector<Event>{Rejected{9, 2, Reason::Duplicate}}));
  }
  bool accepted = false;
  for (int i = 0; i < 200 && !accepted; ++i) {
    accepted = std::holds_alternative<Accepted>(next.execute(bid(9, 2)).at(0));
    if (!accepted) std::this_thread::sleep_for(5ms);
  }
  ASSERT_TRUE(accepted);
  auto a = next.submit(CancelOrder{9, 2, 42});
  auto b = next.submit(bid(9, 1));
  auto c = next.submit(bid(9, 2));
  EXPECT_TRUE(std::holds_alternative<Cancelled>(next.receive(a).at(0)));
  EXPECT_TRUE(std::holds_alternative<Accepted>(next.receive(b).at(0)));
  EXPECT_EQ(next.receive(c), (std::vector<Event>{Rejected{9, 2, Reason::Duplicate}}));
}

TEST_F(Server, KillAndRestartRestoresSnapshotAndJournalTail) {
  RecordingSink expected;
  MatchingEngine<RecordingSink> model(expected);
  auto compare = [&](Client& client, Request request) {
    expected.events.clear();
    model.process(request);
    EXPECT_EQ(client.execute(request), expected.events);
  };
  {
    Client client(port_);
    compare(client, bid(1));
    compare(client, bid(2));
    compare(client, bid(3, 2));
    compare(client, bid(1, 2));
  }
  terminate(SIGTERM);
  auto snapshot = load_snapshot<Bytes>(journal_.string() + ".snapshot");
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(snapshot->first, 3U);
  EXPECT_EQ(snapshot->second.size(), 3U);
  start();
  {
    Client client(port_);
    compare(client, ModifyOrder{1, 1, 987, 19, 42});
    compare(client, bid(4));
    compare(client, CancelOrder{3, 2, 42});
    terminate(SIGKILL);
  }
  EXPECT_EQ(std::filesystem::file_size(journal_), 6 * sizeof(Bytes));
  {
    std::ofstream torn(journal_, std::ios::app | std::ios::binary);
    torn.write("torn", 4);
  }
  start();
  EXPECT_EQ(std::filesystem::file_size(journal_), 6 * sizeof(Bytes));
  Client client(port_);
  compare(client, bid(3, 2));
  compare(client, NewOrder{10, 1, Side::Sell, OrderType::Market, TimeInForce::IOC, 0, 50, 77});
  compare(client, CancelOrder{3, 2, 42});
  // The restored event stream should leave the same complete book.
  terminate(SIGTERM);
  snapshot = load_snapshot<Bytes>(journal_.string() + ".snapshot");
  ASSERT_TRUE(snapshot);
  // No orders rest; the market sell bought 39 from account 42's bids.
  ASSERT_EQ(snapshot->second.size(), 2U);
  EXPECT_EQ(decode(snapshot->second[0])->message, Message(Position{42, 1, 39}));
  EXPECT_EQ(decode(snapshot->second[1])->message, Message(Position{77, 1, -39}));
  EXPECT_EQ(model.size(), 0U);
}

// A crossed call book must survive both a clean stop (snapshot) and a crash
// (journal tail), and still uncross exactly as an uninterrupted engine would.
TEST_F(Server, CallPhaseSurvivesSnapshotAndCrash) {
  RecordingSink expected;
  MatchingEngine<RecordingSink> model(expected);
  auto compare = [&](Client& client, Request request) {
    expected.events.clear();
    model.process(request);
    EXPECT_EQ(client.execute(request), expected.events);
  };
  auto ask = [](OrderId id, Price price, Quantity qty) {
    return NewOrder{id, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC, price, qty, 43};
  };
  {
    Client client(port_);
    compare(client, SetPhase{1, Phase::Auction, 0});
    compare(client, bid(1));
    compare(client, ask(2, 980, 6));
    compare(client, bid(3, 2));
  }
  terminate(SIGTERM);
  auto snapshot = load_snapshot<Bytes>(journal_.string() + ".snapshot");
  ASSERT_TRUE(snapshot);
  ASSERT_EQ(snapshot->second.size(), 4U);
  EXPECT_EQ(decode(snapshot->second[0])->message, Message(SetPhase{1, Phase::Auction, 0}));
  start();
  {
    Client client(port_);
    compare(client, ask(4, 985, 9));
    compare(client, SetPhase{1, Phase::Auction, 0});
    terminate(SIGKILL);
  }
  start();
  Client client(port_);
  compare(client, ask(5, 990, 2));
  compare(client, SetPhase{1, Phase::Continuous, 986});
  compare(client, ask(6, 987, 1));
  terminate(SIGTERM);
  snapshot = load_snapshot<Bytes>(journal_.string() + ".snapshot");
  ASSERT_TRUE(snapshot);
  std::size_t resting = 0;
  std::int64_t net = 0;
  for (const auto& bytes : snapshot->second) {
    const auto message = decode(bytes)->message;
    resting += std::holds_alternative<RestingOrder>(message);
    if (const auto* p = std::get_if<Position>(&message)) net += p->qty;
  }
  EXPECT_EQ(resting, model.size());
  EXPECT_EQ(net, 0);
}

// Done when: simultaneous requests on two shards cannot exceed one account
// limit. Two sessions race orders for one account on symbols 1 and 2, which
// live on different shards. Each order reserves 100 x 1 = 100 notional
// against an open limit of 10,000, so exactly 100 can be accepted.
TEST_F(Server, OneAccountLimitHoldsAcrossShards) {
  restart({"", "open=10000"});
  std::atomic<unsigned> accepted = 0, refused = 0, failures = 0;
  std::vector<std::jthread> clients;
  for (Symbol symbol = 1; symbol <= 2; ++symbol) {
    clients.emplace_back([&, symbol] {
      try {
        Client client(port_);
        for (unsigned block = 0; block < 4; ++block) {
          std::array<std::uint64_t, 32> seq{};
          for (unsigned n = 0; n < seq.size(); ++n)
            seq[n] = client.submit(NewOrder{symbol * 1000 + block * 32 + n, symbol, Side::Buy,
                                            OrderType::Limit, TimeInForce::GTC, 100, 1, 5});
          for (auto s : seq) {
            const auto events = client.receive(s);
            if (std::holds_alternative<Accepted>(events.at(0))) ++accepted;
            const auto* rejected = std::get_if<Rejected>(&events.at(0));
            if (rejected && rejected->reason == Reason::Risk) ++refused;
          }
        }
      } catch (...) {
        ++failures;
      }
    });
  }
  clients.clear();
  EXPECT_EQ(failures, 0U);
  EXPECT_EQ(accepted, 100U);
  EXPECT_EQ(refused, 156U);
}

// Reservations and positions come back after a clean stop (snapshot) and a
// crash (journal), so the same requests are refused or accepted as before.
TEST_F(Server, RiskStateSurvivesRestarts) {
  restart({"", "open=1000,position=30"});
  auto order = [](OrderId id, Side side, Price price, Quantity qty, Account account) {
    return NewOrder{id, 1, side, OrderType::Limit, TimeInForce::GTC, price, qty, account};
  };
  auto first = [&](Client& client, const Request& request) {
    return client.execute(request).at(0);
  };
  {
    Client client(port_);
    EXPECT_TRUE(std::holds_alternative<Accepted>(first(client, order(1, Side::Buy, 10, 25, 5))));
    // Account 6 sells 20 into it: account 5 is now long 20 with 5 still bid.
    EXPECT_TRUE(std::holds_alternative<Accepted>(first(client, order(2, Side::Sell, 10, 20, 6))));
  }
  terminate(SIGTERM);
  start();
  {
    Client client(port_);
    // 20 + 5 + 6 > 30.
    EXPECT_EQ(first(client, order(3, Side::Buy, 10, 6, 5)), Event(Rejected{3, 1, Reason::Risk}));
    EXPECT_TRUE(std::holds_alternative<Accepted>(first(client, order(4, Side::Buy, 10, 5, 5))));
    terminate(SIGKILL);
  }
  start();
  Client client(port_);
  // Long 20 with 10 bid is at the position limit; open notional is 100, so
  // a sell worth 1,000 is too much and one worth 900 fits.
  EXPECT_EQ(first(client, order(5, Side::Buy, 10, 1, 5)), Event(Rejected{5, 1, Reason::Risk}));
  EXPECT_EQ(first(client, order(6, Side::Sell, 100, 10, 5)),
            Event(Rejected{6, 1, Reason::Risk}));
  EXPECT_TRUE(std::holds_alternative<Accepted>(first(client, order(7, Side::Sell, 90, 10, 5))));
}

TEST_F(Server, ConcurrentPipelinedSessions) {
  std::atomic<unsigned> accepted = 0, failures = 0;
  std::vector<std::jthread> clients;
  for (Symbol i = 1; i <= 4; ++i) {
    clients.emplace_back([&, i] {
      try {
        Client client(port_);
        for (unsigned block = 0; block < 8; ++block) {
          std::array<std::uint64_t, 64> seq{};
          for (unsigned n = 0; n < seq.size(); ++n)
            seq[n] = client.submit(bid(i * 10000 + block * 64 + n, 1 + (i + n) % 4));
          for (auto id : seq) {
            auto events = client.receive(id);
            if (events.size() == 2 && std::holds_alternative<Accepted>(events[0]) &&
                std::holds_alternative<BookUpdate>(events[1]))
              ++accepted;
          }
        }
      } catch (...) {
        ++failures;
      }
    });
  }
  clients.clear();
  EXPECT_EQ(failures, 0U);
  EXPECT_EQ(accepted, 2048U);
}
}  // namespace
}  // namespace ome
