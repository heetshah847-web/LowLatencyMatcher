#include "ome/md/net.hpp"

#include <arpa/inet.h>
#include <poll.h>

#include <cstring>
#include <stdexcept>

namespace ome::md {
namespace {
sockaddr_in address(const std::string& host, std::uint16_t port) {
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1)
    throw std::invalid_argument("not an IPv4 address: " + host);
  return addr;
}
// Blocking full transfers; false on error, timeout or peer close.
bool write_all(int fd, std::span<const std::byte> bytes) {
  while (!bytes.empty()) {
    const auto n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    bytes = bytes.subspan(static_cast<std::size_t>(n));
  }
  return true;
}
bool read_all(int fd, std::span<std::byte> bytes) {
  while (!bytes.empty()) {
    const auto n = ::recv(fd, bytes.data(), bytes.size(), 0);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      return false;
    }
    bytes = bytes.subspan(static_cast<std::size_t>(n));
  }
  return true;
}
void set_timeout(int fd, int timeout_ms) {
  timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
  net::checked(::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)), "SO_RCVTIMEO");
  net::checked(::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)), "SO_SNDTIMEO");
}
bool write_frame(int fd, std::span<const std::byte> packet) {
  std::array<std::byte, 4> length{};
  auto n = wire::little(static_cast<std::uint32_t>(packet.size()));
  std::memcpy(length.data(), &n, 4);
  return write_all(fd, length) && write_all(fd, packet);
}
}  // namespace

RecoveryServer::RecoveryServer(std::uint16_t port, Handler handler, const std::string& host)
    : listener_(net::checked(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket")),
      handler_(std::move(handler)) {
  constexpr int one = 1;
  net::checked(::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)),
               "SO_REUSEADDR");
  auto addr = address(host, port);
  net::checked(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
               "bind");
  net::checked(::listen(listener_.get(), 16), "listen");
  socklen_t size = sizeof(addr);
  net::checked(::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&addr), &size),
               "getsockname");
  port_ = ntohs(addr.sin_port);
  thread_ = std::jthread([this](const std::stop_token& stop) { run(stop); });
}
RecoveryServer::~RecoveryServer() {
  thread_.request_stop();
  if (thread_.joinable()) thread_.join();
}

void RecoveryServer::run(const std::stop_token& stop) {
  std::vector<net::Fd> clients;
  std::vector<pollfd> fds;
  while (!stop.stop_requested()) {
    fds.assign(1, {listener_.get(), POLLIN, 0});
    for (const auto& c : clients) fds.push_back({c.get(), POLLIN, 0});
    if (::poll(fds.data(), fds.size(), 50) <= 0) continue;
    std::vector<bool> closed(clients.size(), false);
    for (std::size_t i = 0; i < clients.size(); ++i) {
      if (!fds[i + 1].revents) continue;
      std::array<std::byte, kRequestSize> bytes{};
      const int fd = clients[i].get();
      auto request = read_all(fd, bytes) ? decode_request(bytes) : std::nullopt;
      if (!request) {
        closed[i] = true;
        continue;
      }
      ++requests_;
      bool ok = true;
      for (const auto& packet : handler_(*request)) ok = ok && write_frame(fd, packet);
      if (!ok || !write_frame(fd, {})) closed[i] = true;
    }
    for (std::size_t i = clients.size(); i-- > 0;)
      if (closed[i]) clients.erase(clients.begin() + static_cast<std::ptrdiff_t>(i));
    if (fds[0].revents & POLLIN) {
      net::Fd client(::accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC));
      if (client.get() >= 0) {
        set_timeout(client.get(), 2000);
        net::no_delay(client.get());
        clients.push_back(std::move(client));
      }
    }
  }
}

