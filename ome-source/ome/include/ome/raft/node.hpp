#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

#include "ome/raft/log.hpp"
#include "ome/raft/messages.hpp"
#include "ome/raft/storage.hpp"

namespace ome::raft {

enum class Role : std::uint8_t { Follower, Candidate, Leader };

// Times are in logical ticks. Nothing reads a wall clock.
struct Config {
  std::size_t cluster_size = 3;
  unsigned election_min = 10;  // randomized timeout in [min, max]
  unsigned election_max = 20;
  unsigned heartbeat = 3;
  std::size_t max_batch = 64;  // entries per AppendEntries
};

// splitmix64: small, seedable and identical on every platform, unlike the
// standard distributions.
class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_(seed) {}
  std::uint64_t next() {
    auto z = state_ += 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }
  // Uniform enough in [lo, hi] for simulation purposes.
  std::uint64_t between(std::uint64_t lo, std::uint64_t hi) { return lo + next() % (hi - lo + 1); }

 private:
  std::uint64_t state_;
};

// A single Raft participant as a pure state machine. The caller delivers
// messages and ticks, then collects outgoing messages. One thread only.
// Nodes are numbered 0..cluster_size-1.
class Node {
 public:
  Node(NodeId id, Config config, Storage& storage, std::uint64_t seed)
      : id_(id), config_(config), storage_(storage), rng_(seed), state_(storage.load()) {
    if (config.cluster_size == 0 || id >= config.cluster_size ||
        config.election_min == 0 || config.election_min > config.election_max ||
        config.heartbeat == 0 || config.heartbeat >= config.election_min ||
        config.max_batch == 0)
      throw std::invalid_argument("raft config");
    reset_election_timer();
  }

  void tick() {
    if (role_ == Role::Leader) {
      if (++heartbeat_elapsed_ >= config_.heartbeat) {
        heartbeat_elapsed_ = 0;
        broadcast_append();
      }
      return;
    }
    if (++election_elapsed_ >= election_timeout_) start_election();
  }

  void receive(const Message& m) {
    if (m.to != id_ || m.from >= config_.cluster_size || m.from == id_) return;
    if (m.term() > state_.term) become_follower(m.term(), kNoNode);
    std::visit([&](const auto& body) { on(m.from, body); }, m.body);
  }

  // Appends a command if this node believes it leads. Returns its index; the
  // entry is only safe once committed.
  std::optional<Index> propose(std::vector<std::byte> command) {
    if (role_ != Role::Leader) return std::nullopt;
    append_local(Entry{state_.term, std::move(command)});
    broadcast_append();
    return state_.log.last_index();
  }

  std::vector<Message> take_messages() { return std::exchange(outbox_, {}); }

  // Committed entries not yet handed to the state machine, in index order.
  // After a restart this starts again from index 1 once commit is relearned.
  std::vector<std::pair<Index, Entry>> take_committed() {
    std::vector<std::pair<Index, Entry>> out;
    for (; applied_ < commit_; ++applied_) out.emplace_back(applied_ + 1, state_.log.at(applied_ + 1));
    return out;
  }
  [[nodiscard]] Index commit_index() const noexcept { return commit_; }
  [[nodiscard]] Index applied_index() const noexcept { return applied_; }

  [[nodiscard]] NodeId id() const noexcept { return id_; }
  [[nodiscard]] Role role() const noexcept { return role_; }
  [[nodiscard]] Term term() const noexcept { return state_.term; }
  [[nodiscard]] NodeId voted_for() const noexcept { return state_.voted_for; }
  [[nodiscard]] NodeId leader() const noexcept { return leader_; }
  [[nodiscard]] const Log& log() const noexcept { return state_.log; }
  [[nodiscard]] const PersistentState& persistent() const noexcept { return state_; }
  [[nodiscard]] std::size_t quorum() const noexcept { return config_.cluster_size / 2 + 1; }

 private:
  void on(NodeId from, const VoteRequest& r) {
    const bool grant = r.term == state_.term &&
                       (state_.voted_for == kNoNode || state_.voted_for == from) &&
                       state_.log.up_to_date(r.last_index, r.last_term);
    if (grant) {
      if (state_.voted_for != from) persist_vote(state_.term, from);
      reset_election_timer();
    }
    send(from, VoteReply{state_.term, grant});
  }
  void on(NodeId from, const VoteReply& r) {
    if (role_ != Role::Candidate || r.term != state_.term || !r.granted) return;
    if (votes_.size() <= from) votes_.resize(config_.cluster_size);
    if (votes_[from]) return;  // duplicated delivery
    votes_[from] = true;
    if (++vote_count_ >= quorum()) become_leader();
  }
  void on(NodeId from, const AppendRequest& r) {
    if (r.term < state_.term) {
      send(from, AppendReply{state_.term, false, 0, 0});
      return;
    }
    // A current-term AppendEntries comes from the one legitimate leader.
    if (role_ != Role::Follower) become_follower(state_.term, state_.voted_for);
    leader_ = from;
    reset_election_timer();
    auto& log = state_.log;
    if (!log.matches(r.prev_index, r.prev_term)) {
      const auto hint =
          r.prev_index > log.last_index() ? log.last_index() + 1 : log.first_of_term(r.prev_index);
      send(from, AppendReply{state_.term, false, 0, hint});
      return;
    }
    // Skip entries already present. Truncate only at a real conflict, so a
    // delayed, shorter AppendEntries never removes newer entries.
    std::size_t skip = 0;
    while (skip < r.entries.size()) {
      const auto index = r.prev_index + 1 + skip;
      if (index > log.last_index() || log.term_at(index) != r.entries[skip].term) break;
      ++skip;
    }
    if (skip < r.entries.size()) {
      const auto first = r.prev_index + 1 + skip;
      const auto fresh = std::span{r.entries}.subspan(skip);
      replace_suffix(log, first, fresh);
      storage_.save_log(first, fresh);
    }
    const auto match = r.prev_index + r.entries.size();
    on_follower_commit(r.commit, match);
    send(from, AppendReply{state_.term, true, match, 0});
  }
  void on(NodeId from, const AppendReply& r) {
    if (role_ != Role::Leader || r.term != state_.term) return;
    if (r.success) {
      if (r.match <= match_[from]) return;  // stale or duplicated
      match_[from] = r.match;
      next_[from] = std::max(next_[from], r.match + 1);
      on_match_advanced();
      if (next_[from] <= state_.log.last_index()) send_append(from);
      return;
    }
    if (r.hint >= next_[from]) return;  // stale rejection
    next_[from] = std::max({match_[from] + 1, r.hint, Index{1}});
    send_append(from);
  }

