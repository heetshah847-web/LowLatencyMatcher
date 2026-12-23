#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "ome/md/book.hpp"
#include "ome/md/packet.hpp"

namespace ome::md {
// A request to the publisher's recovery service. Retransmit asks for
// [from, from + count); snapshot ignores both fields.
struct RecoveryRequest {
  enum class Kind : std::uint8_t { Retransmit = 1, Snapshot = 2 };
  Kind kind = Kind::Retransmit;
  std::uint64_t from = 0;
  std::uint32_t count = 0;
  bool operator==(const RecoveryRequest&) const = default;
};
// Transport-agnostic recovery channel: in process for tests, TCP otherwise.
// Returns the response packets; an empty result means the request failed.
class RecoverySource {
 public:
  virtual ~RecoverySource() = default;
  virtual std::vector<Buffer> request(const RecoveryRequest& r) = 0;
};

struct SubscriberConfig {
  // Messages ahead of the expected sequence that may wait for a late packet.
  std::size_t reorder_capacity = 4096;
  // Packets that may arrive while a gap is open before recovery starts. A
  // packet reordered by fewer positions than this fills its gap for free.
  unsigned reorder_window = 8;
  // Largest retransmit request; bigger gaps take several round trips.
  std::uint32_t max_retransmit = 4096;
};

struct Health {
  std::uint64_t packets = 0;      // Accepted packets, heartbeats included.
  std::uint64_t messages = 0;     // Incremental messages applied in order.
  std::uint64_t trades = 0;
  std::uint64_t duplicates = 0;   // Packets carrying only already-seen messages.
  std::uint64_t duplicate_messages = 0;
  std::uint64_t gaps = 0;         // Times a sequence gap opened.
  std::uint64_t reordered = 0;    // Late packets that filled an open gap.
  std::uint64_t malformed = 0;
  std::uint64_t foreign = 0;      // Packets from another session.
  std::uint64_t unknown = 0;      // Skipped messages of unknown type.
  std::uint64_t overflows = 0;    // Reorder buffer full; forced recovery.
  std::uint64_t retransmit_requests = 0, retransmitted = 0;
  std::uint64_t snapshots = 0;
  std::uint64_t recovery_failures = 0;
  std::size_t buffered = 0, buffered_peak = 0;
};

// Rebuilds the publisher's LevelBook from a lossy packet stream.
//
// In order: messages apply immediately. Ahead of order: they wait in a bounded
// buffer while the gap stays open; a late packet that fills the gap counts as
// reordered. Behind: duplicates are counted and dropped. If the gap is still
// open after `reorder_window` more packets, or the buffer fills, or poll() is
// called, the subscriber asks for a retransmit of the missing range. If the
// history no longer holds it, or the subscriber has never synchronized, it
// loads a snapshot, then applies buffered messages newer than the snapshot.
//
// stale() is true whenever the book may be behind what the publisher has sent:
// before the first sync, and from the moment a gap is seen until it closes.
class Subscriber {
 public:
  explicit Subscriber(RecoverySource* recovery = nullptr, SubscriberConfig config = {})
      : recovery_(recovery), config_(config) {}

  void on_packet(std::span<const std::byte> bytes) {
    if (!decode(bytes, packet_)) {
      ++health_.malformed;
      return;
    }
    const auto& h = packet_.header;
    if (h.flags & kSnapshot) {
      ++health_.malformed;  // Snapshots only arrive through recovery.
      return;
    }
    if (session_ && h.session != session_) {
      ++health_.foreign;
      return;
    }
    session_ = h.session;
    ++health_.packets;
    health_.unknown += packet_.unknown;
    const auto end = h.seq + h.count;  // One past the packet's last message.
    if (!synced()) {
      // First contact: hold the data and join through recovery.
      stash(h.seq, packet_.messages);
      known_ = std::max(known_, end);
      recover();
      return;
    }
    const bool late = h.seq < known_ && expected_ < known_;
    const bool opens_gap = h.seq > known_;
    const auto fresh = ingest(h.seq, packet_.messages);
    if (h.count && !fresh) {
      ++health_.duplicates;
    } else if (opens_gap) {
      ++health_.gaps;
    } else if (late && fresh) {
      ++health_.reordered;
    }
    known_ = std::max(known_, end);
    if (expected_ >= known_) {
      age_ = 0;
    } else if (++age_ > config_.reorder_window || overflow_) {
      recover();
    }
  }
  // Recovers now if a gap is open or the subscriber has never synchronized.
  void poll() {
    if (!synced() || expected_ < known_) recover();
  }

