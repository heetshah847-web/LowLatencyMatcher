#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ome/protocol/codec.hpp"
#include "ome/sched/wait.hpp"

namespace ome {
namespace ipc {
class ClientChannel;
}
// The shared-memory counterpart of ome::Client: same frames, same calls, one
// session. One writer may pipeline submit() while one reader calls receive()
// in order. Throws std::runtime_error if the server dies or closes the
// session.
class ShmClient {
 public:
  explicit ShmClient(const std::string& name, bool cancel_on_disconnect = false,
                     WaitPolicy wait = {WaitKind::Block, 2000, {}},
                     std::chrono::milliseconds timeout = std::chrono::seconds(10));
  ~ShmClient();
  ShmClient(const ShmClient&) = delete;
  ShmClient& operator=(const ShmClient&) = delete;

  [[nodiscard]] std::uint64_t submit(const Request& request);
  [[nodiscard]] std::vector<Event> receive(std::uint64_t seq);
  [[nodiscard]] std::vector<Event> execute(const Request& request) {
    return receive(submit(request));
  }
  void ping();
  // Raw access for byte-level comparisons: send any 64-byte frame, read the
  // next response frame.
  void send_bytes(const Bytes& frame);
  [[nodiscard]] Bytes receive_bytes();

 private:
  void send_frame(const Frame& frame) { send_bytes(encode(frame)); }
  std::unique_ptr<ipc::ClientChannel> channel_;
  WaitPolicy wait_;
  std::uint64_t next_ = 1;
};
}  // namespace ome
