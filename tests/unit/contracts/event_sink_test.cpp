#include "ome/contracts/event_sink.hpp"

#include <gtest/gtest.h>

#include <variant>

#include "ome/contracts/recording_sink.hpp"
#include "ome/contracts/requests.hpp"

namespace ome {
namespace {

using namespace ome::literals;

// Handles every event but one, so it must not satisfy the concept.
struct MissingTopOfBook {
  void on(const Accepted&) {}
  void on(const Rejected&) {}
  void on(const Fill&) {}
  void on(const Cancelled&) {}
  void on(const Modified&) {}
  void on(const BookUpdate&) {}
};

struct CountingSink {
  int calls = 0;
  template <EventType E>
  void on(const E&) {
    ++calls;
  }
};

static_assert(EventSink<RecordingSink>);
static_assert(EventSink<NullSink>);
static_assert(EventSink<CountingSink>);
static_assert(!EventSink<MissingTopOfBook>);
static_assert(!EventSink<int>);

static_assert(EventType<Fill>);
static_assert(EventType<TopOfBook>);
static_assert(!EventType<NewOrder>);
static_assert(!EventType<int>);

// A generic producer, like the P2 book will be: constrained on the concept,
// called directly with no virtual dispatch.
template <EventSink Sink>
void emit_sample(Sink& sink) {
  sink.on(Accepted{1_oid, 7_acct, 1_sym, Side::Buy, OrderType::Limit,
                   TimeInForce::GTC, 100_px, 10_qty});
  sink.on(Fill{1_sym, 1_oid, 7_acct, 2_oid, 8_acct, Side::Buy, 100_px, 4_qty,
               6_qty, 0_qty});
  sink.on(BookUpdate{1_sym, Side::Sell, 100_px, 0_qty, 0});
  sink.on(Fill{1_sym, 1_oid, 7_acct, 3_oid, 9_acct, Side::Buy, 100_px, 6_qty,
               0_qty, 1_qty});
}

TEST(RecordingSink, RecordsEventsInOrder) {
  RecordingSink sink;
  emit_sample(sink);
  ASSERT_EQ(sink.size(), 4u);
  EXPECT_TRUE(std::holds_alternative<Accepted>(sink.events()[0]));
  EXPECT_TRUE(std::holds_alternative<Fill>(sink.events()[1]));
  EXPECT_TRUE(std::holds_alternative<BookUpdate>(sink.events()[2]));
  EXPECT_TRUE(std::holds_alternative<Fill>(sink.events()[3]));
  const Event expected = BookUpdate{1_sym, Side::Sell, 100_px, 0_qty, 0};
  EXPECT_EQ(sink.events()[2], expected);
}

TEST(RecordingSink, CountAndFilterByType) {
  RecordingSink sink;
  emit_sample(sink);
  EXPECT_EQ(sink.count<Fill>(), 2u);
  EXPECT_EQ(sink.count<Accepted>(), 1u);
  EXPECT_EQ(sink.count<Rejected>(), 0u);
  const auto fills = sink.of<Fill>();
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0].resting_id, 2_oid);
  EXPECT_EQ(fills[1].resting_id, 3_oid);
  EXPECT_EQ(fills[1].aggressor_leaves, 0_qty);
}

TEST(RecordingSink, Clear) {
  RecordingSink sink;
  emit_sample(sink);
  sink.clear();
  EXPECT_TRUE(sink.empty());
}

TEST(EventSink, AnyConformingTypeWorks) {
  CountingSink counting;
  emit_sample(counting);
  EXPECT_EQ(counting.calls, 4);
  NullSink null;
  emit_sample(null);  // compiles and does nothing
}

}  // namespace
}  // namespace ome
