#include "ome/net/fix_gateway.hpp"

#include <sys/epoll.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <map>
#include <set>
#include <unordered_map>

#include "ome/net/client.hpp"
#include "ome/net/socket.hpp"
#include "ome/protocol/fix_orders.hpp"
#include "ome/protocol/fix_session.hpp"
#include "ome/protocol/fix_store.hpp"

namespace ome::net {
namespace {
using Steady = std::chrono::steady_clock;
constexpr std::size_t kMaxConnections = 256;
constexpr std::size_t kMaxOutput = 16U << 20;
constexpr std::size_t kReadChunk = 64U << 10;

struct Connection {
  Fd socket;
  std::string input, output;
  std::string comp;  // Counterparty CompID once a session is bound.
  explicit Connection(Fd fd) : socket(std::move(fd)) {}
};

class FixGateway {
 public:
  explicit FixGateway(const FixGatewayConfig& config)
      : config_(config),
        listener_(checked(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0),
                          "socket")),
        poll_(checked(epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
        engine_(config.engine_port),
        router_([this](const Request& r) { return engine_.execute(r); }, fix::kGatewayIdBase,
                "E" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count()) +
                    "-"),
        log_(config.state / "router.log",
             [this](std::string_view record) { return router_.restore(record); }) {
    router_.set_persist([this](const std::string& record) { log_.append(record); });
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(config.port);
    constexpr int one = 1;
    checked(::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)),
            "reuseaddr");
    checked(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), "bind");
    checked(::listen(listener_.get(), 64), "listen");
    watch(listener_.get(), EPOLLIN, EPOLL_CTL_ADD);
    socklen_t len = sizeof(addr);
    checked(::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&addr), &len),
            "getsockname");
    std::cout << "FIX_PORT " << ntohs(addr.sin_port) << "\n" << std::flush;
  }

  void run(const std::atomic_bool& stop) {
    std::array<epoll_event, 64> events{};
    while (!stop.load(std::memory_order_relaxed)) {
      const int count = ::epoll_wait(poll_.get(), events.data(), events.size(), 100);
      if (count < 0 && errno == EINTR) continue;
      checked(count, "epoll_wait");
      for (int i = 0; i < count; ++i) {
        const int fd = events[i].data.fd;
        if (fd == listener_.get()) {
          accept_connections();
          continue;
        }
        auto it = connections_.find(fd);
        if (it == connections_.end()) continue;
        bool keep = !(events[i].events & EPOLLERR);
        if (keep && (events[i].events & (EPOLLIN | EPOLLHUP))) keep = read(it->second);
        if (keep) keep = flush(it->second);
        if (!keep) close(fd);
      }
      tick();
    }
    const auto now = Steady::now();
    for (auto& [fd, c] : connections_)
      if (auto* s = session_of(c); s && s->logged_on()) {
        c.output += s->logout("gateway shutting down", now);
        flush(c);
      }
    while (!connections_.empty()) close(connections_.begin()->first);
  }

 private:
  void watch(int fd, std::uint32_t flags, int action) {
    epoll_event event{};
    event.events = flags;
    event.data.fd = fd;
    checked(::epoll_ctl(poll_.get(), action, fd, &event), "epoll_ctl");
  }
  void accept_connections() {
    for (;;) {
      const int fd = ::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR || errno == ECONNABORTED) continue;
        return;  // EAGAIN, or out of descriptors: try again on the next event.
      }
      Fd socket(fd);
      if (connections_.size() >= kMaxConnections) continue;
      no_delay(fd);
      watch(fd, EPOLLIN, EPOLL_CTL_ADD);
      connections_.try_emplace(fd, std::move(socket));
    }
  }
  void close(int fd) {
    auto it = connections_.find(fd);
    if (it == connections_.end()) return;
    if (auto* s = session_of(it->second)) {
      s->disconnected();
      bound_.erase(it->second.comp);
    }
    connections_.erase(it);  // Closing the descriptor also removes it from epoll.
  }
  fix::Session* session_of(const Connection& c) {
    if (c.comp.empty()) return nullptr;
    auto it = sessions_.find(c.comp);
    return it == sessions_.end() ? nullptr : &it->second;
  }
  fix::Session& session_for(const std::string& comp) {
    auto it = sessions_.find(comp);
    if (it == sessions_.end()) {
      auto store = std::make_unique<fix::FileStore>(config_.state / "sessions" / (comp + ".log"));
      it = sessions_
               .try_emplace(comp, fix::SessionConfig{config_.comp_id, comp}, std::move(store))
               .first;
    }
    return it->second;
  }
  // CompIDs name files: keep them to a safe alphabet.
  static bool safe_comp(std::string_view comp) {
    return !comp.empty() && comp.size() <= 32 && std::ranges::all_of(comp, [](char c) {
      return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
             c == '_' || c == '-';
    });
  }

  bool read(Connection& c) {
    char buffer[kReadChunk];
    for (;;) {
      const auto n = ::recv(c.socket.get(), buffer, sizeof(buffer), 0);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        return false;
      }
      if (n == 0) return false;
      c.input.append(buffer, static_cast<std::size_t>(n));
      if (!process(c)) return false;
      if (static_cast<std::size_t>(n) < sizeof(buffer)) break;
    }
    return true;
  }
  // Parses and handles every complete message in the input buffer.
  bool process(Connection& c) {
    std::string_view rest = c.input;
    bool keep = true;
    while (keep) {
      auto parsed = fix::parse(rest);
      if (parsed.status == fix::Status::Incomplete) break;
      rest.remove_prefix(parsed.consumed);
      if (parsed.status == fix::Status::Garbled) continue;  // Ignored, per FIX.
      keep = handle(c, parsed.message);
    }
    c.input.erase(0, c.input.size() - rest.size());
    return keep;
  }
  bool handle(Connection& c, const fix::Message& m) {
    const auto now = Steady::now();
    if (c.comp.empty()) {
      // The first message picks the session. One connection per session.
      const auto comp = std::string(m.get(fix::tag::SenderCompID).value_or(""));
      if (m.type() != fix::msg::Logon || !safe_comp(comp) || bound_.contains(comp)) return false;
      c.comp = comp;
      bound_.insert(comp);
    }
    auto& session = session_for(c.comp);
    auto result = session.on_message(m, now);
    for (auto& wire : result.out) c.output += wire;
    for (const auto& app : result.app)
      for (auto& [comp, message] : router_.on_message(c.comp, app)) deliver(comp, message, now);
    if (c.output.size() > kMaxOutput) return false;
    if (result.disconnect) {
      flush(c);
      return false;
    }
    return true;
  }
  // Sends to a session's connection, or only stores it if the counterparty is
  // away: it will ask for the gap when it logs on again.
  void deliver(const std::string& comp, fix::Message message, Steady::time_point now) {
    auto wire = session_for(comp).send(std::move(message), now);
    for (auto& [fd, c] : connections_)
      if (c.comp == comp) {
        c.output += wire;
        if (!flush(c)) pending_close_.push_back(fd);
      }
  }
  bool flush(Connection& c) {
    while (!c.output.empty()) {
      const auto n = ::send(c.socket.get(), c.output.data(), c.output.size(), MSG_NOSIGNAL);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        return false;
      }
      c.output.erase(0, static_cast<std::size_t>(n));
    }
    if (c.output.size() > kMaxOutput) return false;
    watch(c.socket.get(), c.output.empty() ? EPOLLIN : EPOLLIN | EPOLLOUT, EPOLL_CTL_MOD);
    return true;
  }
  void tick() {
    const auto now = Steady::now();
    for (auto& [fd, c] : connections_) {
      auto* s = session_of(c);
      if (!s) continue;
      auto result = s->on_timer(now);
      for (auto& wire : result.out) c.output += wire;
      if (!flush(c) || result.disconnect) pending_close_.push_back(fd);
    }
    for (int fd : pending_close_) close(fd);
    pending_close_.clear();
  }

  FixGatewayConfig config_;
  Fd listener_, poll_;
  Client engine_;
  fix::OrderRouter router_;
  fix::RecordLog log_;
  std::unordered_map<int, Connection> connections_;
  std::map<std::string, fix::Session> sessions_;
  std::set<std::string> bound_;
  std::vector<int> pending_close_;
};
}  // namespace
}  // namespace ome::net

namespace ome {
void run_fix_gateway(const FixGatewayConfig& config, const std::atomic_bool& stop) {
  net::FixGateway gateway(config);
  gateway.run(stop);
}
}  // namespace ome
