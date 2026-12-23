#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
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
      : policies_(policies), engine_(std::make_unique<Engine>(sink_, capacity)) {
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
    sink_.events.clear();
    engine_->process(request);
    if (sink_.events.empty() || std::holds_alternative<Rejected>(sink_.events.front()))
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

  [[nodiscard]] std::uint64_t applied() const { return applied_; }
  [[nodiscard]] std::uint64_t checksum() const { return ome::checksum(*engine_); }
  [[nodiscard]] CanonicalState state() const { return canonical(*engine_); }
  [[nodiscard]] const Allocations& policies() const { return policies_; }
  // Events of the last applied command, for a replica that republishes.
  [[nodiscard]] const std::vector<Event>& events() const { return sink_.events; }

 private:
  using Engine = MatchingEngine<RecordingSink>;
  Allocations policies_;
  RecordingSink sink_;
  std::unique_ptr<Engine> engine_;
  std::uint64_t applied_ = 0;
};
}  // namespace ome::replica
