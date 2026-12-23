#include "ome/net/client.hpp"

#include <sys/time.h>

namespace ome {
Client::Client(std::uint16_t port, bool cancel_on_disconnect)
    : socket_(net::checked(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket")) {
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  const timeval timeout{10, 0};
  for (int opt : {SO_SNDTIMEO, SO_RCVTIMEO})
    net::checked(::setsockopt(socket_.get(), SOL_SOCKET, opt, &timeout, sizeof(timeout)),
                 "timeout");
  net::checked(::connect(socket_.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
               "connect");
  net::no_delay(socket_.get());
  send_frame({next_, Login{cancel_on_disconnect}});
  if (!receive(next_++).empty()) throw std::runtime_error("login rejected");
}
void Client::shutdown() const { ::shutdown(socket_.get(), SHUT_RDWR); }
void Client::send_frame(const Frame& frame) const {
  auto packet = encode(frame);
  std::span<const std::byte> buffer = packet;
  while (!buffer.empty()) {
    auto n = ::send(socket_.get(), buffer.data(), buffer.size(), MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0)
      throw std::system_error(n == 0 ? EPIPE : errno, std::generic_category(), "send");
    buffer = buffer.subspan(n);
  }
}
std::uint64_t Client::submit(const Request& request) {
  send_frame(frame_of(next_, request));
  return next_++;
}
std::vector<Event> Client::receive(std::uint64_t seq) {
  std::vector<Event> result;
  for (;;) {
    Bytes packet{};
    std::span<std::byte> buffer = packet;
    while (!buffer.empty()) {
      auto n = ::recv(socket_.get(), buffer.data(), buffer.size(), 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0)
        throw std::system_error(n == 0 ? ECONNRESET : errno, std::generic_category(), "recv");
      buffer = buffer.subspan(n);
    }
    auto frame = decode(packet);
    if (!frame || frame->seq != seq)
      throw std::runtime_error("invalid server frame or sequence");
    if (std::holds_alternative<Heartbeat>(frame->message)) return result;
    std::visit(
        [&](const auto& msg) {
          if constexpr (std::is_constructible_v<Event, decltype(msg)>)
            result.emplace_back(msg);
          else
            throw std::runtime_error("unexpected server message");
        },
        frame->message);
  }
}
void Client::ping() {
  send_frame({next_, Heartbeat{}});
  if (!receive(next_++).empty()) throw std::runtime_error("heartbeat rejected");
}
}  // namespace ome
