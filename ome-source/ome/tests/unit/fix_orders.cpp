#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"
#include "ome/protocol/fix_orders.hpp"

namespace ome::fix {
namespace {
// The router with a real engine behind it, counting what reaches the engine.
struct Harness {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine{sink, 1024};
  std::vector<Request> submitted;
  OrderRouter router{[this](const Request& r) {
    submitted.push_back(r);
    sink.events.clear();
    engine.process(r);
    return sink.events;
  }};
  std::vector<Outbound> send(const std::string& session, const Message& m) {
    return router.on_message(session, m);
  }
};

Message order(std::string_view clordid, char side, Quantity qty, Price price,
              std::string_view tif = "1") {
  Message m(msg::NewOrderSingle);
  m.set(tag::MsgSeqNum, 5).set(tag::ClOrdID, clordid).set(tag::Symbol, 1).set(tag::Side, side);
  m.set(tag::OrderQty, qty).set(tag::TimeInForce, tif).set(tag::Account, 7);
  if (price) m.set(tag::OrdType, '2').set(tag::Price, price);
  else m.set(tag::OrdType, '1');
  return m;
}
Message cancel(std::string_view clordid, std::string_view orig, char side = '1') {
  Message m(msg::OrderCancelRequest);
  m.set(tag::ClOrdID, clordid).set(tag::OrigClOrdID, orig).set(tag::Symbol, 1);
  return m.set(tag::Side, side);
}
Message replace(std::string_view clordid, std::string_view orig, Quantity qty, Price price) {
  Message m(msg::OrderCancelReplaceRequest);
  m.set(tag::ClOrdID, clordid).set(tag::OrigClOrdID, orig).set(tag::Symbol, 1);
  m.set(tag::Side, '1').set(tag::OrderQty, qty).set(tag::OrdType, '2').set(tag::Price, price);
  return m;
}
std::string field(const Outbound& o, int t) { return std::string(o.message.get(t).value_or("-")); }
// "ExecType/OrdStatus cum/leaves" for compact assertions.
std::string summary(const Outbound& o) {
  return o.session + ":" + std::string(o.message.type()) + " " + field(o, tag::ExecType) + "/" +
         field(o, tag::OrdStatus) + " " + field(o, tag::CumQty) + "/" + field(o, tag::LeavesQty);
}
std::vector<std::string> summaries(const std::vector<Outbound>& out) {
  std::vector<std::string> s;
  for (const auto& o : out) s.push_back(summary(o));
  return s;
}

TEST(FixOrders, RestingLimitIsAcknowledged) {
  Harness h;
  auto out = h.send("A", order("a1", '1', 10, 1000));
  ASSERT_EQ(out.size(), 1u);
  const auto& m = out[0].message;
  EXPECT_EQ(summary(out[0]), "A:8 0/0 0/10");
  EXPECT_EQ(m.get(tag::ClOrdID), "a1");
  EXPECT_EQ(m.get_int<OrderId>(tag::OrderID), kGatewayIdBase);
  EXPECT_EQ(m.get(tag::Price), "1000");
  EXPECT_EQ(m.get(tag::Symbol), "1");
  EXPECT_EQ(m.get(tag::Side), "1");
  ASSERT_EQ(h.submitted.size(), 1u);
  const auto& n = std::get<NewOrder>(h.submitted[0]);
  EXPECT_EQ(n, (NewOrder{kGatewayIdBase, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 1000,
                         10, 7}));
  EXPECT_EQ(h.router.live_orders(), 1u);
}

TEST(FixOrders, FillsAreReportedToBothSessions) {
  Harness h;
  h.send("A", order("a1", '2', 10, 1000));
  auto out = h.send("B", order("b1", '1', 4, 1005));
  EXPECT_EQ(summaries(out), (std::vector<std::string>{"B:8 0/0 0/4", "A:8 F/1 4/6",
                                                      "B:8 F/2 4/0"}));
  EXPECT_EQ(field(out[1], tag::LastPx), "1000");
  EXPECT_EQ(field(out[1], tag::LastQty), "4");
  EXPECT_EQ(field(out[1], tag::ClOrdID), "a1");
  EXPECT_EQ(field(out[2], tag::AvgPx), "1000");
  EXPECT_NE(field(out[1], tag::ExecID), field(out[2], tag::ExecID));
  EXPECT_EQ(h.router.live_orders(), 1u);  // b1 is done, a1 rests with 6.
}

TEST(FixOrders, AveragePriceAcrossLevels) {
  Harness h;
  h.send("A", order("a1", '2', 1, 1000));
  h.send("A", order("a2", '2', 2, 1001));
  auto out = h.send("B", order("b1", '1', 3, 1001));
  ASSERT_FALSE(out.empty());
  // (1000 + 2 * 1001) / 3 = 1000.666666...
  EXPECT_EQ(field(out.back(), tag::AvgPx), "1000.666666");
  EXPECT_EQ(field(out.back(), tag::OrdStatus), "2");
}

TEST(FixOrders, DuplicateClOrdIDNeverReachesTheEngine) {
  Harness h;
  h.send("A", order("a1", '1', 10, 1000));
  auto out = h.send("A", order("a1", '1', 10, 1000));
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(summary(out[0]), "A:8 8/8 0/0");
  EXPECT_EQ(field(out[0], tag::OrdRejReason), "6");
  EXPECT_EQ(field(out[0], tag::OrderID), "NONE");
  EXPECT_EQ(h.submitted.size(), 1u);
}

TEST(FixOrders, ResentOrderAfterAFillCannotTradeAgain) {
  Harness h;
  h.send("A", order("a1", '2', 10, 1000));
  h.send("B", order("b1", '1', 5, 1000));
  // B resends b1 (say, after a reconnect). Five units must remain on a1.
  auto out = h.send("B", order("b1", '1', 5, 1000));
  EXPECT_EQ(summaries(out), (std::vector<std::string>{"B:8 8/8 0/0"}));
  EXPECT_EQ(h.engine.find(kGatewayIdBase)->qty, 5u);
}

TEST(FixOrders, ClOrdIDsAreScopedToTheSession) {
  Harness h;
  EXPECT_EQ(summary(h.send("A", order("x", '1', 1, 900))[0]), "A:8 0/0 0/1");
  EXPECT_EQ(summary(h.send("B", order("x", '1', 1, 900))[0]), "B:8 0/0 0/1");
  // B cannot cancel A's order by naming its ClOrdID: B's own "x" is cancelled.
  auto out = h.send("B", cancel("c", "x"));
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].session, "B");
  EXPECT_EQ(field(out[0], tag::OrderID), std::to_string(kGatewayIdBase + 1));
}

