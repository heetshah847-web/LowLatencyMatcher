// End to end: ome_server and ome_fix_gateway as real processes, FIX clients
// over TCP.
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/wait.h>

#include <chrono>
#include <csignal>
#include <filesystem>

#include "ome/contracts/types.hpp"
#include "ome/net/socket.hpp"
#include "ome/protocol/fix.hpp"

namespace ome::fix {
namespace {
using namespace std::chrono_literals;

struct Process {
  pid_t pid = -1;
  int port = 0;
  net::Fd output;
  // Starts `path args...` and waits for a "<prefix> <port>" line on stdout.
  void start(const char* path, std::vector<std::string> args, std::string_view prefix) {
    int fds[2]{};
    ASSERT_EQ(::pipe(fds), 0);
    net::Fd reader(fds[0]), writer(fds[1]);
    std::vector<char*> argv{const_cast<char*>(path)};
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid = ::fork();
    if (pid == 0) {
      ::dup2(writer.get(), STDOUT_FILENO);
      ::close(reader.get());
      ::close(writer.get());
      ::execv(path, argv.data());
      ::_exit(127);
    }
    ASSERT_GT(pid, 0);
    writer = net::Fd{};
    std::string line;
    while (line.find('\n') == std::string::npos) {
      pollfd desc{reader.get(), POLLIN, 0};
      ASSERT_GT(::poll(&desc, 1, 15000), 0) << path;
      char buf[128];
      auto n = ::read(reader.get(), buf, sizeof buf);
      ASSERT_GT(n, 0) << path;
      line.append(buf, n);
    }
    ASSERT_TRUE(line.starts_with(prefix)) << line;
    port = std::stoi(line.substr(prefix.size() + 1));
    output = std::move(reader);
  }
  void stop() {
    if (pid <= 0) return;
    ::kill(pid, SIGTERM);
    int status = 0;
    ::waitpid(pid, &status, 0);
    pid = -1;
    EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }
  ~Process() { stop(); }
};

// A minimal FIX initiator for tests: numbers what it sends and collects what
// it receives.
class Client {
 public:
  Client(int port, std::string comp, std::uint64_t seq = 1) : comp_(std::move(comp)), seq_(seq) {
    socket_ = net::Fd(net::checked(::socket(AF_INET, SOCK_STREAM, 0), "socket"));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    net::checked(::connect(socket_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
                 "connect");
  }
  std::uint64_t seq() const { return seq_; }
  void send(Message m, bool advance = true) {
    m.set(tag::SenderCompID, comp_).set(tag::TargetCompID, "OME");
    if (!m.has(tag::MsgSeqNum)) m.set(tag::MsgSeqNum, seq_);
    m.set(tag::SendingTime, "20261223-10:00:00.000");
    raw(serialize(m));
    if (advance) ++seq_;
  }
  void raw(const std::string& bytes) {
    ASSERT_EQ(::send(socket_.get(), bytes.data(), bytes.size(), MSG_NOSIGNAL),
              static_cast<ssize_t>(bytes.size()));
  }
  void logon() {
    send(Message(msg::Logon).set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30));
    auto reply = next();
    ASSERT_TRUE(reply);
    ASSERT_EQ(reply->type(), msg::Logon);
  }
  // Next message within the timeout, or nullopt (also on disconnect).
  std::optional<Message> next(std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      auto parsed = parse(buffer_);
      if (parsed.status == Status::Ok) {
        buffer_.erase(0, parsed.consumed);
        return parsed.message;
      }
      if (parsed.status == Status::Garbled) {
        buffer_.erase(0, parsed.consumed);
        continue;
      }
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (left <= 0ms) return std::nullopt;
      pollfd desc{socket_.get(), POLLIN, 0};
      if (::poll(&desc, 1, static_cast<int>(left.count())) <= 0) return std::nullopt;
      char buf[4096];
      auto n = ::recv(socket_.get(), buf, sizeof buf, 0);
      if (n <= 0) {
        closed_ = true;
        return std::nullopt;
      }
      buffer_.append(buf, n);
    }
  }
  // Skips heartbeats and test requests.
  std::optional<Message> next_app(std::chrono::milliseconds timeout = 5s) {
    for (;;) {
      auto m = next(timeout);
      if (!m || (m->type() != msg::Heartbeat && m->type() != msg::TestRequest)) return m;
    }
  }
  bool closed() const { return closed_; }

