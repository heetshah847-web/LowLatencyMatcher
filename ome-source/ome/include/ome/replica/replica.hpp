#pragma once
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/core/state_digest.hpp"
#include "ome/persist/snapshot.hpp"
#include "ome/persist/state_log.hpp"
#include "ome/protocol/codec.hpp"

// Primary and replica engines (P44). The primary assigns one contiguous
// sequence to the commands its engine accepts, exactly as the journal does:
// rejected requests change nothing, so they are not replicated. Each replica
// owns an engine and applies that sequence in order. Equal prefixes give equal
// state, which P45 checksums confirm at common sequence numbers.
namespace ome::replica {

// A replica's engine holds every symbol, like `ome_replay --journal`: a
// primary's per-shard capacity limits only produce rejects, which are never
// replicated, so the replica must never run out first.
inline constexpr std::size_t kCapacity = 65536U * kMaxSymbol;

// The primary accepted a command that this replica's engine rejects, or the
// replica's own state is inconsistent. Replication cannot continue.
struct Divergence : std::runtime_error {
  using std::runtime_error::runtime_error;
};

class Replica {
 public:
  enum class Result { Applied, Duplicate, Gap };

  explicit Replica(const Allocations& policies = {}, std::size_t capacity = kCapacity)
      : policies_(policies), engine_(std::make_unique<Engine>(*sink_, capacity)) {
    for (Symbol s = 1; s <= kMaxSymbol; ++s)
      if (!engine_->set_allocation(s, policies[s - 1]))
        throw std::invalid_argument("invalid allocation policy");
  }

  // Applies command `seq` if it is the next one. Older sequences are
  // duplicates and ignored, so redelivery is harmless. A newer one is a gap:
  // nothing changes and the caller must resend from applied() + 1.
  Result apply(std::uint64_t seq, const Request& request) {
    if (seq <= applied_) return Result::Duplicate;
    if (seq != applied_ + 1) return Result::Gap;
    sink_->events.clear();
    engine_->process(request);
    if (sink_->events.empty() || std::holds_alternative<Rejected>(sink_->events.front()))
      throw Divergence("replica rejected command " + std::to_string(seq) +
                       " that the primary accepted");
    ++applied_;
    return Result::Applied;
  }
  // A journal frame: its sequence is the command's.
  Result apply(const Bytes& bytes) {
    const auto frame = decode(bytes);
    const auto request = frame ? request_of(*frame) : std::nullopt;
    if (!request) throw Divergence("undecodable replication frame");
    return apply(frame->seq, *request);
  }

  // Writes the replica's book and position in the server's snapshot format
  // (RestingOrder records, offset = commands applied), atomically.
  void save(const std::filesystem::path& path) const {
    std::vector<Bytes> records;
    for (const auto& order : engine_->snapshot())
      records.push_back(encode({records.size() + 1, order}));
    save_snapshot(path, applied_, records);
  }
  // Restarts from a snapshot written by save() or by the primary server's
  // checkpoint: the book is restored and applied() becomes its offset, so
  // catching up resumes at the next command. Only a fresh replica may load.
  // Returns false if there is no snapshot; throws if it is corrupt.
  bool load(const std::filesystem::path& path) {
    if (applied_ || engine_->size()) throw std::logic_error("load needs a fresh replica");
    auto snapshot = load_snapshot<Bytes>(path);
    if (!snapshot) return false;
    std::uint64_t expected = 0;
    for (const auto& record : snapshot->second) {
      const auto frame = decode(record);
      const auto* order = frame ? std::get_if<RestingOrder>(&frame->message) : nullptr;
      if (!order || frame->seq != ++expected || !engine_->restore(*order))
        throw Divergence("invalid snapshot record " + std::to_string(expected));
    }
    applied_ = snapshot->first;
    return true;
  }

  [[nodiscard]] std::uint64_t applied() const { return applied_; }
  [[nodiscard]] std::uint64_t checksum() const { return ome::checksum(*engine_); }
  [[nodiscard]] CanonicalState state() const { return canonical(*engine_); }
  [[nodiscard]] const Allocations& policies() const { return policies_; }
  // Events of the last applied command, for a replica that republishes.
  [[nodiscard]] const std::vector<Event>& events() const { return sink_->events; }

 private:
  using Engine = MatchingEngine<RecordingSink>;
  Allocations policies_;
  // On the heap: the engine keeps a reference to it, so moving this object
  // must not move the sink.
  std::unique_ptr<RecordingSink> sink_ = std::make_unique<RecordingSink>();
  std::unique_ptr<Engine> engine_;
  std::uint64_t applied_ = 0;
};

// The single sequencer in front of the primary's engine, with its replication
// log in memory: the in-process model of the server pipeline, whose journal
// plays the same role. Only accepted commands get a sequence number.
class Primary {
 public:
  explicit Primary(const Allocations& policies = {}, std::size_t capacity = 65536)
      : engine_(std::make_unique<Engine>(*sink_, capacity)) {
    for (Symbol s = 1; s <= kMaxSymbol; ++s)
      if (!engine_->set_allocation(s, policies[s - 1]))
        throw std::invalid_argument("invalid allocation policy");
  }
  // Returns the request's events. It is sequenced iff the first isn't Rejected.
  const std::vector<Event>& submit(const Request& request) {
    sink_->events.clear();
    engine_->process(request);
    if (!sink_->events.empty() && !std::holds_alternative<Rejected>(sink_->events.front()))
      log_.push_back(encode(frame_of(log_.size() + 1, request)));
    return sink_->events;
  }
  [[nodiscard]] std::uint64_t sequence() const { return log_.size(); }
  // Frames with sequence `from` (1-based) onwards; empty past the end.
  [[nodiscard]] std::span<const Bytes> since(std::uint64_t from) const {
    const auto skip = std::min<std::uint64_t>(from ? from - 1 : 0, log_.size());
    return std::span<const Bytes>(log_).subspan(skip);
  }
  [[nodiscard]] std::uint64_t checksum() const { return ome::checksum(*engine_); }

 private:
  using Engine = MatchingEngine<RecordingSink>;
  // On the heap: the engine keeps a reference to it, so moving this object
  // must not move the sink.
  std::unique_ptr<RecordingSink> sink_ = std::make_unique<RecordingSink>();
  std::unique_ptr<Engine> engine_;
  std::vector<Bytes> log_;
};

// Applies frames until one is not the next command. Returns how many were
// applied; on a gap the caller should resend from replica.applied() + 1.
inline std::size_t catch_up(Replica& replica, std::span<const Bytes> frames) {
  std::size_t applied = 0;
  for (const auto& frame : frames) {
    const auto result = replica.apply(frame);
    if (result == Replica::Result::Gap) break;
    applied += result == Replica::Result::Applied;
  }
  return applied;
}
}  // namespace ome::replica
