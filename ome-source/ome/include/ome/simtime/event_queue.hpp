#pragma once
#include <cstdint>
#include <queue>
#include <utility>
#include <vector>

#include "ome/simtime/rng.hpp"

namespace ome::simtime {

// What happens at a simulated instant. When several things are due at the same
// nanosecond they run in this order, so information that becomes available at
// time t is visible to every decision taken at t:
//   1. Done      the matcher finishes a request and publishes its events.
//   2. Deliver   an event reaches a participant.
//   3. Wake      a participant's timer fires and it may act.
//   4. Arrive    a request reaches the matcher's input queue.
//   5. Send      a participant hands a request to its order-entry link.
enum class Stage : std::uint8_t { Done, Deliver, Wake, Arrive, Send };

// Total order on scheduled items: time, then stage, then participant id, then
// the order the item was scheduled in. No comparison looks at a pointer, a
// hash or the wall clock, so equal inputs always pop in the same order.
struct Key {
  Nanos time{};
  Stage stage{};
  std::uint32_t participant{};
  std::uint64_t seq{};
  friend constexpr auto operator<=>(const Key&, const Key&) = default;
};

// A min-priority queue of payloads ordered by Key. The queue assigns seq, so
// two items scheduled for the same time, stage and participant pop in the
// order they were pushed.
template <class T>
class EventQueue {
 public:
  struct Item {
    Key key;
    T value;
  };

  // Returns the key the item was given.
  Key push(Nanos time, Stage stage, std::uint32_t participant, T value) {
    Key key{time, stage, participant, next_seq_++};
    heap_.push(Entry{key, std::move(value)});
    return key;
  }
  [[nodiscard]] bool empty() const { return heap_.empty(); }
  [[nodiscard]] std::size_t size() const { return heap_.size(); }
  // Requires !empty().
  [[nodiscard]] const Key& top() const { return heap_.top().key; }
  Item pop() {
    // priority_queue::top is const; the entry is removed straight away, so
    // moving out of it is safe.
    auto& top = const_cast<Entry&>(heap_.top());
    Item item{top.key, std::move(top.value)};
    heap_.pop();
    return item;
  }

 private:
  struct Entry {
    Key key;
    T value;
    // std::priority_queue is a max-heap; invert to pop the smallest key.
    friend bool operator<(const Entry& a, const Entry& b) { return b.key < a.key; }
  };
  std::priority_queue<Entry, std::vector<Entry>> heap_;
  std::uint64_t next_seq_ = 0;
};

}  // namespace ome::simtime
