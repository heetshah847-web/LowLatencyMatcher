// P45 end to end: a real server records state checksums, ome_replay verifies
// them from the journal alone, a restart re-verifies them, and one altered
// quantity in the journal is caught at the next recorded checkpoint.
#include <fcntl.h>
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/core/state_digest.hpp"
#include "ome/net/client.hpp"
#include "ome/persist/state_log.hpp"

namespace ome {
namespace {
NewOrder order(OrderId id, Symbol symbol, Side side, Price price, Quantity qty) {
  return {id, symbol, side, OrderType::Limit, TimeInForce::GTC, price, qty, 42};
}

// Fourteen requests that all succeed, so journal record N is request N.
// Symbol 2 is pro-rata. Request 6 rests on symbol 3 and is never touched.
std::vector<Request> script() {
  return {
      order(1, 1, Side::Buy, 1000, 10),
      order(2, 1, Side::Sell, 1005, 10),
      order(3, 2, Side::Buy, 500, 6),
      order(4, 2, Side::Buy, 500, 4),
      order(5, 2, Side::Sell, 500, 5),
      order(6, 3, Side::Buy, 70, 9),
      ModifyOrder{1, 1, 1000, 5, 42},
      order(7, 1, Side::Buy, 999, 3),
      CancelOrder{2, 1, 42},
      order(8, 3, Side::Sell, 75, 2),
      order(9, 4, Side::Buy, 10, 1),
      NewOrder{10, 1, Side::Sell, OrderType::Market, TimeInForce::IOC, 0, 4, 43},
      order(11, 2, Side::Buy, 499, 2),
      CancelOrder{9, 4, 42},
  };
}

class ServerState : public testing::Test {
 protected:
  void SetUp() override {
    auto path = (std::filesystem::temp_directory_path() / "ome-state-XXXXXX").string();
    ASSERT_NE(::mkdtemp(path.data()), nullptr);
    root_ = path;
    journal_ = root_ / "orders";
    log_ = root_ / "orders.state";
  }
  void TearDown() override {
    if (pid_ > 0) {
      ::kill(pid_, SIGKILL);
      ::waitpid(pid_, nullptr, 0);
    }
    std::filesystem::remove_all(root_);
  }
  // Starts ome_server with 3 shards; returns false if it exited instead.
  bool start(const std::string& allocation, const std::string& every) {
    int fds[2]{};
    EXPECT_EQ(::pipe(fds), 0);
    pid_ = ::fork();
    if (pid_ == 0) {
      ::dup2(fds[1], STDOUT_FILENO);
      const int err = ::open((root_ / "server.err").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      ::dup2(err, STDERR_FILENO);
      ::close(fds[0]);
      ::execl(OME_SERVER_PATH, OME_SERVER_PATH, "0", "3", journal_.c_str(), allocation.c_str(),
              every.c_str(), static_cast<char*>(nullptr));
      ::_exit(127);
    }
    ::close(fds[1]);
    net::Fd reader(fds[0]);
    pollfd desc{reader.get(), POLLIN, 0};
    EXPECT_GT(::poll(&desc, 1, 15000), 0);
    std::array<char, 128> line{};
    const auto n = ::read(reader.get(), line.data(), line.size() - 1);
    if (n <= 0) {  // Startup failed: collect the exit status.
      ::waitpid(pid_, &status_, 0);
      pid_ = -1;
      return false;
    }
    EXPECT_TRUE(std::string_view(line.data(), n).starts_with("PORT "));
    port_ = static_cast<std::uint16_t>(std::stoi(line.data() + 5));
    output_ = std::move(reader);
    return true;
  }
  void stop() {
    ASSERT_EQ(::kill(pid_, SIGTERM), 0);
    ASSERT_EQ(::waitpid(pid_, &status_, 0), pid_);
    pid_ = -1;
    ASSERT_TRUE(WIFEXITED(status_));
    ASSERT_EQ(WEXITSTATUS(status_), 0);
  }
  int replay(const std::vector<std::string>& args, std::string& out, std::string& err) {
    return run(OME_REPLAY_PATH, args, out, err);
  }
  int replica(const std::vector<std::string>& args, std::string& out, std::string& err) {
    return run(OME_REPLICA_PATH, args, out, err);
  }
  // Runs a tool; returns its exit code and fills stdout/stderr text.
  int run(const char* tool, const std::vector<std::string>& args, std::string& out,
          std::string& err) {
    const auto out_path = root_ / "replay.out", err_path = root_ / "replay.err";
    const pid_t pid = ::fork();
    if (pid == 0) {
      const int o = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      const int e = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      ::dup2(o, STDOUT_FILENO);
      ::dup2(e, STDERR_FILENO);
      std::vector<char*> argv{const_cast<char*>(tool)};
      for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
      argv.push_back(nullptr);
      ::execv(tool, argv.data());
      ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    out = read(out_path);
    err = read(err_path);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  }
  static std::string read(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }
  void run_script(std::size_t first = 0, std::size_t last = 14) {
    Client client(port_);
    const auto requests = script();
    for (std::size_t i = first; i < last; ++i) {
      const auto& r = requests[i];
      const auto events = client.execute(r);
      ASSERT_FALSE(events.empty());
      ASSERT_FALSE(std::holds_alternative<Rejected>(events.front()));
    }
  }
  // Rewrites journal record `seq` (1-based), a NewOrder, with one more unit.
  void alter_quantity(std::uint64_t seq) {
    std::fstream file(journal_, std::ios::in | std::ios::out | std::ios::binary);
    Bytes bytes{};
    file.seekg(static_cast<std::streamoff>((seq - 1) * sizeof(Bytes)));
    file.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    auto frame = decode(bytes).value();
    std::get<NewOrder>(frame.message).qty += 1;
    bytes = encode(frame);
    file.seekp(static_cast<std::streamoff>((seq - 1) * sizeof(Bytes)));
    file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  }
  std::filesystem::path root_, journal_, log_;
  std::uint16_t port_{};
  int status_ = 0;

 private:
  pid_t pid_ = -1;
  net::Fd output_;
};

TEST_F(ServerState, RecordsCheckpointsThatMatchAnInProcessEngine) {
  ASSERT_TRUE(start("2:prorata", "4"));
  run_script();
  stop();
  const auto log = read_state_log(log_);
  EXPECT_EQ(allocation_spec(log.allocation), "2:prorata");
  std::vector<std::uint64_t> seqs;
  for (const auto& r : log.records) seqs.push_back(r.seq);
  // One request per batch, so every multiple of 4 is exact; 14 at shutdown.
  EXPECT_EQ(seqs, (std::vector<std::uint64_t>{4, 8, 12, 14}));

  RecordingSink sink;
  MatchingEngine<RecordingSink> model(sink);
  ASSERT_TRUE(model.set_allocation(2, {Allocation::Kind::ProRata, 0}));
  const auto requests = script();
  for (std::size_t i = 0; i < requests.size(); ++i) {
    model.process(requests[i]);
    for (const auto& r : log.records) {
      if (r.seq == i + 1) {
        EXPECT_EQ(checksum(model), r.checksum) << "record " << r.seq;
      }
    }
  }
}

TEST_F(ServerState, ReplayVerifiesTheLogAndCatchesOneAlteredQuantity) {
  ASSERT_TRUE(start("2:prorata", "4"));
  run_script();
  stop();
  std::string out, err;
  ASSERT_EQ(replay({"--verify", log_, journal_}, out, err), 0) << err;
  EXPECT_NE(out.find("verified 4 state checkpoints"), std::string::npos) << out;

  alter_quantity(6);  // Order 6 rests with 10 instead of 9.
  ASSERT_EQ(replay({"--verify", log_, journal_}, out, err), 1);
  EXPECT_NE(err.find("state checksum mismatch at journal record 8"), std::string::npos) << err;

  // The canonical dumps name the difference.
  ASSERT_EQ(replay({"--state", "8", journal_, "2:prorata"}, out, err), 0) << err;
  EXPECT_NE(out.find("buy 70 #0 id=6 account=42 shown=10"), std::string::npos) << out;
}

TEST_F(ServerState, RestartReverifiesAndRefusesAnAlteredJournal) {
  ASSERT_TRUE(start("2:prorata", "4"));
  run_script();
  stop();
  // Without the snapshot, recovery replays the whole journal and checks all
  // four checkpoints on the way.
  std::filesystem::remove(journal_.string() + ".snapshot");
  ASSERT_TRUE(start("2:prorata", "4")) << read(root_ / "server.err");
  stop();
  EXPECT_EQ(read_state_log(log_).records.size(), 4U);  // Nothing new to add.

  std::filesystem::remove(journal_.string() + ".snapshot");
  alter_quantity(6);
  ASSERT_FALSE(start("2:prorata", "4"));
  EXPECT_TRUE(WIFEXITED(status_) && WEXITSTATUS(status_) == 1);
  EXPECT_NE(read(root_ / "server.err")
                .find("state checksum mismatch after recovery at journal record 8"),
            std::string::npos)
      << read(root_ / "server.err");
}

TEST_F(ServerState, RefusesToRestartWithDifferentAllocationPolicies) {
  ASSERT_TRUE(start("2:prorata", "0"));
  stop();
  // A clean shutdown of an empty server still records its (configured) state.
  RecordingSink sink;
  MatchingEngine<RecordingSink> empty(sink, 1);
  ASSERT_TRUE(empty.set_allocation(2, {Allocation::Kind::ProRata, 0}));
  EXPECT_EQ(read(log_),
            "ome-state 1 allocation=2:prorata\n" + state_line({0, checksum(empty)}) + "\n");
  ASSERT_FALSE(start("-", "0"));
  EXPECT_NE(read(root_ / "server.err").find("allocation 2:prorata was configured"),
            std::string::npos)
      << read(root_ / "server.err");
}
// P44 against a real primary: two log-shipping replicas reach the primary's
// recorded state, one of them after restarting from its own snapshot.
TEST_F(ServerState, ReplicasMatchThePrimaryAndRestartFromTheirSnapshots) {
  ASSERT_TRUE(start("2:prorata", "4"));
  run_script(0, 7);
  std::string out, err;
  const auto a = root_ / "replica-a", b = root_ / "replica-b";
  // A catches up to command 7 while the primary runs, snapshots, and exits,
  // standing in for a replica that dies after its last snapshot.
  ASSERT_EQ(replica({journal_, a, "--once"}, out, err), 0) << err;
  EXPECT_EQ(out.substr(0, 20), "applied=7 verified=1");  // Checkpoint 4.
  run_script(7, 14);
  stop();
  const auto log = read_state_log(log_);
  const auto final_sum = state_line(log.records.back()).substr(3);
  ASSERT_EQ(replica({journal_, a, "--once"}, out, err), 0) << err;
  EXPECT_NE(err.find("loaded snapshot at command 7"), std::string::npos) << err;
  EXPECT_EQ(out, "applied=14 verified=3 checksum=" + final_sum + "\n");  // 8, 12, 14.
  ASSERT_EQ(replica({journal_, b, "--once"}, out, err), 0) << err;
  EXPECT_EQ(out, "applied=14 verified=4 checksum=" + final_sum + "\n");
  // Each replica's own log lists exactly the primary checkpoints it verified.
  EXPECT_EQ(read_state_log(a / "replica.state").records, log.records);
  EXPECT_EQ(read_state_log(b / "replica.state").records, log.records);
}

TEST_F(ServerState, AReplicaStopsAtTheFirstCheckpointThatDiverges) {
  ASSERT_TRUE(start("2:prorata", "4"));
  run_script();
  stop();
  alter_quantity(6);
  std::string out, err;
  ASSERT_EQ(replica({journal_, root_ / "replica", "--once"}, out, err), 1);
  EXPECT_NE(err.find("replica state differs from the primary at command 8"), std::string::npos)
      << err;
}
}  // namespace
}  // namespace ome
