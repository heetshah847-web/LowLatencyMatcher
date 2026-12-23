#include "ome/core/state_digest.hpp"

#include <gtest/gtest.h>

#include <vector>

#include "ome/core/matching_engine.hpp"

namespace ome {
namespace {
NewOrder limit(OrderId id, Symbol symbol, Side side, Price price, Quantity qty,
               Account account = 1, Quantity display = 0) {
  return {id, symbol, side, OrderType::Limit, TimeInForce::GTC, price, qty, account,
          Stp::None, display};
}

// Touches every kind of resting state: several symbols and levels, a partial
// fill, a priority-losing modify, a priority-keeping modify, an iceberg that
// has refreshed, and a cancel.
std::vector<Request> scenario() {
  return {
      limit(1, 1, Side::Buy, 1000, 10),
      limit(2, 1, Side::Buy, 1000, 5, 2),
      limit(3, 1, Side::Buy, 999, 7, 3),
      limit(4, 1, Side::Sell, 1003, 9, 4),
      limit(5, 1, Side::Sell, 1002, 40, 5, 6),
      limit(6, 2, Side::Sell, 500, 12, 6),
      limit(7, 3, Side::Buy, 70, 3, 7),
      ModifyOrder{1, 1, 1000, 12, 1},  // Size up: 1 moves behind 2.
      ModifyOrder{3, 1, 999, 4, 3},    // Size down: keeps priority.
      NewOrder{8, 1, Side::Buy, OrderType::Market, TimeInForce::IOC, 0, 8, 8},
      NewOrder{9, 2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 500, 5, 9},
      CancelOrder{7, 3, 7},
      limit(10, 3, Side::Sell, 72, 2, 10),
  };
}

template <class Engine>
void run(Engine& engine, const std::vector<Request>& requests) {
  for (const auto& r : requests) engine.process(r);
  ASSERT_TRUE(engine.valid());
}

TEST(StateDigest, Fnv1aMatchesPublishedVectorAndIsByteOrderExplicit) {
  Fnv1a a;
  a.put(std::uint8_t{'a'});
  EXPECT_EQ(a.value(), 0xaf63dc4c8601ec8cULL);  // FNV-1a 64 of "a".
  // A u32 is hashed as its four little-endian bytes on every host.
  Fnv1a word, bytes;
  word.put(std::uint32_t{0x64636261});
  for (char c : {'a', 'b', 'c', 'd'}) bytes.put(static_cast<std::uint8_t>(c));
  EXPECT_EQ(word.value(), bytes.value());
}

TEST(StateDigest, EmptyBooksAgreeWhateverTheCapacity) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> small(s1, 4);
  MatchingEngine<RecordingSink> large(s2, 4096);
  EXPECT_EQ(checksum(small), checksum(large));
  EXPECT_TRUE(canonical(small).orders.empty());
}

TEST(StateDigest, FreshEnginesFedTheSameRequestsAgree) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> a(s1, 64), b(s2, 64);
  run(a, scenario());
  run(b, scenario());
  EXPECT_EQ(canonical(a), canonical(b));
  EXPECT_EQ(checksum(a), checksum(b));
}

TEST(StateDigest, CanonicalOrderIsSymbolSideBestPriceThenFifo) {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine(sink, 64);
  run(engine, scenario());
  const auto state = canonical(engine);
  ASSERT_EQ(state.orders.size(), 7U);
  std::vector<OrderId> ids;
  for (const auto& o : state.orders) ids.push_back(o.id);
  // Symbol 1 bids: 1000 holds 2 then 1 (its size-up lost priority), then 999.
  // Asks 1002 (the iceberg the market buy hit) before 1003. Symbol 2: 6 after
  // 9's partial fill. Symbol 3: 10 alone.
  EXPECT_EQ(ids, (std::vector<OrderId>{2, 1, 3, 5, 4, 6, 10}));
  // The market buy took one 6-lot slice and 2 of the next: 4 shown, 28 hidden.
  EXPECT_EQ(state.orders[3].shown, 4U);
  EXPECT_EQ(state.orders[3].hidden, 28U);
  EXPECT_EQ(state.orders[3].priority, 4U);  // Refreshed after 1's re-entry.
  for (std::size_t i = 1; i < state.orders.size(); ++i)
    EXPECT_TRUE(state_detail::before(state.orders[i - 1], state.orders[i]));
}

