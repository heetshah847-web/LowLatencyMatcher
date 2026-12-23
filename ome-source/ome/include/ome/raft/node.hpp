#pragma once

#include <cstddef>
#include <cstdint>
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
        config.heartbeat == 0 || config.heartbeat >= config.election_min)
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

  std::vector<Message> take_messages() { return std::exchange(outbox_, {}); }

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
    send(from, AppendReply{state_.term, true, r.prev_index, 0});
  }
  void on(NodeId /*from*/, const AppendReply& /*r*/) {}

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
    broadcast_append();
  }
  void broadcast_append() {
    for (NodeId peer = 0; peer < config_.cluster_size; ++peer) {
      if (peer != id_) {
        send(peer, AppendRequest{state_.term, state_.log.last_index(), state_.log.last_term(),
                                 {}, 0});
      }
    }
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
  std::vector<Message> outbox_;
};
}  // namespace ome::raft
