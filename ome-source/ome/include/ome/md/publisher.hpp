#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

#include "ome/md/book.hpp"
#include "ome/md/packet.hpp"

namespace ome::md {
struct PublisherStats {
  std::uint64_t messages = 0, packets = 0, heartbeats = 0, bytes = 0;
};

// Turns engine events into a sequenced packet stream. It satisfies EventSink,
// so a MatchingEngine can publish into it directly: BookUpdate becomes a
// LevelUpdate and Fill a Trade; the other events are private to the order
// owner and are not published. Messages collect in one packet until it is
// full or flush() is called (normally once per engine request or batch).
//
// The publisher also keeps what recovery needs: its own LevelBook for
// snapshots and the last `history` messages for retransmission. It is not
// thread-safe; a recovery thread must share the caller's lock.
class Publisher {
 public:
  using Send = std::function<void(std::span<const std::byte>)>;
  Publisher(std::uint32_t session, Send send, std::size_t history = 1 << 16,
            std::size_t mtu = kDefaultMtu)
      : session_(session),
        send_(std::move(send)),
        history_(history),
        mtu_(mtu),
        builder_(mtu) {
    if (!history) throw std::invalid_argument("history must be positive");
  }

  void on(const BookUpdate& u) { publish(level_of(u)); }
  void on(const Fill& f) { publish(trade_of(f)); }
  template <class T>
  void on(const T&) {}

  void publish(const Message& m) {
    if (builder_.count() && !builder_.add(m)) flush();
    if (!builder_.count()) {
      builder_.start({kVersion, 0, 0, session_, next_});
      builder_.add(m);
    }
    if (auto* level = std::get_if<LevelUpdate>(&m)) book_.apply(*level);
    history_[next_ % history_.size()] = m;
    ++next_;
    ++stats_.messages;
  }
  void flush() {
    if (!builder_.count()) return;
    emit(builder_.finish());
    builder_.start({kVersion, 0, 0, session_, next_});
  }
  // Flushes, then sends an empty packet carrying the next sequence so that a
  // subscriber which lost the tail of the stream notices.
  void heartbeat() {
    flush();
    const Header h{kVersion, 0, 0, session_, next_};
    const auto bytes = encode(h, {});
    ++stats_.heartbeats;
    emit(bytes);
  }

  // Sequence of the last published message (0 before the first).
  [[nodiscard]] std::uint64_t last_seq() const { return next_ - 1; }
  // Oldest sequence still retransmittable.
  [[nodiscard]] std::uint64_t oldest() const {
    return next_ > history_.size() ? next_ - history_.size() : 1;
  }
  [[nodiscard]] std::uint32_t session() const { return session_; }
  [[nodiscard]] const LevelBook& book() const { return book_; }
  [[nodiscard]] const PublisherStats& stats() const { return stats_; }

  // Incremental packets for [from, from + count), with their original
  // sequence numbers. Returns nothing if `from` has left the history, so the
  // caller falls back to a snapshot; truncates a range past the last message.
  [[nodiscard]] std::vector<Buffer> retransmit(std::uint64_t from, std::uint64_t count) const {
    std::vector<Buffer> out;
    if (from < oldest() || from >= next_) return out;
    const auto end = std::min(next_, from + count);
    PacketBuilder builder(mtu_);
    builder.start({kVersion, 0, 0, session_, from});
    for (auto seq = from; seq < end; ++seq) {
      const auto& m = history_[seq % history_.size()];
      if (!builder.add(m)) {
        auto bytes = builder.finish();
        out.emplace_back(bytes.begin(), bytes.end());
        builder.start({kVersion, 0, 0, session_, seq});
        builder.add(m);
      }
    }
    auto bytes = builder.finish();
    out.emplace_back(bytes.begin(), bytes.end());
    return out;
  }
  // The whole LevelBook as of last_seq(), split into MTU-sized packets. Each
  // packet carries the snapshot flag and last_seq(); the final one also
  // carries kLastSnapshot. An empty book is one empty final packet.
  [[nodiscard]] std::vector<Buffer> snapshot() const {
    std::vector<Buffer> out;
    PacketBuilder builder(mtu_);
    const Header h{kVersion, kSnapshot, 0, session_, last_seq()};
    builder.start(h);
    for (const auto& level : book_.levels()) {
      if (!builder.add(level)) {
        auto bytes = builder.finish();
        out.emplace_back(bytes.begin(), bytes.end());
        builder.start(h);
        builder.add(level);
      }
    }
    builder.header().flags |= kLastSnapshot;
    auto bytes = builder.finish();
    out.emplace_back(bytes.begin(), bytes.end());
    return out;
  }

 private:
  void emit(std::span<const std::byte> bytes) {
    ++stats_.packets;
    stats_.bytes += bytes.size();
    send_(bytes);
  }
  std::uint32_t session_;
  Send send_;
  std::vector<Message> history_;
  std::size_t mtu_;
  PacketBuilder builder_;
  LevelBook book_;
  std::uint64_t next_ = 1;
  PublisherStats stats_;
};
}  // namespace ome::md
