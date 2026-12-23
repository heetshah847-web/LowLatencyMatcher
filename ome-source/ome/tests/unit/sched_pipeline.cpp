#include <gtest/gtest.h>
#include <poll.h>
#include <sys/wait.h>

#include <array>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <thread>

#include "bench/flow.hpp"
#include "ome/core/matching_engine.hpp"
#include "ome/net/client.hpp"
#include "src/net/pipeline.hpp"

namespace ome {
namespace {
using namespace std::chrono_literals;

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    auto name = (std::filesystem::temp_directory_path() / "ome-laneC-sched-XXXXXX").string();
    if (!::mkdtemp(name.data())) throw std::runtime_error("mkdtemp");
    path = name;
  }
  ~TempDir() { std::filesystem::remove_all(path); }
};

class PipelinePolicy : public testing::TestWithParam<const char*> {};

// Every policy must give exactly the events of one engine running the same
// stream, across batch sizes from 1 to 64 and idle gaps that put the
// adaptive and blocking workers to sleep. "W/S" sets worker and stage waits.
TEST_P(PipelinePolicy, MatchesSingleEngineAcrossIdleGaps) {
  const std::string_view param = GetParam();
  const auto slash = param.find('/');
  const auto policy = *parse_wait(param.substr(0, slash));
  const auto stages =
      slash == std::string_view::npos ? net::kBlockingStages : *parse_wait(param.substr(slash + 1));
  TempDir dir;
  RecordingSink expected;
  MatchingEngine<RecordingSink> model(expected);
  bench::Flow flow(7, 4);
  std::array<net::Job, net::kBatch> jobs;
  {
    net::Pipeline pipeline(3, dir.path / "orders", {}, policy, stages);
    std::uint64_t seq = 0;
    for (unsigned round = 0; round < 400; ++round) {
      const std::size_t size = 1 + (round * 37) % net::kBatch;
      for (std::size_t i = 0; i < size; ++i) jobs[i].reset(++seq, flow.next());
      pipeline.execute(std::span(jobs).first(size), 1);
      for (std::size_t i = 0; i < size; ++i) {
        expected.events.clear();
        model.process(jobs[i].request);
        ASSERT_EQ(jobs[i].events, expected.events) << "request " << jobs[i].seq;
        ASSERT_EQ(jobs[i].output.size(), expected.events.size() + 1);
      }
      if (round % 50 == 0) std::this_thread::sleep_for(3ms);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Policies, PipelinePolicy,
                         testing::Values("spin", "adaptive", "block", "block:256", "spin/spin",
                                         "adaptive/adaptive:0:20", "block:64/block:64"),
                         [](const auto& info) {
                           std::string name = info.param;
                           for (auto& c : name)
                             if (c == ':' || c == '/') c = '_';
                           return name;
                         });

struct Launched {
  pid_t pid = -1;
  int port = 0;
  net::Fd output{-1};  // kept open: the server prints a final line on exit
};

// Starts ome_server on an ephemeral port with one or two extra arguments.
Launched launch(const std::filesystem::path& journal, const char* wait,
                const char* stages = nullptr) {
  int fds[2]{};
  if (::pipe(fds) != 0) return {};
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::dup2(fds[1], STDOUT_FILENO);
    ::close(fds[0]);
    ::close(fds[1]);
    ::execl(OME_SERVER_PATH, OME_SERVER_PATH, "0", "2", journal.c_str(), wait, stages,
            static_cast<char*>(nullptr));
    ::_exit(127);
  }
  ::close(fds[1]);
  net::Fd reader(fds[0]);
  pollfd desc{reader.get(), POLLIN, 0};
  std::array<char, 128> line{};
  if (::poll(&desc, 1, 15000) <= 0) return {pid, 0, net::Fd{}};
  auto n = ::read(reader.get(), line.data(), line.size() - 1);
  if (n <= 0 || !std::string_view(line.data(), n).starts_with("PORT "))
    return {pid, 0, net::Fd{}};
  return {pid, std::stoi(line.data() + 5), std::move(reader)};
}

int stop(pid_t pid, int signal = SIGTERM) {
  ::kill(pid, signal);
  int status = 0;
  ::waitpid(pid, &status, 0);
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

TEST(ServerWaitOption, BlockingServerMatchesModel) {
  TempDir dir;
  auto [pid, port, output] = launch(dir.path / "orders", "--wait=block", "--stage-wait=block:64");
  ASSERT_GT(pid, 0);
  ASSERT_GT(port, 0);
  {
    RecordingSink expected;
    MatchingEngine<RecordingSink> model(expected);
    bench::Flow flow(11, 4);
    Client client(static_cast<std::uint16_t>(port));
    for (int i = 0; i < 300; ++i) {
      auto request = flow.next();
      expected.events.clear();
      model.process(request);
      EXPECT_EQ(client.execute(request), expected.events);
      if (i % 100 == 0) std::this_thread::sleep_for(5ms);
    }
  }
  EXPECT_EQ(stop(pid), 0);
}

TEST(ServerWaitOption, RejectsUnknownPolicy) {
  TempDir dir;
  auto [pid, port, output] = launch(dir.path / "orders", "--wait=nap");
  ASSERT_GT(pid, 0);
  EXPECT_EQ(port, 0);
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 1);
}
}  // namespace
}  // namespace ome
