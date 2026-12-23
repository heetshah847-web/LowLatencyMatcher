#pragma once

// FROZEN CONTRACT (P1). The engine is a template on its sink, so delivering
// an event is a direct (inlinable) call, never a virtual one.

#include "ome/contracts/events.hpp"

namespace ome {

template <class S>
concept EventSink = requires(S& sink, const Accepted& accepted,
                             const Rejected& rejected, const Fill& fill,
                             const Cancelled& cancelled,
                             const Modified& modified,
                             const BookUpdate& book_update,
                             const TopOfBook& top_of_book) {
  sink.on(accepted);
  sink.on(rejected);
  sink.on(fill);
  sink.on(cancelled);
  sink.on(modified);
  sink.on(book_update);
  sink.on(top_of_book);
};

// Discards everything. For benchmarks that measure matching alone.
struct NullSink {
  template <EventType E>
  constexpr void on(const E&) const noexcept {}
};

static_assert(EventSink<NullSink>);

}  // namespace ome
