#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "ome/md/recovery.hpp"
#include "ome/md/subscriber.hpp"
#include "ome/net/socket.hpp"

namespace ome::md {
// TCP recovery service on IPv4 loopback (or `host`). One thread polls the
// listening socket and every connection; each request is answered in full
// before the next is read. The handler runs on that thread and must take
// whatever lock guards the publisher.
class RecoveryServer {
 public:
  using Handler = std::function<std::vector<Buffer>(const RecoveryRequest&)>;
  RecoveryServer(std::uint16_t port, Handler handler, const std::string& host = "127.0.0.1");
  ~RecoveryServer();
  RecoveryServer(const RecoveryServer&) = delete;
  RecoveryServer& operator=(const RecoveryServer&) = delete;
  [[nodiscard]] std::uint16_t port() const { return port_; }
  [[nodiscard]] std::uint64_t requests() const { return requests_.load(); }

 private:
  void run(const std::stop_token& stop);
  net::Fd listener_;
  std::uint16_t port_{};
  Handler handler_;
  std::atomic<std::uint64_t> requests_{0};
  std::jthread thread_;
};

// RecoverySource over TCP. Connects lazily, keeps the connection, and
// reconnects after an error. A failed request returns no packets, which the
// subscriber counts as a recovery failure and retries on a later packet.
class TcpRecovery : public RecoverySource {
 public:
  explicit TcpRecovery(std::uint16_t port, std::string host = "127.0.0.1",
                       int timeout_ms = 5000)
      : host_(std::move(host)), port_(port), timeout_ms_(timeout_ms) {}
  std::vector<Buffer> request(const RecoveryRequest& r) override;
  [[nodiscard]] std::uint64_t failures() const { return failures_; }

 private:
  std::string host_;
  std::uint16_t port_;
  int timeout_ms_;
  net::Fd socket_;
  std::uint64_t failures_ = 0;
};

struct Endpoint {
  std::string host;
  std::uint16_t port{};
};
// "239.255.29.1:29001" -> {host, port}. Throws on a malformed string.
Endpoint parse_endpoint(const std::string& text);
[[nodiscard]] bool is_multicast(const std::string& host);

// Sends each datagram to every destination. Multicast destinations leave
// through `iface` with IP_MULTICAST_LOOP on, so subscribers on the same host
// receive them; TTL 0 keeps them on this host. Unicast destinations give the
// same feed where multicast is unavailable, at one send per subscriber.
class UdpSender {
 public:
  struct Options {
    std::string iface = "127.0.0.1";
    int ttl = 0;
    int sndbuf = 4 << 20;
  };
  explicit UdpSender(std::vector<Endpoint> destinations)
      : UdpSender(std::move(destinations), {}) {}
  UdpSender(std::vector<Endpoint> destinations, const Options& options);
  // Never throws, so it can run inside an engine event sink. A failed send
  // (for example a full socket buffer) counts as an error, like a lost packet.
  void send(std::span<const std::byte> bytes) noexcept;
  [[nodiscard]] std::uint64_t sent() const { return sent_; }
  [[nodiscard]] std::uint64_t errors() const { return errors_; }

 private:
  net::Fd socket_;
  std::vector<sockaddr_in> destinations_;
  std::uint64_t sent_ = 0, errors_ = 0;
};

// Receives datagrams on `host:port`. For a multicast group it binds the group
// address with SO_REUSEADDR, so several receivers on one host each get a copy,
// and joins the group on `iface`. Otherwise it binds the unicast address; port
// 0 picks a free one.
class UdpReceiver {
 public:
  UdpReceiver(const std::string& host, std::uint16_t port,
              const std::string& iface = "127.0.0.1",
              int rcvbuf = 4 << 20);
  // The next datagram, or an empty span after `timeout_ms` (0 polls once).
  // The bytes stay valid until the next call.
  std::span<const std::byte> receive(int timeout_ms);
  [[nodiscard]] std::uint16_t port() const { return port_; }
  [[nodiscard]] int fd() const { return socket_.get(); }

 private:
  net::Fd socket_;
  std::uint16_t port_{};
  Buffer buffer_ = Buffer(65536);
};
}  // namespace ome::md