TEST(FixOrders, MissingAndMalformedFieldsGetSessionRejects) {
  Harness h;
  struct Case {
    int erase;
    int set;
    const char* value;
    int ref;
    int reason;
  };
  for (auto c : {Case{tag::ClOrdID, 0, "", tag::ClOrdID, 1},
                 Case{tag::Symbol, 0, "", tag::Symbol, 1},
                 Case{tag::OrderQty, 0, "", tag::OrderQty, 1},
                 Case{tag::Price, 0, "", tag::Price, 1},
                 Case{0, tag::Side, "3", tag::Side, 5},
                 Case{0, tag::OrdType, "3", tag::OrdType, 5},
                 Case{0, tag::TimeInForce, "6", tag::TimeInForce, 5},
                 Case{0, tag::Price, "10.5", tag::Price, 6},
                 Case{0, tag::OrderQty, "0", tag::OrderQty, 5},
                 Case{0, tag::OrderQty, "-1", tag::OrderQty, 6},
                 Case{0, tag::Symbol, "ABC", tag::Symbol, 6},
                 Case{0, tag::Account, "x", tag::Account, 6},
                 Case{0, tag::SelfTradePrevention, "3", tag::SelfTradePrevention, 5}}) {
    auto m = order("bad", '1', 10, 1000);
    if (c.erase) m.erase(c.erase);
    if (c.set) m.set(c.set, std::string(c.value));
    auto out = h.send("A", m);
    ASSERT_EQ(out.size(), 1u);
    const auto& r = out[0].message;
    EXPECT_EQ(r.type(), msg::Reject);
    EXPECT_EQ(r.get_int<int>(tag::RefTagID), c.ref) << c.ref;
    EXPECT_EQ(r.get_int<int>(tag::SessionRejectReason), c.reason) << c.ref;
    EXPECT_EQ(r.get(tag::RefSeqNum), "5");
    EXPECT_EQ(r.get(tag::RefMsgType), "D");
  }
  EXPECT_TRUE(h.submitted.empty());
  // A rejected message does not use up its ClOrdID.
  EXPECT_FALSE(h.router.used("A", "bad"));
}

