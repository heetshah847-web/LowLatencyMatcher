#include "ome/ipc/shm_server.hpp"

#include <iostream>
#include <unordered_map>

#include "ome/ipc/channel.hpp"
#include "src/net/pipeline.hpp"

namespace ome::ipc {
namespace {

// The per-session rules mirror the TCP gateway in src/net/server.cpp: login
// first, contiguous sequence numbers, a sequence gap is rejected without
// advancing, a malformed or unexpected frame closes the session, and every
// response ends with a heartbeat echoing the request sequence.
class Matcher {
  struct Session {
    std::uint64_t id;  // unique for the life of this process
    bool logged_in = false;
    bool cancel_on_disconnect = false;
    std::uint64_t expected = 1;
  };

 public:
  explicit Matcher(const ShmServerConfig& config)
      : config_(config),
        pipeline_(config.shards, config.journal, {}, config.workers, config.stages),
        channel_(config.name, config.capacity, config.start_index) {}

  void run(const std::atomic_bool& stop) {
    std::cout << "READY " << channel_.name() << '\n' << std::flush;
    while (!stop.load(std::memory_order_relaxed)) {
      Envelope envelope;
      const bool got = channel_.requests().pop(envelope, config_.wait, [&] {
        return !stop.load(std::memory_order_relaxed) && !channel_.attach_pending() &&
               channel_.client_alive();
      });
      if (!got) {
        if (channel_.attach_pending()) {
          drop_sessions();
          channel_.accept_attach();
        } else if (!channel_.client_alive()) {
          drop_sessions();
          channel_.drop_client();
        }
        continue;
      }
      handle(envelope);
      // Take whatever else is already queued, up to one pipeline batch.
      while (pending_ < net::kBatch && channel_.requests().try_pop(envelope)) handle(envelope);
      flush();
    }
    drop_sessions();
    pipeline_.checkpoint();
  }

 private:
  void handle(const Envelope& envelope) {
    switch (envelope.kind) {
      case Kind::Open:
        flush();
        close(envelope.session, false);
        sessions_.emplace(envelope.session, Session{++next_id_});
        return;
      case Kind::Close:
        flush();
        close(envelope.session, false);
        return;
      case Kind::Data:
        break;
      default:
        return;
    }
    auto it = sessions_.find(envelope.session);
    if (it == sessions_.end()) return;
    if (pending_ && pending_session_ != envelope.session) flush();
    auto& s = it->second;
    auto frame = decode(envelope.frame);
    if (!frame) {
      flush();
      close(envelope.session, true);
      return;
    }
    if (frame->seq != s.expected) {
      flush();
      reply(envelope.session, encode({frame->seq, Rejected{0, 0, Reason::Sequence}}));
      reply(envelope.session, encode({frame->seq, Heartbeat{}}));
      return;
    }
    ++s.expected;
    if (!s.logged_in) {
      const auto* login = std::get_if<Login>(&frame->message);
      if (!login) {
        close(envelope.session, true);
        return;
      }
      s.logged_in = true;
      s.cancel_on_disconnect = login->cancel_on_disconnect;
    } else if (auto request = request_of(*frame)) {
      jobs_[pending_++].reset(frame->seq, *request);
      pending_session_ = envelope.session;
      if (pending_ == net::kBatch) flush();
      return;
    } else if (!std::holds_alternative<Heartbeat>(frame->message)) {
      flush();
      close(envelope.session, true);
      return;
    }
    flush();
    reply(envelope.session, encode({frame->seq, Heartbeat{}}));
  }

  void flush() {
    if (!pending_) return;
    auto jobs = std::span(jobs_).first(pending_);
    pending_ = 0;
    const auto it = sessions_.find(pending_session_);
    pipeline_.execute(jobs, it->second.id);
    for (auto& job : jobs)
      for (const auto& bytes : job.output) reply(pending_session_, bytes);
  }

  // A dead client cannot read: drop the reply, its sessions go at detach.
  void reply(std::uint64_t session, const Bytes& bytes) {
    Envelope out;
    out.session = session;
    out.kind = Kind::Data;
    out.frame = bytes;
    channel_.responses().push(out, config_.wait, [&] { return channel_.client_alive(); });
  }

  void close(std::uint64_t session, bool tell_client) {
    auto it = sessions_.find(session);
    if (it == sessions_.end()) return;
    if (it->second.cancel_on_disconnect) pipeline_.disconnect(it->second.id);
    sessions_.erase(it);
    if (tell_client) {
      Envelope out;
      out.session = session;
      out.kind = Kind::Close;
      channel_.responses().push(out, config_.wait, [&] { return channel_.client_alive(); });
    }
  }

  // The client went away or was replaced: its sessions end as if every TCP
  // connection had dropped.
  void drop_sessions() {
    flush();
    for (auto& [key, s] : sessions_)
      if (s.cancel_on_disconnect) pipeline_.disconnect(s.id);
    sessions_.clear();
  }

  const ShmServerConfig& config_;
  net::Pipeline pipeline_;
  ServerChannel channel_;
  std::unordered_map<std::uint64_t, Session> sessions_;
  std::uint64_t next_id_ = 0;
  std::array<net::Job, net::kBatch> jobs_{};
  std::size_t pending_ = 0;
  std::uint64_t pending_session_ = 0;
};
}  // namespace
}  // namespace ome::ipc

namespace ome {
void run_shm_server(const ShmServerConfig& config, const std::atomic_bool& stop) {
  ipc::Matcher matcher(config);
  matcher.run(stop);
}
}  // namespace ome