TEST(StateDigest, OneAlteredQuantityChangesOnlyItsSymbolDigest) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> a(s1, 64), b(s2, 64);
  auto requests = scenario();
  run(a, requests);
  std::get<NewOrder>(requests[5]).qty += 1;  // Order 6, symbol 2.
  run(b, requests);
  EXPECT_NE(checksum(a), checksum(b));
  const auto da = symbol_checksums(canonical(a));
  const auto db = symbol_checksums(canonical(b));
  for (Symbol s = 1; s <= kMaxSymbol; ++s) EXPECT_EQ(da[s - 1] != db[s - 1], s == 2) << s;
}

TEST(StateDigest, OptimizedAndTreeEnginesAgree) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink, true> flat(s1, 64);
  MatchingEngine<RecordingSink, false> tree(s2, 64);
  run(flat, scenario());
  run(tree, scenario());
  EXPECT_EQ(canonical(flat), canonical(tree));
  EXPECT_EQ(checksum(flat), checksum(tree));
}

TEST(StateDigest, SnapshotRestoreKeepsTheChecksumDespiteNewSequenceNumbers) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> live(s1, 64), restored(s2, 64);
  run(live, scenario());
  // Burn sequence numbers in the target first so its counter differs.
  restored.process(limit(99, 4, Side::Buy, 10, 1));
  restored.process(CancelOrder{99, 4, 1});
  for (const auto& r : live.snapshot()) ASSERT_TRUE(restored.restore(r));
  EXPECT_EQ(checksum(live), checksum(restored));
}

TEST(StateDigest, FifoOrderWithinALevelIsState) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> a(s1, 8), b(s2, 8);
  run(a, {limit(1, 1, Side::Buy, 100, 5), limit(2, 1, Side::Buy, 100, 5)});
  run(b, {limit(2, 1, Side::Buy, 100, 5), limit(1, 1, Side::Buy, 100, 5)});
  EXPECT_NE(checksum(a), checksum(b));
}

TEST(StateDigest, PriorityAcrossSidesIsStateBecauseUncrossUsesIt) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> a(s1, 8), b(s2, 8);
  run(a, {limit(1, 1, Side::Buy, 100, 5), limit(2, 1, Side::Sell, 101, 5)});
  run(b, {limit(2, 1, Side::Sell, 101, 5), limit(1, 1, Side::Buy, 100, 5)});
  EXPECT_NE(checksum(a), checksum(b));
}

TEST(StateDigest, HiddenIcebergReserveIsState) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> a(s1, 8), b(s2, 8);
  run(a, {limit(1, 1, Side::Sell, 100, 30, 1, 10)});
  run(b, {limit(1, 1, Side::Sell, 100, 40, 1, 10)});
  ASSERT_EQ(a.snapshot().front().shown, b.snapshot().front().shown);
  EXPECT_NE(checksum(a), checksum(b));
  EXPECT_EQ(canonical(a).orders.front().hidden, 20U);
}

TEST(StateDigest, PhaseAndAllocationAreState) {
  RecordingSink s1, s2, s3;
  MatchingEngine<RecordingSink> plain(s1, 8), auction(s2, 8), prorata(s3, 8);
  const auto base = checksum(plain);
  ASSERT_TRUE(auction.start_auction(3));
  ASSERT_TRUE(prorata.set_allocation(3, {Allocation::Kind::ProRata, 0}));
  EXPECT_NE(checksum(auction), base);
  EXPECT_NE(checksum(prorata), base);
  EXPECT_NE(checksum(auction), checksum(prorata));
  ASSERT_TRUE(auction.uncross(3, 0));
  EXPECT_EQ(checksum(auction), base);
}