 private:
  std::string comp_;
  std::uint64_t seq_;
  net::Fd socket_;
  std::string buffer_;
  bool closed_ = false;
};

Message order(std::string_view clordid, char side, Quantity qty, Price price) {
  Message m(msg::NewOrderSingle);
  m.set(tag::ClOrdID, clordid).set(tag::Symbol, 1).set(tag::Side, side).set(tag::OrderQty, qty);
  return m.set(tag::OrdType, '2').set(tag::Price, price).set(tag::TimeInForce, '1');
}
std::string exec_summary(const std::optional<Message>& m) {
  if (!m) return "none";
  return std::string(m->type()) + " " + std::string(m->get(tag::ClOrdID).value_or("-")) + " " +
         std::string(m->get(tag::ExecType).value_or("-")) + " " +
         std::string(m->get(tag::CumQty).value_or("-")) + "/" +
         std::string(m->get(tag::LeavesQty).value_or("-"));
}

class Gateway : public testing::Test {
 protected:
  void SetUp() override {
    auto path = (std::filesystem::temp_directory_path() / "ome-fix-XXXXXX").string();
    ASSERT_NE(::mkdtemp(path.data()), nullptr);
    root_ = path;
    server_.start(OME_SERVER_PATH, {"0", "1", (root_ / "orders").string()}, "PORT");
    start_gateway();
  }
  void TearDown() override {
    gateway_.stop();
    server_.stop();
    std::filesystem::remove_all(root_);
  }
  void start_gateway() {
    gateway_.start(OME_FIX_GATEWAY_PATH,
                   {"0", std::to_string(server_.port), (root_ / "fix").string(), "OME"},
                   "FIX_PORT");
  }
  std::filesystem::path root_;
  Process server_, gateway_;
};

TEST_F(Gateway, OrdersFromTwoSessionsTrade) {
  Client a(gateway_.port, "A"), b(gateway_.port, "B");
  a.logon();
  b.logon();
  a.send(order("a1", '2', 10, 1000));
  EXPECT_EQ(exec_summary(a.next_app()), "8 a1 0 0/10");
  b.send(order("b1", '1', 4, 1000));
  EXPECT_EQ(exec_summary(b.next_app()), "8 b1 0 0/4");
  EXPECT_EQ(exec_summary(b.next_app()), "8 b1 F 4/0");
  // The maker hears about its fill on its own connection.
  auto fill = a.next_app();
  EXPECT_EQ(exec_summary(fill), "8 a1 F 4/6");
  EXPECT_EQ(fill->get(tag::LastPx), "1000");
}

TEST_F(Gateway, ResentOrderDoesNotTradeTwice) {
  Client a(gateway_.port, "A"), b(gateway_.port, "B");
  a.logon();
  b.logon();
  a.send(order("a1", '2', 10, 1000));
  a.next_app();
  b.send(order("b1", '1', 4, 1000));
  b.next_app();
  b.next_app();
  a.next_app();
  // Application-level resend: new sequence number, same ClOrdID.
  b.send(order("b1", '1', 4, 1000).set(tag::PossResend, true));
  auto reject = b.next_app();
  EXPECT_EQ(exec_summary(reject), "8 b1 8 0/0");
  EXPECT_EQ(reject->get(tag::OrdRejReason), "6");
  EXPECT_FALSE(a.next_app(300ms));  // No second fill for the maker.
  // Session-level duplicate (old sequence number, PossDup): silently ignored.
  auto dup = order("b1", '1', 4, 1000).set(tag::PossDupFlag, true);
  dup.set(tag::OrigSendingTime, "20261223-10:00:00.000").set(tag::MsgSeqNum, 2);
  b.send(dup, false);
  EXPECT_FALSE(b.next_app(300ms));
  EXPECT_FALSE(b.closed());
}

TEST_F(Gateway, ReconnectingMakerGetsMissedFillsOnResend) {
  std::uint64_t a_seq = 0;
  {
    Client a(gateway_.port, "A");
    a.logon();
    a.send(order("a1", '2', 10, 1000));
    a.next_app();
    a.send(Message(msg::Logout));
    EXPECT_EQ(a.next()->type(), msg::Logout);
    a_seq = a.seq();
  }  // A has received our 1 (Logon), 2 (New) and 3 (Logout).
  Client b(gateway_.port, "B");
  b.logon();
  b.send(order("b1", '1', 3, 1000));
  b.next_app();
  b.next_app();
  // A logs on again; our Logon (5) shows that 4 is missing, so A asks.
  Client a(gateway_.port, "A", a_seq);
  a.logon();
  a.send(Message(msg::ResendRequest).set(tag::BeginSeqNo, 4).set(tag::EndSeqNo, 0));
  auto fill = a.next_app();
  EXPECT_EQ(exec_summary(fill), "8 a1 F 3/7");
  EXPECT_EQ(fill->get(tag::MsgSeqNum), "4");
  EXPECT_EQ(fill->get(tag::PossDupFlag), "Y");
  auto gap = a.next_app();  // Our Logon (5) is gap-filled.
  ASSERT_TRUE(gap);
  EXPECT_EQ(gap->type(), msg::SequenceReset);
  EXPECT_EQ(gap->get(tag::NewSeqNo), "6");
}

TEST_F(Gateway, OneConnectionPerSession) {
  Client a(gateway_.port, "A");
  a.logon();
  Client again(gateway_.port, "A", 2);
  again.send(Message(msg::Logon).set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30));
  EXPECT_FALSE(again.next(2s));
  EXPECT_TRUE(again.closed());
  // The first connection is unaffected.
  a.send(Message(msg::TestRequest).set(tag::TestReqID, "still-here"));
  auto hb = a.next();
  ASSERT_TRUE(hb);
  EXPECT_EQ(hb->get(tag::TestReqID), "still-here");
}

