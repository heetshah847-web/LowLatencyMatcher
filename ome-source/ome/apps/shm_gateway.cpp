// The gateway half of a split deployment: accepts TCP sessions exactly like
// ome_server and relays their 64-byte frames, unparsed, to an
// ome_shm_server matcher over shared memory.
//
//   ome_shm_gateway PORT /NAME [--wait=P]
//
// One thread reads sockets and writes the request ring; another reads the
// response ring and writes sockets. A response for a slow TCP reader blocks
// the response thread (5 s send timeout, then that session is dropped), so
// unlike ome_server one slow client can delay others.
#include <poll.h>
#include <sys/epoll.h>

#include <array>
#include <atomic>
#include <csignal>
#include <cstring>
#include <iostream>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

#include "ome/ipc/channel.hpp"
#include "ome/net/socket.hpp"

namespace {
using ome::ipc::Envelope;
using ome::ipc::Kind;
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true, std::memory_order_relaxed); }

struct Connection {
  ome::net::Fd socket;
  std::uint64_t session;
  std::array<std::byte, 64 * 64> input{};
  std::size_t used = 0;
};

class Gateway {
 public:
  Gateway(std::uint16_t port, const std::string& name, ome::WaitPolicy wait)
      : channel_(name),
        wait_(wait),
        listener_(ome::net::checked(
            ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), "socket")),
        poll_(ome::net::checked(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1")) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    constexpr int one = 1;
    ome::net::checked(
        ::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)), "reuseaddr");
    ome::net::checked(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
                      "bind");
    ome::net::checked(::listen(listener_.get(), 128), "listen");
    watch(listener_.get());
    socklen_t len = sizeof(addr);
    ome::net::checked(
        ::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&addr), &len), "getsockname");
    std::cout << "PORT " << ntohs(addr.sin_port) << '\n' << std::flush;
  }

  void run() {
    std::jthread responder([this] { respond(); });
    std::array<epoll_event, 64> events{};
    while (!stop.load(std::memory_order_relaxed) && channel_.server_alive()) {
      const int count = ::epoll_wait(poll_.get(), events.data(), events.size(), 100);
      if (count < 0 && errno == EINTR) continue;
      ome::net::checked(count, "epoll_wait");
      for (int i = 0; i < count; ++i) {
        const int fd = events[i].data.fd;
        if (fd == listener_.get())
          accept_all();
        else if (!relay(fd))
          drop(fd);
      }
    }
    stop.store(true, std::memory_order_relaxed);
    responder.join();
    while (!connections_.empty()) drop(connections_.begin()->first);
  }

 private:
  void watch(int fd) {
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = fd;
    ome::net::checked(::epoll_ctl(poll_.get(), EPOLL_CTL_ADD, fd, &event), "epoll_ctl");
  }
  bool send_envelope(const Envelope& envelope) {
    return channel_.requests().push(envelope, wait_, [this] { return channel_.server_alive(); });
  }
  void accept_all() {
    for (;;) {
      const int fd = ::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) return;
      ome::net::no_delay(fd);
      Envelope open;
      open.session = ++next_session_;
      open.kind = Kind::Open;
      {
        std::lock_guard lock(mutex_);
        connections_.try_emplace(fd, Connection{ome::net::Fd(fd), open.session});
        sessions_[open.session] = fd;
      }
      watch(fd);
      send_envelope(open);
    }
  }
  // Forward every complete frame; keep a partial one for the next read.
  bool relay(int fd) {
    auto& c = connections_.at(fd);
    const auto n = ::recv(fd, c.input.data() + c.used, c.input.size() - c.used, 0);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    if (n == 0) return false;
    c.used += static_cast<std::size_t>(n);
    std::size_t offset = 0;
    Envelope data;
    data.session = c.session;
    data.kind = Kind::Data;
    for (; c.used - offset >= data.frame.size(); offset += data.frame.size()) {
      std::memcpy(data.frame.data(), c.input.data() + offset, data.frame.size());
      if (!send_envelope(data)) return false;
    }
    c.used -= offset;
    if (c.used) std::memmove(c.input.data(), c.input.data() + offset, c.used);
    return true;
  }
  void drop(int fd) {
    std::uint64_t session = 0;
    {
      std::lock_guard lock(mutex_);
      auto it = connections_.find(fd);
      if (it == connections_.end()) return;
      session = it->second.session;
      sessions_.erase(session);
      connections_.erase(it);  // closes the socket
    }
    Envelope close;
    close.session = session;
    close.kind = Kind::Close;
    send_envelope(close);
  }

  void respond() {
    Envelope envelope;
    auto running = [this] {
      return !stop.load(std::memory_order_relaxed) && channel_.server_alive();
    };
    while (channel_.responses().pop(envelope, wait_, running)) {
      std::lock_guard lock(mutex_);
      auto it = sessions_.find(envelope.session);
      if (it == sessions_.end()) continue;  // already disconnected
      const int fd = it->second;
      if (envelope.kind == Kind::Close || !send_all(fd, envelope.frame))
        ::shutdown(fd, SHUT_RDWR);  // the reader sees EOF and cleans up
    }
    stop.store(true, std::memory_order_relaxed);
  }
  static bool send_all(int fd, std::span<const std::byte> bytes) {
    while (!bytes.empty()) {
      const auto n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
      if (n > 0) {
        bytes = bytes.subspan(static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        pollfd desc{fd, POLLOUT, 0};
        if (::poll(&desc, 1, 5000) > 0) continue;
      }
      return false;
    }
    return true;
  }

  ome::ipc::ClientChannel channel_;
  ome::WaitPolicy wait_;
  ome::net::Fd listener_, poll_;
  std::mutex mutex_;  // guards the maps against the response thread
  std::unordered_map<int, Connection> connections_;
  std::unordered_map<std::uint64_t, int> sessions_;
  std::uint64_t next_session_ = 0;
};
}  // namespace

int main(int argc, char** argv) try {
  ome::WaitPolicy wait{ome::WaitKind::Block, 2000, {}};
  if (argc == 4 && std::string_view(argv[3]).starts_with("--wait=")) {
    auto parsed = ome::parse_wait(std::string_view(argv[3]).substr(7));
    if (!parsed) throw std::invalid_argument("wait: use spin, adaptive or block[:SPINS]");
    wait = *parsed;
  } else if (argc != 3) {
    throw std::invalid_argument("usage: ome_shm_gateway PORT /NAME [--wait=P]");
  }
  const auto port = std::stoi(argv[1]);
  if (port < 0 || port > 65535) throw std::invalid_argument("bad port");
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  Gateway gateway(static_cast<std::uint16_t>(port), argv[2], wait);
  gateway.run();
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
