#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ome::raft {
using NodeId = std::uint32_t;
using Term = std::uint64_t;
using Index = std::uint64_t;
inline constexpr NodeId kNoNode = std::numeric_limits<NodeId>::max();

// One replicated command. The command bytes are opaque to Raft. An empty
// command is the no-op a new leader appends to commit earlier terms.
struct Entry {
  Term term{};
  std::vector<std::byte> command;
  bool operator==(const Entry&) const = default;
};

// Entries are numbered from 1. Index 0 is a sentinel with term 0, so the
// consistency check for the first entry needs no special case.
class Log {
 public:
  [[nodiscard]] Index last_index() const noexcept { return entries_.size(); }
  [[nodiscard]] Term last_term() const noexcept { return term_at(last_index()); }
  [[nodiscard]] Term term_at(Index index) const {
    if (index == 0) return 0;
    return at(index).term;
  }
  [[nodiscard]] const Entry& at(Index index) const {
    if (index == 0 || index > last_index()) throw std::out_of_range("raft log index");
    return entries_[index - 1];
  }
  // True when this log holds an entry at 'index' with 'term' (the AppendEntries
  // consistency check).
  [[nodiscard]] bool matches(Index index, Term term) const noexcept {
    return index <= last_index() && term_at(index) == term;
  }
  // Election restriction (Raft §5.4.1): a log whose last entry has a higher
  // term is more up to date; with equal terms, the longer log is.
  [[nodiscard]] bool up_to_date(Index other_index, Term other_term) const noexcept {
    return other_term != last_term() ? other_term > last_term() : other_index >= last_index();
  }
  // Lowest index holding the same term as 'index', for fast log repair.
  [[nodiscard]] Index first_of_term(Index index) const {
    const auto term = term_at(index);
    while (index > 1 && term_at(index - 1) == term) --index;
    return index;
  }
  void append(Entry entry) { entries_.push_back(std::move(entry)); }
  // Keeps entries 1..index and drops the rest.
  void truncate_after(Index index) {
    if (index < last_index()) entries_.resize(index);
  }
  [[nodiscard]] std::span<const Entry> entries() const noexcept { return entries_; }
  // Entries from 'first' through 'last' inclusive.
  [[nodiscard]] std::span<const Entry> slice(Index first, Index last) const {
    if (first == 0 || first > last + 1 || last > last_index())
      throw std::out_of_range("raft log slice");
    return std::span{entries_}.subspan(first - 1, last + 1 - first);
  }
  bool operator==(const Log&) const = default;

 private:
  std::vector<Entry> entries_;
};

// What a node must keep across restarts (Raft figure 2): the latest term it
// has seen, whom it voted for in that term, and its log. Commit and apply
// positions are volatile and are relearned from the leader.
struct PersistentState {
  Term term{};
  NodeId voted_for = kNoNode;
  Log log;
  bool operator==(const PersistentState&) const = default;
};
}  // namespace ome::raft