  [[nodiscard]] bool synced() const { return expected_ != 0; }
  [[nodiscard]] bool stale() const { return !synced() || expected_ < known_; }
  // Next sequence the subscriber needs; 0 before the first sync.
  [[nodiscard]] std::uint64_t expected() const { return expected_; }
  [[nodiscard]] std::uint32_t session() const { return session_; }
  [[nodiscard]] const LevelBook& book() const { return book_; }
  [[nodiscard]] const Health& health() const { return health_; }
  [[nodiscard]] const std::vector<Trade>& last_trades() const { return trades_; }

 private:
  void apply(const Message& m) {
    if (auto* level = std::get_if<LevelUpdate>(&m)) {
      book_.apply(*level);
    } else {
      ++health_.trades;
      const auto& t = std::get<Trade>(m);
      if (t.symbol >= 1 && t.symbol <= kMaxSymbol) {
        trades_.resize(kMaxSymbol);
        trades_[t.symbol - 1] = t;
      }
    }
    ++health_.messages;
    ++expected_;
  }
  // Applies what is in order, buffers what is ahead, drops what is behind.
  // Returns how many messages were new.
  std::size_t ingest(std::uint64_t seq, std::span<const Message> messages) {
    std::size_t fresh = 0;
    for (const auto& m : messages) {
      if (seq == expected_) {
        apply(m);
        ++fresh;
      } else if (seq > expected_ && !buffer_.contains(seq)) {
        ++fresh;
        if (buffer_.size() >= config_.reorder_capacity)
          overflow_ = true;
        else
          buffer_.emplace(seq, m);
      } else {
        ++health_.duplicate_messages;
      }
      ++seq;
    }
    drain();
    return fresh;
  }
  void stash(std::uint64_t seq, std::span<const Message> messages) {
    for (const auto& m : messages) {
      if (buffer_.size() >= config_.reorder_capacity) {
        overflow_ = true;
        break;
      }
      buffer_.emplace(seq++, m);
    }
    note_buffer();
  }
  void drain() {
    auto it = buffer_.begin();
    while (it != buffer_.end() && it->first <= expected_) {
      if (it->first == expected_) apply(it->second);
      it = buffer_.erase(it);
    }
    note_buffer();
  }
  void note_buffer() {
    health_.buffered = buffer_.size();
    health_.buffered_peak = std::max(health_.buffered_peak, buffer_.size());
  }
  // Retransmit while the history can serve the gap, else snapshot. Bounded so
  // that a broken recovery service cannot spin the caller forever.
  void recover() {
    if (!recovery_) return;
    if (overflow_) ++health_.overflows;
    overflow_ = false;
    for (int attempt = 0; attempt < 64 && stale(); ++attempt) {
      if (synced()) {
        const auto upto = buffer_.empty() ? known_ : buffer_.begin()->first;
        const auto want = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(upto - expected_, config_.max_retransmit));
        ++health_.retransmit_requests;
        const auto before = expected_;
        for (const auto& bytes : recovery_->request({RecoveryRequest::Kind::Retransmit,
                                                     expected_, want})) {
          if (!decode(bytes, packet_) || packet_.header.session != session_ ||
              (packet_.header.flags & kSnapshot))
            continue;
          health_.retransmitted += ingest(packet_.header.seq, packet_.messages);
        }
        if (expected_ > before) continue;
      }
      if (!load_snapshot()) {
        ++health_.recovery_failures;
        return;
      }
    }
    if (!stale()) age_ = 0;
  }
  bool load_snapshot() {
    ++health_.snapshots;
    auto packets = recovery_->request({RecoveryRequest::Kind::Snapshot, 0, 0});
    LevelBook fresh;
    std::uint64_t covered = 0;
    std::uint32_t session = 0;
    bool complete = false;
    for (const auto& bytes : packets) {
      if (!decode(bytes, packet_) || !(packet_.header.flags & kSnapshot)) return false;
      if (session && (packet_.header.session != session || packet_.header.seq != covered))
        return false;
      session = packet_.header.session;
      covered = packet_.header.seq;
      for (const auto& m : packet_.messages)
        if (auto* level = std::get_if<LevelUpdate>(&m)) fresh.apply(*level);
      complete = packet_.header.flags & kLastSnapshot;
    }
    if (!complete || (session_ && session != session_)) return false;
    session_ = session;
    book_ = std::move(fresh);
    expected_ = covered + 1;
    known_ = std::max(known_, expected_);
    overflow_ = false;
    drain();
    return true;
  }

  RecoverySource* recovery_;
  SubscriberConfig config_;
  Packet packet_;
  LevelBook book_;
  std::map<std::uint64_t, Message> buffer_;
  std::vector<Trade> trades_;
  Health health_;
  std::uint32_t session_ = 0;
  std::uint64_t expected_ = 0;  // Next sequence to apply; 0 until synced.
  std::uint64_t known_ = 0;     // One past the highest sequence seen to exist.
  unsigned age_ = 0;            // Packets seen while the current gap is open.
  bool overflow_ = false;
};
}  // namespace ome::md