TEST(FixOrders, UnsupportedMessageType) {
  Harness h;
  auto out = h.send("A", Message("AE"));
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].message.get(tag::SessionRejectReason), "11");
}

TEST(FixOrders, EngineRejectBecomesExecutionReport) {
  Harness h;
  auto m = order("a1", '1', 10, 70000);  // Above kMaxPrice.
  auto out = h.send("A", m);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(summary(out[0]), "A:8 8/8 0/0");
  EXPECT_EQ(field(out[0], tag::OrdRejReason), "11");
  EXPECT_EQ(h.router.live_orders(), 0u);
  m.set(tag::ClOrdID, "a2").set(tag::Symbol, 17);
  EXPECT_EQ(field(h.send("A", m)[0], tag::ExecType), "8");
}

TEST(FixOrders, IocRemainderIsCancelled) {
  Harness h;
  h.send("A", order("a1", '2', 3, 1000));
  auto out = h.send("B", order("b1", '1', 5, 1000, "3"));
  EXPECT_EQ(summaries(out), (std::vector<std::string>{"B:8 0/0 0/5", "A:8 F/2 3/0",
                                                      "B:8 F/1 3/2", "B:8 4/4 3/0"}));
  EXPECT_EQ(field(out.back(), tag::Text), "not filled");
  EXPECT_EQ(h.router.live_orders(), 0u);
}

TEST(FixOrders, MarketOrderAndFok) {
  Harness h;
  h.send("A", order("a1", '2', 3, 1000));
  auto fok = h.send("B", order("b1", '1', 5, 1000, "4"));
  EXPECT_EQ(summaries(fok), (std::vector<std::string>{"B:8 8/8 0/0"}));
  auto market = h.send("B", order("b2", '1', 2, 0, "3"));
  EXPECT_EQ(summaries(market),
            (std::vector<std::string>{"B:8 0/0 0/2", "A:8 F/1 2/1", "B:8 F/2 2/0"}));
  EXPECT_EQ(std::get<NewOrder>(h.submitted.back()).type, OrderType::Market);
}

TEST(FixOrders, IcebergFromMaxFloor) {
  Harness h;
  auto m = order("a1", '2', 10, 1000);
  m.set(tag::MaxFloor, 2);
  h.send("A", m);
  EXPECT_EQ(std::get<NewOrder>(h.submitted[0]).display, 2u);
  auto out = h.send("B", order("b1", '1', 7, 1000));
  // The aggressor trades through successive slices of the iceberg.
  EXPECT_EQ(field(out.back(), tag::CumQty), "7");
  EXPECT_EQ(h.router.order(kGatewayIdBase)->leaves, 3u);
}

TEST(FixOrders, CancelReportsTheNewAndOriginalClOrdID) {
  Harness h;
  h.send("A", order("a1", '1', 10, 1000));
  auto out = h.send("A", cancel("a2", "a1"));
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(summary(out[0]), "A:8 4/4 0/0");
  EXPECT_EQ(field(out[0], tag::ClOrdID), "a2");
  EXPECT_EQ(field(out[0], tag::OrigClOrdID), "a1");
  EXPECT_EQ(std::get<CancelOrder>(h.submitted.back()), (CancelOrder{kGatewayIdBase, 1, 7}));
  EXPECT_EQ(h.router.live_orders(), 0u);
}

TEST(FixOrders, CancelRejects) {
  Harness h;
  auto unknown = h.send("A", cancel("c1", "nope"));
  ASSERT_EQ(unknown.size(), 1u);
  EXPECT_EQ(unknown[0].message.type(), msg::OrderCancelReject);
  EXPECT_EQ(field(unknown[0], tag::CxlRejReason), "1");
  EXPECT_EQ(field(unknown[0], tag::CxlRejResponseTo), "1");

  h.send("A", order("a1", '2', 2, 1000));
  h.send("B", order("b1", '1', 2, 1000));
  auto late = h.send("A", cancel("c2", "a1"));
  EXPECT_EQ(field(late[0], tag::CxlRejReason), "0");  // Filled: too late.

  h.send("A", order("a3", '1', 2, 900));
  auto dup = h.send("A", cancel("c2", "a3"));  // c2 already used.
  EXPECT_EQ(field(dup[0], tag::CxlRejReason), "6");
  EXPECT_EQ(h.router.live_orders(), 1u);
  auto missing = h.send("A", Message(msg::OrderCancelRequest).set(tag::ClOrdID, "c9"));
  EXPECT_EQ(missing[0].message.type(), msg::Reject);
  EXPECT_EQ(field(missing[0], tag::RefTagID), "41");
}