  // A follower may only trust the leader's commit index up to the last entry
  // this request proved to match; anything later may still be replaced.
  void on_follower_commit(Index leader_commit, Index match) {
    commit_ = std::max(commit_, std::min(leader_commit, match));
  }
  // Raft §5.4.2: the leader counts replicas only for entries of its own
  // term. Older entries commit indirectly once a newer entry above them does.
  void on_match_advanced() {
    auto sorted = match_;
    std::ranges::sort(sorted, std::greater<>{});
    const auto candidate = sorted[quorum() - 1];
    if (candidate > commit_ && state_.log.term_at(candidate) == state_.term) commit_ = candidate;
  }
  [[nodiscard]] Index commit_for_peers() const { return commit_; }

  void append_local(Entry entry) {
    state_.log.append(std::move(entry));
    const auto index = state_.log.last_index();
    storage_.save_log(index, state_.log.slice(index, index));
    match_[id_] = index;
    on_match_advanced();  // a single-node cluster commits at once
  }

  void start_election() {
    role_ = Role::Candidate;
    leader_ = kNoNode;
    persist_vote(state_.term + 1, id_);
    reset_election_timer();
    votes_.assign(config_.cluster_size, false);
    votes_[id_] = true;
    vote_count_ = 1;
    if (vote_count_ >= quorum()) {
      become_leader();
      return;
    }
    for (NodeId peer = 0; peer < config_.cluster_size; ++peer) {
      if (peer != id_)
        send(peer, VoteRequest{state_.term, state_.log.last_index(), state_.log.last_term()});
    }
  }
  void become_follower(Term term, NodeId vote) {
    role_ = Role::Follower;
    leader_ = kNoNode;
    if (term != state_.term || vote != state_.voted_for) persist_vote(term, vote);
    reset_election_timer();
  }
  void become_leader() {
    role_ = Role::Leader;
    leader_ = id_;
    heartbeat_elapsed_ = 0;
    next_.assign(config_.cluster_size, state_.log.last_index() + 1);
    match_.assign(config_.cluster_size, 0);
    match_[id_] = state_.log.last_index();
    // The no-op gives the new term an entry, so earlier entries can commit
    // without waiting for a client command (Raft §8).
    append_local(Entry{state_.term, {}});
    broadcast_append();
  }
  void broadcast_append() {
    heartbeat_elapsed_ = 0;
    for (NodeId peer = 0; peer < config_.cluster_size; ++peer) {
      if (peer != id_) send_append(peer);
    }
  }
  void send_append(NodeId peer) {
    const auto& log = state_.log;
    const auto prev = next_[peer] - 1;
    const auto last = std::min<Index>(log.last_index(), prev + config_.max_batch);
    auto entries = log.slice(prev + 1, last);
    send(peer, AppendRequest{state_.term, prev, log.term_at(prev),
                             std::vector<Entry>(entries.begin(), entries.end()),
                             commit_for_peers()});
  }

  void persist_vote(Term term, NodeId vote) {
    state_.term = term;
    state_.voted_for = vote;
    storage_.save_vote(term, vote);
  }
  void reset_election_timer() {
    election_elapsed_ = 0;
    election_timeout_ = rng_.between(config_.election_min, config_.election_max);
  }
  template <class Body>
  void send(NodeId to, Body body) {
    outbox_.push_back(Message{id_, to, std::move(body)});
  }

  NodeId id_;
  Config config_;
  Storage& storage_;
  Rng rng_;
  PersistentState state_;
  Role role_ = Role::Follower;
  NodeId leader_ = kNoNode;
  std::uint64_t election_elapsed_{};
  std::uint64_t election_timeout_{};
  std::uint64_t heartbeat_elapsed_{};
  std::vector<bool> votes_;
  std::size_t vote_count_{};
  Index commit_{};   // volatile: highest index known committed
  Index applied_{};  // volatile: highest index handed out by take_committed
  std::vector<Index> next_;   // leader only: next index to send per peer
  std::vector<Index> match_;  // leader only: highest index known replicated
  std::vector<Message> outbox_;
};
}  // namespace ome::raft
