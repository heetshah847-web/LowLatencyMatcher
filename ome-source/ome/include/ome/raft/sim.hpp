#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "ome/raft/node.hpp"
#include "ome/raft/storage.hpp"

namespace ome::raft {

// Fault model for every link. Probabilities are per mille so a run never
// depends on floating-point rounding.
struct NetConfig {
  unsigned min_delay = 1;  // ticks, at least 1
  unsigned max_delay = 3;
  unsigned drop_permille = 0;
  unsigned duplicate_permille = 0;
};

struct NetStats {
  std::uint64_t sent{};        // produced by nodes
  std::uint64_t delivered{};   // handed to a live, connected node
  std::uint64_t dropped{};     // random loss, partition or dead destination
  std::uint64_t duplicated{};  // extra copies injected
};

// Deterministic cluster on a logical clock. All randomness (node timers,
// delays, loss, duplication and delivery order) derives from one seed, so a
// failing run replays exactly from its seed.
class Cluster {
 public:
  using StorageFactory = std::function<std::unique_ptr<Storage>(NodeId)>;
  using ApplyHook = std::function<void(NodeId, Index, const Entry&)>;

  Cluster(std::size_t n, std::uint64_t seed, Config config = {}, NetConfig net = {},
          const StorageFactory& factory = {})
      : config_(config), net_(net), rng_(seed) {
    config_.cluster_size = n;
    set_net(net);
    for (NodeId i = 0; i < n; ++i) {
      storage_.push_back(factory ? factory(i) : std::make_unique<MemoryStorage>());
      nodes_.push_back(std::make_unique<Node>(i, config_, *storage_[i], rng_.next()));
    }
    group_.assign(n, 0);
  }

  // One logical tick: deliver due messages in random order, tick every live
  // node, send what they produced, then hand out newly committed entries.
  void step() {
    ++now_;
    std::vector<InFlight> due;
    auto split = std::stable_partition(flight_.begin(), flight_.end(),
                                       [&](const InFlight& f) { return f.at > now_; });
    due.assign(std::make_move_iterator(split), std::make_move_iterator(flight_.end()));
    flight_.erase(split, flight_.end());
    for (std::size_t i = due.size(); i > 1; --i) std::swap(due[i - 1], due[rng_.next() % i]);
    for (auto& f : due) {
      auto& to = nodes_[f.message.to];
      if (!to || !linked(f.message.from, f.message.to)) {
        ++stats_.dropped;
        continue;
      }
      ++stats_.delivered;
      to->receive(f.message);
    }
    for (auto& node : nodes_)
      if (node) node->tick();
    flush();
    for (auto& node : nodes_) {
      if (!node) continue;
      for (auto& [index, entry] : node->take_committed())
        if (on_apply) on_apply(node->id(), index, entry);
    }
    if (after_step) after_step();
  }
  void run(std::uint64_t ticks) {
    for (std::uint64_t i = 0; i < ticks; ++i) step();
  }
  // Steps until 'done' holds; false if it did not within 'limit' ticks.
  bool run_until(const std::function<bool()>& done, std::uint64_t limit) {
    for (std::uint64_t i = 0; i < limit; ++i) {
      if (done()) return true;
      step();
    }
    return done();
  }

  // The live leader with the highest term, if any.
  [[nodiscard]] std::optional<NodeId> leader() const {
    std::optional<NodeId> best;
    for (const auto& node : nodes_) {
      if (node && node->role() == Role::Leader &&
          (!best || node->term() > nodes_[*best]->term()))
        best = node->id();
    }
    return best;
  }
  // Proposes to 'to', or to leader() when omitted. Messages go out next tick.
  std::optional<Index> propose(std::vector<std::byte> command,
                               std::optional<NodeId> to = std::nullopt) {
    if (!to) to = leader();
    if (!to || !nodes_[*to]) return std::nullopt;
    return nodes_[*to]->propose(std::move(command));
  }

  // Crash loses volatile state and every message queued for the node.
  void crash(NodeId id) {
    if (!nodes_[id]) return;
    (void)nodes_[id]->take_messages();
    nodes_[id].reset();
  }
  void restart(NodeId id) {
    if (nodes_[id]) return;
    nodes_[id] = std::make_unique<Node>(id, config_, *storage_[id], rng_.next());
    if (on_restart) on_restart(id);
  }
  [[nodiscard]] bool alive(NodeId id) const { return nodes_[id] != nullptr; }

  // Nodes in different groups cannot exchange messages. Nodes not listed
  // form one extra group together.
  void partition(const std::vector<std::vector<NodeId>>& groups) {
    group_.assign(nodes_.size(), 0);
    for (std::size_t g = 0; g < groups.size(); ++g)
      for (auto id : groups[g]) group_.at(id) = g + 1;
  }
  void isolate(NodeId id) { partition({{id}}); }
  void heal() { group_.assign(nodes_.size(), 0); }
  [[nodiscard]] bool linked(NodeId a, NodeId b) const { return group_[a] == group_[b]; }

  void set_net(NetConfig net) {
    if (net.min_delay == 0 || net.min_delay > net.max_delay || net.drop_permille > 1000 ||
        net.duplicate_permille > 1000)
      throw std::invalid_argument("raft net config");
    net_ = net;
  }

  [[nodiscard]] std::size_t size() const noexcept { return nodes_.size(); }
  [[nodiscard]] Node& node(NodeId id) {
    if (!nodes_[id]) throw std::logic_error("node is down");
    return *nodes_[id];
  }
  [[nodiscard]] const Node* find(NodeId id) const { return nodes_[id].get(); }
  [[nodiscard]] Storage& storage(NodeId id) { return *storage_[id]; }
  [[nodiscard]] std::uint64_t now() const noexcept { return now_; }
  [[nodiscard]] const NetStats& stats() const noexcept { return stats_; }
  [[nodiscard]] std::size_t in_flight() const noexcept { return flight_.size(); }

  ApplyHook on_apply;                    // committed entry reached a node
  std::function<void(NodeId)> on_restart;  // node came back with empty volatile state
  std::function<void()> after_step;     // e.g. safety checks

 private:
  struct InFlight {
    std::uint64_t at;
    Message message;
  };
  void flush() {
    for (auto& node : nodes_) {
      if (!node) continue;
      for (auto& m : node->take_messages()) {
        ++stats_.sent;
        if (!nodes_[m.to] || !linked(m.from, m.to) || rng_.next() % 1000 < net_.drop_permille) {
          ++stats_.dropped;
          continue;
        }
        if (rng_.next() % 1000 < net_.duplicate_permille) {
          ++stats_.duplicated;
          flight_.push_back({now_ + delay(), m});
        }
        flight_.push_back({now_ + delay(), std::move(m)});
      }
    }
  }
  std::uint64_t delay() { return rng_.between(net_.min_delay, net_.max_delay); }

  Config config_;
  NetConfig net_;
  Rng rng_;
  std::uint64_t now_{};
  std::vector<std::unique_ptr<Storage>> storage_;
  std::vector<std::unique_ptr<Node>> nodes_;
  std::vector<std::size_t> group_;
  std::vector<InFlight> flight_;
  NetStats stats_;
};
}  // namespace ome::raft
