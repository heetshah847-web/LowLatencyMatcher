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
  explicit TcpRecovery(std::uint16_t port, std::string host = "127.0.0.1", int timeout_ms = 5000)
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
}  // namespace ome::md
