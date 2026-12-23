#include "ome/net/server.hpp"

#include <sys/epoll.h>

#include <chrono>
#include <iostream>
#include <unordered_map>

#include "bench/histogram.hpp"
#include "ome/net/socket.hpp"
#include "ome/persist/logger.hpp"
#include "pipeline.hpp"

namespace ome::net {
namespace {
using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaxSessions = 512;
constexpr std::size_t kMaxOutput = 16ULL * 1024 * 1024 / sizeof(Bytes);

struct Session {
  Fd socket;
  std::uint64_t id;
  bool logged_in = false;
  bool cancel_on_disconnect = false;
  std::uint64_t expected = 1;
  std::array<std::byte, kBatch * sizeof(Bytes)> input{};
  std::size_t used = 0;
  std::vector<Bytes> output;
  std::size_t sent = 0;
  std::vector<std::size_t> ends;
  Clock::time_point received{};
  std::size_t reported = 0;
  Session(Fd descriptor, std::uint64_t number) : socket(std::move(descriptor)), id(number) {}
};

class Gateway {
 public:
  explicit Gateway(const ServerConfig& config)
      : listener_(checked(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0),
                          "socket")),
        poll_(checked(epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
        pipeline_(config.shards, config.journal, config.allocation, config.wait,
                  config.stage_wait, config.risk, config.checksum_every),
        logger_(config.journal.string() + ".log") {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(config.port);
    constexpr int one = 1;
    checked(::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)),
            "reuseaddr");
    checked(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), "bind");
    checked(::listen(listener_.get(), 128), "listen");
    watch(listener_.get(), EPOLLIN, EPOLL_CTL_ADD);
    socklen_t len = sizeof(addr);
    checked(::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&addr), &len),
            "getsockname");
    logger_.log("ready");
    std::cout << "PORT " << ntohs(addr.sin_port) << "\n" << std::flush;
  }

  void run(const std::atomic_bool& stop) {
    std::array<epoll_event, 64> events{};
    while (!stop.load(std::memory_order_relaxed)) {
      int count = ::epoll_wait(poll_.get(), events.data(), events.size(), 100);
      if (count < 0 && errno == EINTR) continue;
      checked(count, "epoll_wait");
      for (int i = 0; i < count; ++i) {
        int fd = events[i].data.fd;
        if (fd == listener_.get()) {
          accept_sessions();
          continue;
        }
        auto& session = sessions_.at(fd);
        if ((events[i].events & (EPOLLERR | EPOLLHUP)) || !service(session)) {
          close_session(fd);
        }
      }
    }
    while (!sessions_.empty()) close_session(sessions_.begin()->first);
    pipeline_.checkpoint();
    logger_.log("checkpoint complete");
    std::cout << "socket_to_write_ns count=" << latency_.count()
              << " p50=" << latency_.percentile(50) << " p99=" << latency_.percentile(99)
              << "\n"
              << std::flush;
  }

 private:
  void watch(int fd, std::uint32_t flags, int action) {
    epoll_event event{};
    event.events = flags;
    event.data.fd = fd;
    checked(::epoll_ctl(poll_.get(), action, fd, &event), "epoll_ctl");
  }
  void accept_sessions() {
    for (unsigned i = 0; i < 64; ++i) {
      int fd = ::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EMFILE || errno == ENFILE)
          return;
        if (errno == EINTR || errno == ECONNABORTED) continue;
        checked(fd, "accept4");
      }
      Fd socket(fd);
      if (sessions_.size() >= kMaxSessions) continue;
      no_delay(fd);
      watch(fd, EPOLLIN, EPOLL_CTL_ADD);
      sessions_.try_emplace(fd, std::move(socket), ++next_session_);
    }
  }
  void close_session(int fd) {
    auto& s = sessions_.at(fd);
    if (s.cancel_on_disconnect) pipeline_.disconnect(s.id);
    sessions_.erase(fd);
  }

  // Limit each read to one batch. Suspend reads while a partial write is
  // outstanding so slow peers cannot cause unbounded response accumulation.
  bool service(Session& s) {
    auto fd = s.socket.get();
    if (s.output.empty()) {
      auto n = ::recv(fd, s.input.data() + s.used, s.input.size() - s.used, 0);
      if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
      if (n == 0) return false;
      s.received = Clock::now();
      s.used += n;
      if (!process_frames(s)) return false;
      if (s.output.empty()) return true;
    }
    auto bytes = std::as_bytes(std::span(s.output)).subspan(s.sent);
    auto n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (n < 0) {
      if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return false;
      n = 0;
    }
    s.sent += n;
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - s.received)
            .count();
    while (s.reported < s.ends.size() && s.ends[s.reported] <= s.sent) {
      latency_.add(elapsed);
      ++s.reported;
    }
    if (s.sent == s.output.size() * sizeof(Bytes)) {
      s.output.clear();
      s.sent = 0;
      s.ends.clear();
      s.reported = 0;
      watch(fd, EPOLLIN, EPOLL_CTL_MOD);
    } else
      watch(fd, EPOLLOUT, EPOLL_CTL_MOD);
    return true;
  }
  bool process_frames(Session& s) {
    std::size_t pending = 0;
    auto flush = [&]() {
      if (!pending) return true;
      auto jobs = std::span(jobs_).first(pending);
      pipeline_.execute(jobs, s.id);
      for (auto& job : jobs) {
        if (s.output.size() + job.output.size() > kMaxOutput) return false;
        s.output.insert(s.output.end(), job.output.begin(), job.output.end());
        s.ends.push_back(s.output.size() * sizeof(Bytes));
      }
      pending = 0;
      return true;
    };
    auto bytes = std::span(s.input).first(s.used);
    while (bytes.size() >= sizeof(Bytes)) {
      auto frame = decode(bytes.first(sizeof(Bytes)));
      bytes = bytes.subspan(sizeof(Bytes));
      if (!frame) {
        flush();
        logger_.log("discarded malformed session");
        return false;
      }
      if (frame->seq != s.expected) {
        if (!flush()) return false;
        s.output.push_back(encode({frame->seq, Rejected{0, 0, Reason::Sequence}}));
        s.output.push_back(encode({frame->seq, Heartbeat{}}));
        continue;
      }
      ++s.expected;
      if (!s.logged_in) {
        const auto* login = std::get_if<Login>(&frame->message);
        if (!login) return false;
        s.logged_in = true;
        s.cancel_on_disconnect = login->cancel_on_disconnect;
      } else if (auto request = request_of(*frame)) {
        jobs_[pending++].reset(frame->seq, *request);
        continue;
      } else if (!std::holds_alternative<Heartbeat>(frame->message)) {
        flush();
        return false;
      }
      if (!flush()) return false;
      s.output.push_back(encode({frame->seq, Heartbeat{}}));
    }
    s.used = bytes.size();
    if (s.used) std::memmove(s.input.data(), bytes.data(), s.used);
    return flush();
  }

  Fd listener_, poll_;
  Pipeline pipeline_;
  AsyncLogger logger_;
  std::unordered_map<int, Session> sessions_;
  std::uint64_t next_session_ = 0;
  std::array<Job, kBatch> jobs_{};
  Histogram latency_;
};
}  // namespace
}  // namespace ome::net
namespace ome {
void run_server(const ServerConfig& config, const std::atomic_bool& stop) {
  net::Gateway gateway(config);
  gateway.run(stop);
}
}  // namespace ome