TEST_F(Gateway, RestartKeepsSequenceNumbersAndDuplicateProtection) {
  {
    Client a(gateway_.port, "A"), b(gateway_.port, "B");
    a.logon();
    b.logon();
    a.send(order("a1", '2', 10, 1000));
    a.next_app();
    b.send(order("b1", '1', 4, 1000));
    b.next_app();
    b.next_app();
  }
  gateway_.stop();
  start_gateway();
  // B continues at sequence 3; the gateway expects exactly that.
  Client b(gateway_.port, "B", 3);
  b.logon();
  b.send(order("b1", '1', 4, 1000).set(tag::PossResend, true));
  auto reject = b.next_app();
  EXPECT_EQ(exec_summary(reject), "8 b1 8 0/0");
  EXPECT_EQ(reject->get(tag::OrdRejReason), "6");
  // The order entered before the restart can still be cancelled by A.
  Client a(gateway_.port, "A", 3);
  a.logon();
  for (auto m = a.next(300ms); m; m = a.next(300ms)) {
  }  // Drain anything queued while A was away.
  a.send(Message(msg::OrderCancelRequest)
             .set(tag::ClOrdID, "a2")
             .set(tag::OrigClOrdID, "a1")
             .set(tag::Symbol, 1)
             .set(tag::Side, '2'));
  EXPECT_EQ(exec_summary(a.next_app()), "8 a2 4 4/0");
}

TEST_F(Gateway, GarbledInputIsIgnoredAndGapsAreDetected) {
  Client a(gateway_.port, "A");
  a.logon();
  a.raw("8=FIX.4.4\x01" "9=5\x01" "35=0\x01" "10=000\x01");  // Bad checksum.
  a.raw("noise");
  a.send(Message(msg::TestRequest).set(tag::TestReqID, "t1"));
  auto hb = a.next();
  ASSERT_TRUE(hb);
  EXPECT_EQ(hb->get(tag::TestReqID), "t1");
  // Skip sequence 3: the gateway asks for it.
  a.send(Message(msg::Heartbeat).set(tag::MsgSeqNum, a.seq() + 1), false);
  auto rr = a.next();
  ASSERT_TRUE(rr);
  EXPECT_EQ(rr->type(), msg::ResendRequest);
  EXPECT_EQ(rr->get(tag::BeginSeqNo), std::to_string(a.seq()));
}

TEST_F(Gateway, MessageBeforeLogonDisconnects) {
  Client a(gateway_.port, "A");
  a.send(order("a1", '1', 1, 1000));
  EXPECT_FALSE(a.next(2s));
  EXPECT_TRUE(a.closed());
}
}  // namespace
}  // namespace ome::fix
