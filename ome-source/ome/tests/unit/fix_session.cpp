#include <gtest/gtest.h>

#include "ome/protocol/fix_session.hpp"

namespace ome::fix {
namespace {
using namespace std::chrono_literals;
using Steady = Session::Steady;
const Steady t0{};

// A session with a frozen wall clock, plus helpers that play the client side.
struct Harness {
  Session session{SessionConfig{"OME", "CLIENT"}, nullptr, [] {
                    return std::chrono::sys_days{std::chrono::year{2026} / 12 / 23} + 10h;
                  }};
  std::uint64_t client_seq = 1;

  Message from_client(std::string_view type, std::uint64_t seq) {
    Message m(type);
    m.set(tag::SenderCompID, "CLIENT").set(tag::TargetCompID, "OME").set(tag::MsgSeqNum, seq);
    m.set(tag::SendingTime, "20261223-10:00:00.000");
    return m;
  }
  Message next(std::string_view type) { return from_client(type, client_seq++); }
  Session::Result feed(const Message& m, Steady now = t0) { return session.on_message(m, now); }
  Session::Result logon(int heartbeat = 30) {
    auto m = next(msg::Logon);
    m.set(tag::EncryptMethod, 0).set(tag::HeartBtInt, heartbeat);
    return feed(m);
  }
};

Message decoded(const std::string& wire) {
  auto parsed = parse(wire);
  EXPECT_EQ(parsed.status, Status::Ok) << printable(wire);
  EXPECT_EQ(parsed.consumed, wire.size());
  return parsed.message;
}
// "type:seq" of every outbound message, e.g. "A:1 2:2".
std::string kinds(const Session::Result& r) {
  std::string s;
  for (const auto& w : r.out) {
    auto m = decoded(w);
    if (!s.empty()) s += ' ';
    s += std::string(m.type()) + ":" + std::string(m.get(tag::MsgSeqNum).value_or("?"));
  }
  return s;
}

TEST(FixSession, LogonReplyGoldenBytes) {
  Harness h;
  auto r = h.logon();
  ASSERT_EQ(r.out.size(), 1u);
  EXPECT_EQ(printable(r.out[0]),
            "8=FIX.4.4|9=64|35=A|49=OME|56=CLIENT|34=1|52=20261223-10:00:00.000|98=0|108=30|"
            "10=131|");
  EXPECT_FALSE(r.disconnect);
  EXPECT_TRUE(h.session.logged_on());
  EXPECT_EQ(h.session.next_in(), 2u);
  EXPECT_EQ(h.session.next_out(), 2u);
}

TEST(FixSession, FirstMessageMustBeLogon) {
  Harness h;
  auto r = h.feed(h.next(msg::Heartbeat));
  EXPECT_TRUE(r.out.empty());
  EXPECT_TRUE(r.disconnect);
  EXPECT_FALSE(h.session.logged_on());
}

TEST(FixSession, LogonValidation) {
  for (auto [encrypt, heartbeat] : {std::pair{"0", "0"}, {"0", "301"}, {"1", "30"}, {"0", "x"}}) {
    Harness h;
    auto m = h.next(msg::Logon);
    m.set(tag::EncryptMethod, encrypt).set(tag::HeartBtInt, heartbeat);
    auto r = h.feed(m);
    EXPECT_EQ(kinds(r), "5:1");
    EXPECT_TRUE(r.disconnect);
    EXPECT_FALSE(h.session.logged_on());
  }
}

TEST(FixSession, WrongCompIdDisconnects) {
  Harness h;
  auto m = h.next(msg::Logon);
  m.set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30).set(tag::SenderCompID, "OTHER");
  EXPECT_TRUE(h.feed(m).disconnect);
  Harness g;
  g.logon();
  auto bad = g.next(msg::Heartbeat);
  bad.set(tag::TargetCompID, "NOT-OME");
  auto r = g.feed(bad);
  EXPECT_EQ(kinds(r), "3:2 5:3");
  EXPECT_EQ(decoded(r.out[0]).get(tag::SessionRejectReason), "9");
  EXPECT_TRUE(r.disconnect);
}

TEST(FixSession, MissingSequenceNumberDisconnects) {
  Harness h;
  h.logon();
  auto m = h.next(msg::Heartbeat);
  m.erase(tag::MsgSeqNum);
  EXPECT_TRUE(h.feed(m).disconnect);
}

TEST(FixSession, TestRequestIsAnsweredWithItsId) {
  Harness h;
  h.logon();
  auto tr = h.next(msg::TestRequest);
  tr.set(tag::TestReqID, "ping-7");
  auto r = h.feed(tr);
  ASSERT_EQ(kinds(r), "0:2");
  EXPECT_EQ(decoded(r.out[0]).get(tag::TestReqID), "ping-7");
}

TEST(FixSession, ApplicationMessagesAreDelivered) {
  Harness h;
  h.logon();
  auto order = h.next(msg::NewOrderSingle);
  order.set(tag::ClOrdID, "a1");
  auto r = h.feed(order);
  EXPECT_TRUE(r.out.empty());
  ASSERT_EQ(r.app.size(), 1u);
  EXPECT_EQ(r.app[0].get(tag::ClOrdID), "a1");
  EXPECT_EQ(h.session.next_in(), 3u);
}

TEST(FixSession, GapTriggersOneResendRequestAndDropsTheMessage) {
  Harness h;
  h.logon();
  auto lost = h.next(msg::NewOrderSingle);  // seq 2, never arrives.
  lost.set(tag::ClOrdID, "a1");
  auto third = h.next(msg::NewOrderSingle);
  third.set(tag::ClOrdID, "a2");
  auto r = h.feed(third);
  ASSERT_EQ(kinds(r), "2:2");
  auto rr = decoded(r.out[0]);
  EXPECT_EQ(rr.get(tag::BeginSeqNo), "2");
  EXPECT_EQ(rr.get(tag::EndSeqNo), "0");
  EXPECT_TRUE(r.app.empty());
  EXPECT_EQ(h.session.next_in(), 2u);
  // Another message beyond the gap does not repeat the request.
  auto fourth = h.next(msg::Heartbeat);
  EXPECT_TRUE(h.feed(fourth).out.empty());
  // The client resends 2..4. Each is delivered once, in order.
  std::vector<std::string> delivered;
  for (auto m : {lost, third, fourth}) {
    m.set(tag::PossDupFlag, true).set(tag::OrigSendingTime, "20261223-09:59:59.000");
    for (auto& app : h.feed(m).app) delivered.emplace_back(*app.get(tag::ClOrdID));
  }
  EXPECT_EQ(delivered, (std::vector<std::string>{"a1", "a2"}));
  EXPECT_EQ(h.session.next_in(), 5u);
  // A later gap asks again.
  h.client_seq++;
  EXPECT_EQ(kinds(h.feed(h.next(msg::Heartbeat))), "2:3");
}

TEST(FixSession, TooLowWithoutPossDupDisconnects) {
  Harness h;
  h.logon();
  h.feed(h.next(msg::Heartbeat));
  auto r = h.feed(h.from_client(msg::Heartbeat, 2));
  EXPECT_EQ(kinds(r), "5:2");
  EXPECT_EQ(decoded(r.out[0]).get(tag::Text), "MsgSeqNum too low, expecting 3 but received 2");
  EXPECT_TRUE(r.disconnect);
}

TEST(FixSession, PossibleDuplicatesBelowExpectedAreIgnored) {
  Harness h;
  h.logon();
  auto order = h.next(msg::NewOrderSingle);
  order.set(tag::ClOrdID, "a1");
  EXPECT_EQ(h.feed(order).app.size(), 1u);
  order.set(tag::PossDupFlag, true).set(tag::OrigSendingTime, "20261223-10:00:00.000");
  auto r = h.feed(order);
  EXPECT_TRUE(r.app.empty());
  EXPECT_TRUE(r.out.empty());
  EXPECT_FALSE(r.disconnect);
}

TEST(FixSession, PossDupNeedsOrigSendingTime) {
  Harness h;
  h.logon();
  auto m = h.next(msg::NewOrderSingle);
  m.set(tag::PossDupFlag, true);
  auto r = h.feed(m);
  ASSERT_EQ(kinds(r), "3:2");
  auto rej = decoded(r.out[0]);
  EXPECT_EQ(rej.get(tag::RefTagID), "122");
  EXPECT_EQ(rej.get(tag::SessionRejectReason), "1");
  EXPECT_TRUE(r.app.empty());
  EXPECT_EQ(h.session.next_in(), 3u);
}

TEST(FixSession, ResendReplaysApplicationMessagesAndGapFillsAdmin) {
  Harness h;
  h.logon();  // Our 1: Logon.
  for (auto id : {"x1", "x2"})
    h.session.send(Message(msg::ExecutionReport).set(tag::ClOrdID, id), t0);  // 2, 3.
  h.session.send(Message(msg::Heartbeat), t0);                               // 4.
  h.session.send(Message(msg::ExecutionReport).set(tag::ClOrdID, "x3"), t0);  // 5.
  auto rr = h.next(msg::ResendRequest);
  rr.set(tag::BeginSeqNo, 1).set(tag::EndSeqNo, 0);
  auto r = h.feed(rr);
  EXPECT_EQ(kinds(r), "4:1 8:2 8:3 4:4 8:5");
  auto gap = decoded(r.out[0]);
  EXPECT_EQ(gap.get(tag::GapFillFlag), "Y");
  EXPECT_EQ(gap.get(tag::NewSeqNo), "2");
  EXPECT_EQ(gap.get(tag::PossDupFlag), "Y");
  auto again = decoded(r.out[1]);
  EXPECT_EQ(again.get(tag::ClOrdID), "x1");
  EXPECT_EQ(again.get(tag::PossDupFlag), "Y");
  EXPECT_EQ(again.get(tag::OrigSendingTime), "20261223-10:00:00.000");
  EXPECT_EQ(decoded(r.out[3]).get(tag::NewSeqNo), "5");
  // Resending does not consume new sequence numbers.
  EXPECT_EQ(h.session.next_out(), 6u);
  // A bounded range.
  auto part = h.next(msg::ResendRequest);
  part.set(tag::BeginSeqNo, 3).set(tag::EndSeqNo, 4);
  EXPECT_EQ(kinds(h.feed(part)), "8:3 4:4");
  // Beyond what was sent: nothing to do.
  auto beyond = h.next(msg::ResendRequest);
  beyond.set(tag::BeginSeqNo, 50).set(tag::EndSeqNo, 0);
  EXPECT_TRUE(h.feed(beyond).out.empty());
  auto bad = h.next(msg::ResendRequest);
  bad.set(tag::BeginSeqNo, 5).set(tag::EndSeqNo, 2);
  EXPECT_EQ(kinds(h.feed(bad)), "3:6");
}

TEST(FixSession, ResendRequestIsHonouredAcrossAGap) {
  Harness h;
  h.logon();
  h.session.send(Message(msg::ExecutionReport).set(tag::ClOrdID, "x1"), t0);
  h.client_seq = 5;
  auto rr = h.next(msg::ResendRequest);
  rr.set(tag::BeginSeqNo, 2).set(tag::EndSeqNo, 0);
  // Our resend of 2, then our own request for the client's missing 2..4.
  EXPECT_EQ(kinds(h.feed(rr)), "8:2 2:3");
}

TEST(FixSession, IncomingGapFillAdvancesExpected) {
  Harness h;
  h.logon();
  auto gf = h.next(msg::SequenceReset);
  gf.set(tag::GapFillFlag, true).set(tag::NewSeqNo, 10);
  EXPECT_TRUE(h.feed(gf).out.empty());
  EXPECT_EQ(h.session.next_in(), 10u);
  auto back = h.from_client(msg::SequenceReset, 10);
  back.set(tag::GapFillFlag, true).set(tag::NewSeqNo, 9);
  EXPECT_EQ(kinds(h.feed(back)), "3:2");
}

TEST(FixSession, ResetModeIgnoresItsOwnSequenceNumber) {
  Harness h;
  h.logon();
  auto reset = h.from_client(msg::SequenceReset, 99);
  reset.set(tag::NewSeqNo, 20);
  EXPECT_TRUE(h.feed(reset).out.empty());
  EXPECT_EQ(h.session.next_in(), 20u);
  reset.set(tag::NewSeqNo, 5);
  EXPECT_EQ(kinds(h.feed(reset)), "3:2");
  EXPECT_EQ(h.session.next_in(), 20u);
}

TEST(FixSession, LogoutHandshake) {
  Harness h;
  h.logon();
  auto r = h.feed(h.next(msg::Logout));
  EXPECT_EQ(kinds(r), "5:2");
  EXPECT_TRUE(r.disconnect);
  // We initiate: the peer's Logout reply closes without another Logout.
  Harness g;
  g.logon();
  EXPECT_EQ(decoded(g.session.logout("bye", t0)).type(), msg::Logout);
  auto reply = g.feed(g.next(msg::Logout));
  EXPECT_TRUE(reply.out.empty());
  EXPECT_TRUE(reply.disconnect);
}

TEST(FixSession, HeartbeatsTestRequestAndTimeout) {
  Harness h;
  h.logon(10);
  EXPECT_TRUE(h.session.on_timer(t0 + 9s).out.empty());
  EXPECT_EQ(kinds(h.session.on_timer(t0 + 10s)), "0:2");
  // Silence from the client for 1.2 intervals: probe it once.
  auto probe = h.session.on_timer(t0 + 12s);
  ASSERT_EQ(kinds(probe), "1:3");
  const auto id = std::string(*decoded(probe.out[0]).get(tag::TestReqID));
  EXPECT_TRUE(h.session.on_timer(t0 + 13s).out.empty());
  // The answer clears the probe.
  auto hb = h.next(msg::Heartbeat);
  hb.set(tag::TestReqID, id);
  h.feed(hb, t0 + 14s);
  EXPECT_FALSE(h.session.on_timer(t0 + 26s).disconnect);  // Probes again instead.
  auto timeout = h.session.on_timer(t0 + 37s);
  EXPECT_TRUE(timeout.disconnect);
  EXPECT_EQ(decoded(timeout.out.back()).get(tag::Text), "TestRequest not answered");
}

TEST(FixSession, ReconnectKeepsSequenceNumbersAndQueuedReports) {
  Harness h;
  h.logon();
  h.feed(h.next(msg::Heartbeat));
  h.session.disconnected();
  EXPECT_FALSE(h.session.logged_on());
  // A fill while the client is away still gets a number and is kept.
  h.session.send(Message(msg::ExecutionReport).set(tag::ClOrdID, "late"), t0);  // 2.
  auto r = h.logon();
  EXPECT_EQ(kinds(r), "A:3");
  EXPECT_EQ(h.session.next_in(), 4u);
  // The client expected our 2 and sees 3, so it asks; the report comes back.
  auto rr = h.next(msg::ResendRequest);
  rr.set(tag::BeginSeqNo, 2).set(tag::EndSeqNo, 0);
  auto resent = h.feed(rr);
  EXPECT_EQ(kinds(resent), "8:2 4:3");
  EXPECT_EQ(decoded(resent.out[0]).get(tag::ClOrdID), "late");
}

TEST(FixSession, LogonAboveExpectedAsksForTheGap) {
  Harness h;
  h.logon();
  h.session.disconnected();
  h.client_seq = 6;  // Client sent 2..5 that we never saw.
  auto r = h.logon();
  EXPECT_EQ(kinds(r), "A:2 2:3");
  EXPECT_EQ(decoded(r.out[1]).get(tag::BeginSeqNo), "2");
  EXPECT_TRUE(h.session.logged_on());
  EXPECT_EQ(h.session.next_in(), 2u);
  // The client resends 2..5 as a gap fill and also gap-fills its Logon (6).
  auto gf = h.from_client(msg::SequenceReset, 2);
  gf.set(tag::GapFillFlag, true).set(tag::NewSeqNo, 7).set(tag::PossDupFlag, true);
  h.feed(gf);
  EXPECT_EQ(h.session.next_in(), 7u);
  EXPECT_EQ(h.feed(h.from_client(msg::NewOrderSingle, 7)).app.size(), 1u);
}

TEST(FixSession, LogonBelowExpectedIsRefused) {
  Harness h;
  h.logon();
  h.feed(h.next(msg::Heartbeat));
  h.session.disconnected();
  h.client_seq = 2;
  auto r = h.logon();
  EXPECT_TRUE(r.disconnect);
  EXPECT_FALSE(h.session.logged_on());
}

TEST(FixSession, ResetSeqNumFlagStartsOver) {
  Harness h;
  h.logon();
  h.session.send(Message(msg::ExecutionReport).set(tag::ClOrdID, "x"), t0);
  h.session.disconnected();
  h.client_seq = 1;
  auto m = h.next(msg::Logon);
  m.set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30).set(tag::ResetSeqNumFlag, true);
  auto r = h.feed(m);
  ASSERT_EQ(kinds(r), "A:1");
  EXPECT_EQ(decoded(r.out[0]).get(tag::ResetSeqNumFlag), "Y");
  EXPECT_EQ(h.session.next_in(), 2u);
  EXPECT_TRUE(h.session.store().load(1, 100).empty());
  // The flag needs MsgSeqNum 1.
  Harness g;
  auto bad = g.from_client(msg::Logon, 3);
  bad.set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30).set(tag::ResetSeqNumFlag, true);
  EXPECT_TRUE(g.feed(bad).disconnect);
}

TEST(FixSession, SecondLogonDisconnects) {
  Harness h;
  h.logon();
  EXPECT_TRUE(h.logon().disconnect);
}
}  // namespace
}  // namespace ome::fix
