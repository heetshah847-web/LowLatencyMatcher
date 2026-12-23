#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "ome/raft/log.hpp"
#include "ome/raft/node.hpp"
#include "ome/raft/sim.hpp"

namespace ome::raft {

// What the checker reads from one live node.
struct NodeView {
  NodeId id{};
  Role role{};
  Term term{};
  Index commit{};
  const Log* log{};
};

// The Raft safety properties (figure 3), checked from outside the nodes:
//  - election safety: at most one leader per term;
//  - log matching: same index and term means identical prefixes;
//  - leader completeness: a leader of term T holds every entry known to be
//    committed before T;
//  - state-machine safety: no two nodes apply different entries at an index.
// It also checks that a live node's commit index never moves backwards.
// The first violation is kept; later calls do nothing.
class SafetyChecker {
 public:
  explicit SafetyChecker(std::size_t nodes) : commit_(nodes, 0) {}

  void on_apply(NodeId id, Index index, const Entry& entry) {
    if (index == 0) return fail("applied index 0");
    if (index <= applied_.size()) {
      if (applied_[index - 1] != entry)
        fail("state machine safety: node " + std::to_string(id) + " applied a different entry at " +
             std::to_string(index));
      return;
    }
    if (index != applied_.size() + 1)
      return fail("node " + std::to_string(id) + " applied out of order at " +
                  std::to_string(index));
    applied_.push_back(entry);
  }
  // A restarted node legitimately relearns its commit index from zero.
  void on_restart(NodeId id) { commit_[id] = 0; }

  void check(std::span<const NodeView> nodes) {
    if (!ok()) return;
    for (const auto& n : nodes) {
      if (n.role == Role::Leader) {
        auto [it, fresh] = leaders_.emplace(n.term, n.id);
        if (!fresh && it->second != n.id)
          return fail("election safety: nodes " + std::to_string(it->second) + " and " +
                      std::to_string(n.id) + " both lead term " + std::to_string(n.term));
      }
      if (n.commit < commit_[n.id])
        return fail("commit index of node " + std::to_string(n.id) + " went backwards");
      if (n.commit > n.log->last_index())
        return fail("node " + std::to_string(n.id) + " commits past its log");
      record_commits(n);
      if (!ok()) return;
      commit_[n.id] = n.commit;
    }
    for (std::size_t a = 0; a < nodes.size(); ++a)
      for (std::size_t b = a + 1; b < nodes.size(); ++b) log_matching(nodes[a], nodes[b]);
    for (const auto& n : nodes)
      if (n.role == Role::Leader) leader_completeness(n);
  }

  [[nodiscard]] bool ok() const noexcept { return violation_.empty(); }
  [[nodiscard]] const std::string& violation() const noexcept { return violation_; }
  [[nodiscard]] std::size_t leaders() const noexcept { return leaders_.size(); }
  [[nodiscard]] Index committed() const noexcept { return committed_.size(); }
  [[nodiscard]] const Entry& committed_entry(Index i) const { return committed_.at(i - 1); }
  // Smallest term in which a node was seen to have 'i' committed.
  [[nodiscard]] Term committed_term(Index i) const { return seen_term_.at(i - 1); }

 private:
  void fail(std::string what) {
    if (violation_.empty()) violation_ = std::move(what);
  }
  void record_commits(const NodeView& n) {
    for (Index i = commit_[n.id] + 1; i <= n.commit; ++i) {
      const auto& entry = n.log->at(i);
      if (i <= committed_.size()) {
        if (committed_[i - 1] != entry)
          return fail("node " + std::to_string(n.id) + " committed a different entry at " +
                      std::to_string(i));
        seen_term_[i - 1] = std::min(seen_term_[i - 1], n.term);
      } else if (i == committed_.size() + 1) {
        committed_.push_back(entry);
        seen_term_.push_back(n.term);
      } else {
        return fail("commit gap at " + std::to_string(i));
      }
    }
    // Entries this node already counted as committed may not change either.
    for (Index i = 1; i <= std::min<Index>(n.commit, committed_.size()); i += stride(n.commit)) {
      if (n.log->at(i) != committed_[i - 1])
        return fail("node " + std::to_string(n.id) + " changed committed entry " +
                    std::to_string(i));
    }
  }
  // Sampling keeps the repeated prefix scan cheap; new commits are checked
  // in full above.
  static Index stride(Index commit) { return commit < 256 ? 1 : commit / 128; }
  void log_matching(const NodeView& a, const NodeView& b) {
    if (!ok()) return;
    auto i = std::min(a.log->last_index(), b.log->last_index());
    while (i > 0 && a.log->term_at(i) != b.log->term_at(i)) --i;
    for (Index j = 1; j <= i; ++j) {
      if (a.log->at(j) != b.log->at(j))
        return fail("log matching: nodes " + std::to_string(a.id) + " and " +
                    std::to_string(b.id) + " agree on term at " + std::to_string(i) +
                    " but differ at " + std::to_string(j));
    }
  }
  void leader_completeness(const NodeView& n) {
    if (!ok()) return;
    for (Index i = 1; i <= committed_.size(); ++i) {
      if (seen_term_[i - 1] >= n.term) continue;
      if (i > n.log->last_index() || n.log->at(i) != committed_[i - 1])
        return fail("leader completeness: leader " + std::to_string(n.id) + " of term " +
                    std::to_string(n.term) + " lacks committed entry " + std::to_string(i));
    }
  }

  std::vector<Index> commit_;
  std::map<Term, NodeId> leaders_;
  std::vector<Entry> committed_;
  std::vector<Term> seen_term_;
  std::vector<Entry> applied_;
  std::string violation_;
};

inline std::vector<NodeView> views(const Cluster& cluster) {
  std::vector<NodeView> out;
  for (NodeId i = 0; i < cluster.size(); ++i) {
    if (const auto* n = cluster.find(i))
      out.push_back({i, n->role(), n->term(), n->commit_index(), &n->log()});
  }
  return out;
}

// Wires a checker into a cluster: every applied entry and every step is
// checked. Optionally only every 'every' ticks for long measurement runs.
inline void attach(Cluster& cluster, SafetyChecker& checker, std::uint64_t every = 1) {
  auto previous_apply = cluster.on_apply;
  cluster.on_apply = [&checker, previous_apply](NodeId id, Index i, const Entry& e) {
    checker.on_apply(id, i, e);
    if (previous_apply) previous_apply(id, i, e);
  };
  auto previous_restart = cluster.on_restart;
  cluster.on_restart = [&checker, previous_restart](NodeId id) {
    checker.on_restart(id);
    if (previous_restart) previous_restart(id);
  };
  cluster.after_step = [&cluster, &checker, every] {
    if (cluster.now() % every == 0) checker.check(views(cluster));
  };
}
}  // namespace ome::raft