TEST(FixOrders, CancelChainUsesTheLatestOrAnyEarlierClOrdID) {
  Harness h;
  h.send("A", order("a1", '1', 10, 1000));
  auto r = h.send("A", replace("a2", "a1", 10, 999));
  EXPECT_EQ(summary(r[0]), "A:8 5/0 0/10");
  auto out = h.send("A", cancel("a3", "a1"));
  EXPECT_EQ(field(out[0], tag::ExecType), "4");
  EXPECT_EQ(field(out[0], tag::OrigClOrdID), "a1");
}

TEST(FixOrders, ReplaceUsesTotalOrderQuantity) {
  Harness h;
  h.send("A", order("a1", '1', 10, 1000));
  h.send("B", order("b1", '2', 4, 1000));  // a1: cum 4, leaves 6.
  // New total 8 means 4 left to trade.
  auto out = h.send("A", replace("a2", "a1", 8, 1000));
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(summary(out[0]), "A:8 5/1 4/4");
  EXPECT_EQ(field(out[0], tag::OrderQty), "8");
  EXPECT_EQ(field(out[0], tag::ClOrdID), "a2");
  EXPECT_EQ(field(out[0], tag::OrigClOrdID), "a1");
  EXPECT_EQ(std::get<ModifyOrder>(h.submitted.back()).qty, 4u);
  // At or below what has traded is refused without touching the engine.
  auto low = h.send("A", replace("a3", "a2", 4, 1000));
  EXPECT_EQ(low[0].message.type(), msg::OrderCancelReject);
  EXPECT_EQ(field(low[0], tag::CxlRejResponseTo), "2");
  EXPECT_EQ(field(low[0], tag::OrdStatus), "1");
  EXPECT_EQ(h.submitted.size(), 3u);
}

TEST(FixOrders, ReplaceThatCrossesTradesAfterTheReplacedReport) {
  Harness h;
  h.send("A", order("a1", '2', 5, 1010));
  h.send("B", order("b1", '1', 5, 1000));
  auto out = h.send("B", replace("b2", "b1", 5, 1010));
  EXPECT_EQ(summaries(out), (std::vector<std::string>{"B:8 5/0 0/5", "A:8 F/2 5/0",
                                                      "B:8 F/2 5/0"}));
  EXPECT_EQ(field(out.back(), tag::ClOrdID), "b2");
  EXPECT_EQ(h.router.live_orders(), 0u);
}

TEST(FixOrders, ReplaceRejects) {
  Harness h;
  h.send("A", order("a1", '1', 5, 1000));
  auto market = replace("a2", "a1", 5, 1000);
  market.set(tag::OrdType, '1');
  EXPECT_EQ(h.send("A", market)[0].message.type(), msg::Reject);
  auto bad_price = h.send("A", replace("a3", "a1", 5, 99999));
  EXPECT_EQ(bad_price[0].message.type(), msg::OrderCancelReject);
  EXPECT_EQ(field(bad_price[0], tag::CxlRejReason), "99");
  // The order is untouched by the refused replace.
  EXPECT_EQ(h.router.order(kGatewayIdBase)->price, 1000);
  EXPECT_EQ(h.engine.find(kGatewayIdBase)->price, 1000);
}

TEST(FixOrders, SelfTradePreventionCancelsTheTaker) {
  Harness h;
  h.send("A", order("a1", '2', 5, 1000));
  auto m = order("a2", '1', 5, 1000);
  m.set(tag::SelfTradePrevention, 1);
  auto out = h.send("A", m);
  EXPECT_EQ(summaries(out), (std::vector<std::string>{"A:8 0/0 0/5", "A:8 4/4 0/0"}));
  EXPECT_EQ(field(out.back(), tag::Text), "self-trade prevention");
}

TEST(FixOrders, AssignsSequentialEngineIds) {
  OrderRouter custom(
      [](const Request& r) { return std::vector<Event>{Accepted{std::get<NewOrder>(r).id, 1}}; },
      77);
  auto out = custom.on_message("S", order("s1", '1', 1, 1000));
  EXPECT_EQ(field(out[0], tag::OrderID), "77");
  EXPECT_EQ(custom.next_id(), 78u);
}
}  // namespace
}  // namespace ome::fix

