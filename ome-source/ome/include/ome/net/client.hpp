#pragma once
#include "ome/net/socket.hpp"
#include "ome/protocol/codec.hpp"

namespace ome {
// One writer may pipeline submit() while one reader calls receive() in order.
class Client {
 public:
  explicit Client(std::uint16_t port = 9000, bool cancel_on_disconnect = false);
  [[nodiscard]] std::uint64_t submit(const Request& request);
  [[nodiscard]] std::vector<Event> receive(std::uint64_t seq);
  [[nodiscard]] std::vector<Event> execute(const Request& request) {
    return receive(submit(request));
  }
  void ping();
  void shutdown() const;

 private:
  void send_frame(const Frame& frame) const;
  net::Fd socket_;
  std::uint64_t next_ = 1;
};
}  // namespace ome
