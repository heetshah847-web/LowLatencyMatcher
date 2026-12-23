#pragma once

// FROZEN CONTRACT (P1). Test helper: records every event in arrival order.

#include <algorithm>
#include <cstddef>
#include <variant>
#include <vector>

#include "ome/contracts/event_sink.hpp"
#include "ome/contracts/events.hpp"

namespace ome {

class RecordingSink {
 public:
  template <EventType E>
  void on(const E& event) {
    events_.emplace_back(event);
  }

  [[nodiscard]] const std::vector<Event>& events() const noexcept {
    return events_;
  }
  [[nodiscard]] std::size_t size() const noexcept { return events_.size(); }
  [[nodiscard]] bool empty() const noexcept { return events_.empty(); }
  void clear() noexcept { events_.clear(); }

  // How many events of type E were recorded.
  template <EventType E>
  [[nodiscard]] std::size_t count() const {
    return static_cast<std::size_t>(
        std::count_if(events_.begin(), events_.end(), [](const Event& e) {
          return std::holds_alternative<E>(e);
        }));
  }

  // Only the events of type E, in order.
  template <EventType E>
  [[nodiscard]] std::vector<E> of() const {
    std::vector<E> out;
    for (const Event& e : events_) {
      if (const E* p = std::get_if<E>(&e)) out.push_back(*p);
    }
    return out;
  }

 private:
  std::vector<Event> events_;
};

static_assert(EventSink<RecordingSink>);

}  // namespace ome