namespace ome::fix {
namespace {
// A gateway restart: a second router replays the first one's records and
// keeps working against the same engine (the engine outlives the gateway).
TEST(FixOrdersPersistence, RestartKeepsDuplicateProtectionAndOrders) {
  Harness h;
  std::vector<std::string> log;
  h.router.set_persist([&](const std::string& r) { log.push_back(r); });
  h.send("A", order("a 1%", '2', 10, 1000));  // Space and '%' survive escaping.
  h.send("B", order("b1", '1', 4, 1000));
  h.send("A", replace("a2", "a 1%", 12, 1000));
  h.send("B", order("b2", '1', 9, 990));
  h.send("B", cancel("b3", "b2"));

  OrderRouter restarted(
      [&](const Request& r) {
        h.sink.events.clear();
        h.engine.process(r);
        return h.sink.events;
      },
      kGatewayIdBase, "R");
  for (const auto& record : log) ASSERT_TRUE(restarted.restore(record)) << record;
  EXPECT_EQ(restarted.next_id(), h.router.next_id());
  EXPECT_EQ(restarted.live_orders(), h.router.live_orders());
  ASSERT_NE(restarted.order(kGatewayIdBase), nullptr);
  EXPECT_EQ(*restarted.order(kGatewayIdBase), *h.router.order(kGatewayIdBase));
  for (auto id : {"a 1%", "a2", "b1", "b2", "b3"}) EXPECT_TRUE(restarted.used(id[0] == 'a' ? "A" : "B", id)) << id;

  // The resent order is refused; nothing reaches the engine.
  auto dup = restarted.on_message("B", order("b1", '1', 4, 1000));
  EXPECT_EQ(field(dup[0], tag::OrdRejReason), "6");
  EXPECT_EQ(h.engine.find(kGatewayIdBase)->qty, 8u);
  // A cancel of the order entered before the restart works, by either ClOrdID.
  auto c = restarted.on_message("A", cancel("a3", "a 1%"));
  ASSERT_EQ(c.size(), 1u);
  EXPECT_EQ(field(c[0], tag::ExecType), "4");
  EXPECT_EQ(field(c[0], tag::CumQty), "4");
  EXPECT_EQ(field(c[0], tag::ExecID).front(), 'R');
  // Cancelled before the restart: too late.
  EXPECT_EQ(field(restarted.on_message("B", cancel("b4", "b2"))[0], tag::CxlRejReason), "0");
  // New orders continue the ID sequence.
  auto fresh = restarted.on_message("A", order("a4", '1', 1, 900));
  EXPECT_EQ(field(fresh[0], tag::OrderID), std::to_string(kGatewayIdBase + 3));
}

TEST(FixOrdersPersistence, ClOrdIDIsRecordedBeforeTheEngineSeesTheOrder) {
  std::vector<std::string> log;
  std::size_t records_at_submit = 0;
  OrderRouter router([&](const Request& r) {
    records_at_submit = log.size();
    return std::vector<Event>{Accepted{std::get<NewOrder>(r).id, 1}};
  });
  router.set_persist([&](const std::string& r) { log.push_back(r); });
  router.on_message("A", order("a1", '1', 1, 1000));
  ASSERT_GE(records_at_submit, 2u);
  EXPECT_EQ(log[0], "U A a1");
  EXPECT_EQ(log[1], "N " + std::to_string(kGatewayIdBase + 1));
}

TEST(FixOrdersPersistence, UnreadableRecordsAreRefused) {
  OrderRouter router([](const Request&) { return std::vector<Event>{}; });
  for (auto r : {"", "X", "N", "N x", "C A a", "C A a x", "S 1 A a 1 0 7 1000 10 0 10",
                 "S 1 A a 1 2 7 1000 10 0 10 0", "S 1 A a 1 0 7 1000 10 0 -1 0"})
    EXPECT_FALSE(router.restore(r)) << r;
  EXPECT_TRUE(router.restore("S 5 A a%20b 1 1 7 1000 10 2 8 2000"));
  ASSERT_NE(router.order(5), nullptr);
  EXPECT_EQ(router.order(5)->clordid, "a b");
  EXPECT_EQ(router.order(5)->side, Side::Sell);
  EXPECT_TRUE(router.restore("S 5 A a%20b 1 1 7 1000 10 10 0 10000"));
  EXPECT_EQ(router.order(5), nullptr);
}
}  // namespace
}  // namespace ome::fix
