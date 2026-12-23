#include "ome/ipc/shm_client.hpp"

#include "ome/ipc/channel.hpp"

namespace ome {
namespace {
constexpr std::uint64_t kSession = 1;
}

ShmClient::ShmClient(const std::string& name, bool cancel_on_disconnect, WaitPolicy wait,
                     std::chrono::milliseconds timeout)
    : channel_(std::make_unique<ipc::ClientChannel>(name, timeout)), wait_(wait) {
  ipc::Envelope open;
  open.session = kSession;
  open.kind = ipc::Kind::Open;
  if (!channel_->requests().push(open, wait_, [&] { return channel_->server_alive(); }))
    throw std::runtime_error("shared-memory server gone");
  send_frame({next_, Login{cancel_on_disconnect}});
  if (!receive(next_++).empty()) throw std::runtime_error("login rejected");
}

ShmClient::~ShmClient() {
  ipc::Envelope close;
  close.session = kSession;
  close.kind = ipc::Kind::Close;
  // Best effort: a full ring to a live server drains; a dead one is skipped.
  (void)channel_->requests().push(close, wait_, [&] { return channel_->server_alive(); });
}

void ShmClient::send_bytes(const Bytes& frame) {
  ipc::Envelope envelope;
  envelope.session = kSession;
  envelope.kind = ipc::Kind::Data;
  envelope.frame = frame;
  if (!channel_->requests().push(envelope, wait_, [&] { return channel_->server_alive(); }))
    throw std::runtime_error("shared-memory server gone");
}

Bytes ShmClient::receive_bytes() {
  ipc::Envelope envelope;
  if (!channel_->responses().pop(envelope, wait_, [&] { return channel_->server_alive(); }))
    throw std::runtime_error("shared-memory server gone");
  if (envelope.kind == ipc::Kind::Close) throw std::runtime_error("session closed by server");
  if (envelope.kind != ipc::Kind::Data || envelope.session != kSession)
    throw std::runtime_error("unexpected shared-memory record");
  return envelope.frame;
}

std::uint64_t ShmClient::submit(const Request& request) {
  send_frame(frame_of(next_, request));
  return next_++;
}

std::vector<Event> ShmClient::receive(std::uint64_t seq) {
  std::vector<Event> result;
  for (;;) {
    auto frame = decode(receive_bytes());
    if (!frame || frame->seq != seq) throw std::runtime_error("invalid server frame or sequence");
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

void ShmClient::ping() {
  send_frame({next_, Heartbeat{}});
  if (!receive(next_++).empty()) throw std::runtime_error("heartbeat rejected");
}
}  // namespace ome