TEST(StateDigest, ShardedEnginesMatchOneEngine) {
  RecordingSink s0, s1, sa;
  MatchingEngine<RecordingSink> shard0(s0, 64), shard1(s1, 64), single(sa, 64);
  ASSERT_TRUE(shard1.set_allocation(1, {Allocation::Kind::Split, 40}));
  ASSERT_TRUE(single.set_allocation(1, {Allocation::Kind::Split, 40}));
  for (const auto& r : scenario()) {
    const auto symbol = std::visit([](const auto& q) { return q.symbol; }, r);
    (symbol % 2 ? shard1 : shard0).process(r);
    single.process(r);
  }
  auto resting = shard0.snapshot();
  const auto other = shard1.snapshot();
  resting.insert(resting.end(), other.begin(), other.end());
  SymbolStates symbols{};
  for (Symbol s = 1; s <= kMaxSymbol; ++s) {
    const auto& owner = s % 2 ? shard1 : shard0;
    symbols[s - 1] = {owner.phase(s), owner.allocation(s)};
  }
  EXPECT_EQ(checksum(canonical(resting, symbols)), checksum(single));
}

TEST(StateDigest, DescribeListsSettingsAndOrdersInCanonicalOrder) {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine(sink, 8);
  ASSERT_TRUE(engine.set_allocation(2, {Allocation::Kind::Split, 40}));
  run(engine, {limit(1, 1, Side::Sell, 101, 30, 7, 10), limit(2, 1, Side::Buy, 100, 5, 8)});
  EXPECT_EQ(describe(canonical(engine)),
            "symbol 1 continuous fifo orders=2\n"
            "  buy 100 #1 id=2 account=8 shown=5 hidden=0 display=0 stp=none\n"
            "  sell 101 #0 id=1 account=7 shown=10 hidden=20 display=10 stp=none\n"
            "symbol 2 continuous split40 orders=0\n");
}

TEST(StateDigest, FirstDifferenceNamesTheDivergingOrder) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> a(s1, 64), b(s2, 64);
  auto requests = scenario();
  run(a, requests);
  EXPECT_EQ(first_difference(canonical(a), canonical(a)), std::nullopt);
  std::get<NewOrder>(requests[5]).qty += 1;
  run(b, requests);
  EXPECT_EQ(first_difference(canonical(a), canonical(b)),
            "symbol 2: order 0: expected sell 500 #0 id=6 account=6 shown=7 hidden=0 "
            "display=0 stp=none, got sell 500 #0 id=6 account=6 shown=8 hidden=0 display=0 "
            "stp=none");
}

TEST(StateDigest, FirstDifferenceReportsMissingOrdersAndSettings) {
  RecordingSink s1, s2;
  MatchingEngine<RecordingSink> a(s1, 8), b(s2, 8);
  run(a, {limit(1, 4, Side::Buy, 100, 5), limit(2, 4, Side::Buy, 99, 5)});
  run(b, {limit(1, 4, Side::Buy, 100, 5)});
  EXPECT_EQ(first_difference(canonical(a), canonical(b)),
            "symbol 4: order 1: missing buy 99 #1 id=2 account=1 shown=5 hidden=0 display=0 "
            "stp=none");
  EXPECT_EQ(first_difference(canonical(b), canonical(a)).value().substr(0, 31),
            "symbol 4: order 1: unexpected b");
  ASSERT_TRUE(b.start_auction(4));
  EXPECT_EQ(first_difference(canonical(a), canonical(b)),
            "symbol 4: expected continuous fifo, got auction fifo");
}

TEST(StateDigest, RejectsSymbolsOutsideTheRange) {
  const std::vector<RestingOrder> bad{{limit(1, kMaxSymbol + 1, Side::Buy, 10, 1), 1}};
  EXPECT_THROW((void)canonical(bad), std::out_of_range);
}
}  // namespace
}  // namespace ome