std::vector<Buffer> TcpRecovery::request(const RecoveryRequest& r) {
  std::vector<Buffer> packets;
  auto fail = [&] {
    ++failures_;
    socket_ = net::Fd{};
    return std::vector<Buffer>{};
  };
  if (socket_.get() < 0) {
    net::Fd s(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (s.get() < 0) return fail();
    auto addr = address(host_, port_);
    set_timeout(s.get(), timeout_ms_);
    if (::connect(s.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0)
      return fail();
    net::no_delay(s.get());
    socket_ = std::move(s);
  }
  const auto bytes = encode(r);
  if (!write_all(socket_.get(), bytes)) return fail();
  for (;;) {
    std::array<std::byte, 4> prefix{};
    if (!read_all(socket_.get(), prefix)) return fail();
    std::uint32_t length{};
    std::memcpy(&length, prefix.data(), 4);
    length = wire::little(length);
    if (!length) return packets;
    if (length > 65536) return fail();
    Buffer packet(length);
    if (!read_all(socket_.get(), packet)) return fail();
    packets.push_back(std::move(packet));
  }
}

Endpoint parse_endpoint(const std::string& text) {
  const auto colon = text.rfind(':');
  if (colon == std::string::npos || colon == 0)
    throw std::invalid_argument("expected HOST:PORT");
  const auto port = std::stoul(text.substr(colon + 1));
  if (port > 65535) throw std::invalid_argument("port out of range");
  Endpoint e{text.substr(0, colon), static_cast<std::uint16_t>(port)};
  address(e.host, e.port);  // Validates the host.
  return e;
}
bool is_multicast(const std::string& host) {
  in_addr a{};
  return ::inet_pton(AF_INET, host.c_str(), &a) == 1 && IN_MULTICAST(ntohl(a.s_addr));
}

UdpSender::UdpSender(std::vector<Endpoint> destinations, const Options& options)
    : socket_(net::checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "socket")) {
  const int fd = socket_.get();
  if (options.sndbuf > 0)
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &options.sndbuf, sizeof(options.sndbuf));
  bool multicast = false;
  for (const auto& d : destinations) {
    destinations_.push_back(address(d.host, d.port));
    multicast = multicast || is_multicast(d.host);
  }
  if (multicast) {
    const auto iface = address(options.iface, 0).sin_addr;
    const unsigned char loop = 1;
    const auto ttl = static_cast<unsigned char>(options.ttl);
    net::checked(::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof(iface)),
                 "IP_MULTICAST_IF");
    net::checked(::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop)),
                 "IP_MULTICAST_LOOP");
    net::checked(::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)),
                 "IP_MULTICAST_TTL");
  }
}
void UdpSender::send(std::span<const std::byte> bytes) noexcept {
  for (const auto& d : destinations_) {
    const auto n = ::sendto(socket_.get(), bytes.data(), bytes.size(), 0,
                            reinterpret_cast<const sockaddr*>(&d), sizeof(d));
    if (n == static_cast<ssize_t>(bytes.size()))
      ++sent_;
    else
      ++errors_;
  }
}

UdpReceiver::UdpReceiver(const std::string& host, std::uint16_t port, const std::string& iface,
                         int rcvbuf)
    : socket_(net::checked(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), "socket")) {
  const int fd = socket_.get();
  constexpr int one = 1;
  if (rcvbuf > 0) ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
  auto addr = address(host, port);
  const bool multicast = is_multicast(host);
  if (multicast)
    net::checked(::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)),
                 "SO_REUSEADDR");
  net::checked(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)), "bind");
  if (multicast) {
    ip_mreq join{};
    join.imr_multiaddr = addr.sin_addr;
    join.imr_interface = address(iface, 0).sin_addr;
    net::checked(::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &join, sizeof(join)),
                 "IP_ADD_MEMBERSHIP");
  }
  socklen_t size = sizeof(addr);
  net::checked(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &size), "getsockname");
  port_ = ntohs(addr.sin_port);
}
std::span<const std::byte> UdpReceiver::receive(int timeout_ms) {
  pollfd desc{socket_.get(), POLLIN, 0};
  if (::poll(&desc, 1, timeout_ms) <= 0) return {};
  const auto n = ::recv(socket_.get(), buffer_.data(), buffer_.size(), MSG_DONTWAIT);
  if (n <= 0) return {};
  return std::span(buffer_).first(static_cast<std::size_t>(n));
}
}  // namespace ome::md
