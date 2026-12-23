#pragma once

#include <cstdint>
#include <span>

#include "ome/raft/log.hpp"

namespace ome::raft {

// Durable home for PersistentState. Each call must be durable when it
// returns: a node sends no message that depends on a change until the call
// that records it has finished.
class Storage {
 public:
  Storage() = default;
  Storage(const Storage&) = delete;
  Storage& operator=(const Storage&) = delete;
  virtual ~Storage() = default;
  virtual void save_vote(Term term, NodeId voted_for) = 0;
  // Replaces every entry from 'first' onwards with 'entries'. An empty span
  // only truncates.
  virtual void save_log(Index first, std::span<const Entry> entries) = 0;
  [[nodiscard]] virtual PersistentState load() const = 0;
};

// Shared helper for implementations that keep a full copy in memory.
inline void replace_suffix(Log& log, Index first, std::span<const Entry> entries) {
  log.truncate_after(first - 1);
  for (const auto& entry : entries) log.append(entry);
}

// Survives a simulated crash because the harness owns it, not the node.
class MemoryStorage final : public Storage {
 public:
  void save_vote(Term term, NodeId voted_for) override {
    state_.term = term;
    state_.voted_for = voted_for;
    ++writes_;
  }
  void save_log(Index first, std::span<const Entry> entries) override {
    replace_suffix(state_.log, first, entries);
    ++writes_;
  }
  [[nodiscard]] PersistentState load() const override { return state_; }
  [[nodiscard]] std::uint64_t writes() const noexcept { return writes_; }

 private:
  PersistentState state_;
  std::uint64_t writes_{};
};
}  // namespace ome::raft
