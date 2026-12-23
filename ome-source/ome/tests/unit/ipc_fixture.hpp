#pragma once
// Shared helpers for the shared-memory server tests.
#include <gtest/gtest.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "bench/flow.hpp"
#include "ome/core/matching_engine.hpp"
#include "ome/ipc/shm_client.hpp"
#include "ome/net/client.hpp"

namespace ome::ipc_test {
using namespace std::chrono_literals;

// A child process whose first stdout line says it is ready. Its stdout pipe
// stays open so final log lines never hit a closed pipe.
class Process {
 public:
  Process(const char* path, const std::vector<std::string>& args) {
    int fds[2]{};
    if (::pipe(fds) != 0) throw std::runtime_error("pipe");
    pid_ = ::fork();
    if (pid_ == 0) {
      ::dup2(fds[1], STDOUT_FILENO);
      ::close(fds[0]);
      ::close(fds[1]);
      std::vector<char*> argv{const_cast<char*>(path)};
      for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
      argv.push_back(nullptr);
      ::execv(path, argv.data());
      ::_exit(127);
    }
    ::close(fds[1]);
    output_ = net::Fd(fds[0]);
    pollfd desc{output_.get(), POLLIN, 0};
    std::array<char, 256> line{};
    if (::poll(&desc, 1, 15000) <= 0) throw std::runtime_error("child not ready");
    const auto n = ::read(output_.get(), line.data(), line.size() - 1);
    if (n <= 0) throw std::runtime_error("child exited early");
    first_line_.assign(line.data(), static_cast<std::size_t>(n));
  }
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;
  ~Process() {
    if (pid_ > 0) stop(SIGKILL);
  }
  // Signals and reaps the child; returns its exit code, or -signal.
  int stop(int signal = SIGTERM) {
    ::kill(pid_, signal);
    int status = 0;
    ::waitpid(pid_, &status, 0);
    pid_ = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
  }
  [[nodiscard]] const std::string& first_line() const { return first_line_; }

 private:
  pid_t pid_ = -1;
  net::Fd output_;
  std::string first_line_;
};

class ShmServer : public testing::Test {
 protected:
  void SetUp() override {
    auto path = (std::filesystem::temp_directory_path() / "ome-laneC-ipc-XXXXXX").string();
    ASSERT_NE(::mkdtemp(path.data()), nullptr);
    root_ = path;
    name_ = "/ome-laneC-" + std::to_string(::getpid()) + "-" +
            testing::UnitTest::GetInstance()->current_test_info()->name();
  }
  void TearDown() override {
    std::filesystem::remove_all(root_);
    ::shm_unlink(name_.c_str());  // in case a killed server left it behind
  }
  std::unique_ptr<Process> start_shm(const std::filesystem::path& journal,
                                     std::vector<std::string> extra = {}) {
    std::vector<std::string> args{name_, "2", journal.string()};
    args.insert(args.end(), extra.begin(), extra.end());
    auto process = std::make_unique<Process>(OME_SHM_SERVER_PATH, args);
    EXPECT_EQ(process->first_line(), "READY " + name_ + "\n");
    return process;
  }
  std::filesystem::path root_;
  std::string name_;
};

// A reproducible stream: adds, cancels, market sweeps and some modifies.
inline std::vector<Request> stream(std::size_t count, std::uint64_t seed) {
  bench::Flow flow(seed, 4);
  std::vector<Request> requests;
  NewOrder last{};
  while (requests.size() < count) {
    auto request = flow.next();
    if (auto* add = std::get_if<NewOrder>(&request); add && add->type == OrderType::Limit)
      last = *add;
    requests.push_back(request);
    if (requests.size() % 37 == 0 && last.id)
      requests.push_back(ModifyOrder{last.id, last.symbol, last.price + 1, 2, last.account});
  }
  return requests;
}

inline std::vector<std::vector<Event>> model_events(const std::vector<Request>& requests) {
  RecordingSink sink;
  MatchingEngine<RecordingSink> model(sink);
  std::vector<std::vector<Event>> out;
  for (const auto& r : requests) {
    sink.events.clear();
    model.process(r);
    out.push_back(sink.events);
  }
  return out;
}

// One thread submits everything while this one reads, as ome_loadgen does,
// so neither transport's buffers can deadlock a long pipelined stream.
template <class C>
std::vector<std::vector<Event>> pipelined(C& client, const std::vector<Request>& requests) {
  std::vector<std::uint64_t> seqs(requests.size());
  std::vector<std::vector<Event>> out(requests.size());
  std::atomic<std::size_t> sent{0};
  std::jthread writer([&] {
    for (std::size_t i = 0; i < requests.size(); ++i) {
      seqs[i] = client.submit(requests[i]);
      sent.store(i + 1, std::memory_order_release);
    }
  });
  for (std::size_t i = 0; i < requests.size(); ++i) {
    while (sent.load(std::memory_order_acquire) <= i) std::this_thread::yield();
    out[i] = client.receive(seqs[i]);
  }
  return out;
}

inline std::string file_bytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

}  // namespace ome::ipc_test
