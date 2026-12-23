#pragma once

#include <variant>
#include <vector>

#include "ome/raft/log.hpp"

namespace ome::raft {

struct VoteRequest {
  Term term{};
  Index last_index{};
  Term last_term{};
  bool operator==(const VoteRequest&) const = default;
};
struct VoteReply {
  Term term{};
  bool granted{};
  bool operator==(const VoteReply&) const = default;
};
// Also the heartbeat when 'entries' is empty.
struct AppendRequest {
  Term term{};
  Index prev_index{};
  Term prev_term{};
  std::vector<Entry> entries;
  Index commit{};
  bool operator==(const AppendRequest&) const = default;
};
// On success 'match' is the last index known to agree with the leader. On
// failure 'hint' is where the leader should retry: past the follower's end,
// or at the first entry of the term that conflicted.
struct AppendReply {
  Term term{};
  bool success{};
  Index match{};
  Index hint{};
  bool operator==(const AppendReply&) const = default;
};

struct Message {
  NodeId from{};
  NodeId to{};
  std::variant<VoteRequest, VoteReply, AppendRequest, AppendReply> body;
  [[nodiscard]] Term term() const {
    return std::visit([](const auto& m) { return m.term; }, body);
  }
  bool operator==(const Message&) const = default;
};
}  // namespace ome::raft
