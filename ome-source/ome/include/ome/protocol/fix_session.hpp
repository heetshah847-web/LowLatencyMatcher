#pragma once
// FIX 4.4 session layer for the acceptor (exchange) side: logon, heartbeats,
// test requests, sequence numbers, gap detection, resend and logout.
// Transport-free and clock-injected: the caller feeds parsed messages and
// timer ticks and writes whatever comes back. See docs/protocols/fix.md.
#include <chrono>
#include <functional>
#include <map>
#include <memory>

#include "ome/protocol/fix.hpp"

namespace ome::fix {
// Sequence numbers and sent messages of one session, kept across reconnects.
// The default keeps them in memory; FileStore (fix_store.hpp) also survives a
// gateway restart.
class Store {
 public:
  virtual ~Store() = default;
  [[nodiscard]] virtual std::uint64_t next_in() const = 0;
  [[nodiscard]] virtual std::uint64_t next_out() const = 0;
  virtual void set_next_in(std::uint64_t seq) = 0;
  virtual void set_next_out(std::uint64_t seq) = 0;
  // Keeps the wire bytes of an application message sent with sequence `seq`.
  virtual void save(std::uint64_t seq, const std::string& wire) = 0;
  // Saved messages with first <= seq <= last, in order.
  [[nodiscard]] virtual std::vector<std::pair<std::uint64_t, std::string>> load(
      std::uint64_t first, std::uint64_t last) const = 0;
  // Both sequence numbers back to 1 and no saved messages.
  virtual void reset() = 0;
};

class MemoryStore : public Store {
 public:
  [[nodiscard]] std::uint64_t next_in() const override { return in_; }
  [[nodiscard]] std::uint64_t next_out() const override { return out_; }
  void set_next_in(std::uint64_t seq) override { in_ = seq; }
  void set_next_out(std::uint64_t seq) override { out_ = seq; }
  void save(std::uint64_t seq, const std::string& wire) override { sent_[seq] = wire; }
  [[nodiscard]] std::vector<std::pair<std::uint64_t, std::string>> load(
      std::uint64_t first, std::uint64_t last) const override {
    std::vector<std::pair<std::uint64_t, std::string>> out;
    for (auto it = sent_.lower_bound(first); it != sent_.end() && it->first <= last; ++it)
      out.emplace_back(*it);
    return out;
  }
  void reset() override {
    in_ = out_ = 1;
    sent_.clear();
  }

 private:
  std::uint64_t in_ = 1, out_ = 1;
  std::map<std::uint64_t, std::string> sent_;
};

struct SessionConfig {
  std::string sender = "OME";  // Our CompID: SenderCompID on what we send.
  std::string target;          // The counterparty's CompID.
  // Accept HeartBtInt between these bounds (seconds).
  int min_heartbeat = 1;
  int max_heartbeat = 300;
};

class Session {
 public:
  using Steady = std::chrono::steady_clock::time_point;
  using Wall = std::function<std::chrono::system_clock::time_point()>;
  // What the caller must do after an input: write `out` in order, give `app`
  // to the application, and close the connection if `disconnect` is set.
  struct Result {
    std::vector<std::string> out;
    std::vector<Message> app;
    bool disconnect = false;
  };

  explicit Session(SessionConfig config, std::unique_ptr<Store> store = nullptr,
                   Wall wall = [] { return std::chrono::system_clock::now(); })
      : config_(std::move(config)),
        store_(store ? std::move(store) : std::make_unique<MemoryStore>()),
        wall_(std::move(wall)) {}

  [[nodiscard]] bool logged_on() const { return logged_on_; }
  [[nodiscard]] const SessionConfig& config() const { return config_; }
  [[nodiscard]] std::uint64_t next_in() const { return store_->next_in(); }
  [[nodiscard]] std::uint64_t next_out() const { return store_->next_out(); }
  [[nodiscard]] int heartbeat() const { return heartbeat_; }
  [[nodiscard]] Store& store() { return *store_; }

  // The connection closed: forget the logon but keep sequence numbers.
  void disconnected() {
    logged_on_ = false;
    logout_sent_ = false;
    test_request_.reset();
    resend_target_ = 0;
  }

  // Assigns the next sequence number and sends `m`. Application messages are
  // saved for resend, also while the session is not connected: a reconnecting
  // counterparty sees the gap and asks for them.
  std::string send(Message m, Steady now) {
    m.set(tag::SenderCompID, config_.sender).set(tag::TargetCompID, config_.target);
    const auto seq = store_->next_out();
    m.set(tag::MsgSeqNum, seq).set(tag::SendingTime, utc_timestamp(wall_()));
    auto wire = serialize(m);
    if (!msg::is_admin(m.type())) store_->save(seq, wire);
    store_->set_next_out(seq + 1);
    last_sent_ = now;
    return wire;
  }

  // Starts a logout we initiate. The counterparty's Logout reply disconnects.
  std::string logout(std::string_view text, Steady now) {
    logout_sent_ = true;
    Message m(msg::Logout);
    if (!text.empty()) m.set(tag::Text, text);
    return send(std::move(m), now);
  }

  Result on_message(const Message& m, Steady now) {
    Result r;
    last_received_ = now;
    const auto type = m.type();
    const auto seq = m.get_int<std::uint64_t>(tag::MsgSeqNum);
    if (!seq || *seq == 0) return fatal(r, "MsgSeqNum missing or invalid", now);
    if (m.get(tag::SenderCompID) != config_.target || m.get(tag::TargetCompID) != config_.sender) {
      if (logged_on_)
        r.out.push_back(send(reject(m, tag::SenderCompID, 9, "CompID problem"), now));
      return fatal(r, "CompID problem", now);
    }
    if (!logged_on_) {
      // Anything but a Logon before logon: disconnect without a reply.
      if (type != msg::Logon) {
        r.disconnect = true;
        return r;
      }
      return logon(m, *seq, now, r);
    }
    if (m.flag(tag::PossDupFlag) && !m.has(tag::OrigSendingTime) &&
        type != msg::SequenceReset) {
      // Required on a possible duplicate; reject but consume the number.
      if (*seq == store_->next_in()) store_->set_next_in(*seq + 1);
      r.out.push_back(send(reject(m, tag::OrigSendingTime, 1, "OrigSendingTime missing"), now));
      return r;
    }
    if (type == msg::SequenceReset && !m.flag(tag::GapFillFlag)) return seq_reset(m, now, r);
    const auto expected = store_->next_in();
    if (*seq > expected) {
      // A ResendRequest or Logout is acted on even across a gap.
      if (type == msg::ResendRequest) resend(m, now, r);
      if (type == msg::Logout) return peer_logout(now, r);
      if (!resend_target_) {
        Message rr(msg::ResendRequest);
        rr.set(tag::BeginSeqNo, expected).set(tag::EndSeqNo, 0);
        r.out.push_back(send(std::move(rr), now));
      }
      resend_target_ = std::max(resend_target_, *seq);
      return r;
    }
    if (*seq < expected) {
      if (m.flag(tag::PossDupFlag)) return r;  // Already processed.
      return fatal(r, "MsgSeqNum too low, expecting " + std::to_string(expected) +
                          " but received " + std::to_string(*seq),
                   now);
    }
    store_->set_next_in(*seq + 1);
    if (resend_target_ && *seq >= resend_target_) resend_target_ = 0;
    if (type == msg::Heartbeat) {
      if (test_request_ && m.get(tag::TestReqID) == *test_request_) test_request_.reset();
    } else if (type == msg::TestRequest) {
      Message hb(msg::Heartbeat);
      if (auto id = m.get(tag::TestReqID)) hb.set(tag::TestReqID, *id);
      r.out.push_back(send(std::move(hb), now));
    } else if (type == msg::ResendRequest) {
      resend(m, now, r);
    } else if (type == msg::SequenceReset) {
      gap_fill(m, *seq, now, r);
    } else if (type == msg::Logout) {
      return peer_logout(now, r);
    } else if (type == msg::Logon) {
      return fatal(r, "Logon while logged on", now);
    } else if (type == msg::Reject) {
      // Nothing to do: the counterparty refused one of ours.
    } else {
      r.app.push_back(m);
    }
    return r;
  }

  // Call periodically. Sends heartbeats when we have been quiet, a TestRequest
  // when the counterparty has, and gives up after a further interval.
  Result on_timer(Steady now) {
    Result r;
    if (!logged_on_) return r;
    const auto interval = std::chrono::seconds(heartbeat_);
    if (now - last_received_ >= interval * 2 + interval / 5 && test_request_)
      return fatal(r, "TestRequest not answered", now);
    if (now - last_received_ >= interval + interval / 5 && !test_request_) {
      test_request_ = "T" + std::to_string(++test_requests_);
      Message tr(msg::TestRequest);
      tr.set(tag::TestReqID, *test_request_);
      r.out.push_back(send(std::move(tr), now));
    }
    if (now - last_sent_ >= interval) r.out.push_back(send(Message(msg::Heartbeat), now));
    return r;
  }

 private:
  Result& fatal(Result& r, std::string_view text, Steady now) {
    r.out.push_back(logout(text, now));
    r.disconnect = true;
    return r;
  }
  static Message reject(const Message& m, int ref_tag, int reason, std::string_view text) {
    Message r(msg::Reject);
    if (auto seq = m.get(tag::MsgSeqNum)) r.set(tag::RefSeqNum, *seq);
    r.set(tag::RefTagID, ref_tag);
    if (!m.type().empty()) r.set(tag::RefMsgType, m.type());
    r.set(tag::SessionRejectReason, reason);
    r.set(tag::Text, text);
    return r;
  }

  Result logon(const Message& m, std::uint64_t seq, Steady now, Result& r) {
    const auto hb = m.get_int<int>(tag::HeartBtInt);
    if (m.get(tag::EncryptMethod) != "0" || !hb || *hb < config_.min_heartbeat ||
        *hb > config_.max_heartbeat)
      return fatal(r, "Logon needs EncryptMethod 0 and a valid HeartBtInt", now);
    const bool reset = m.flag(tag::ResetSeqNumFlag);
    if (reset) {
      if (seq != 1) return fatal(r, "ResetSeqNumFlag needs MsgSeqNum 1", now);
      store_->reset();
    }
    const auto expected = store_->next_in();
    if (seq < expected)
      return fatal(r, "MsgSeqNum too low, expecting " + std::to_string(expected) +
                          " but received " + std::to_string(seq),
                   now);
    logged_on_ = true;
    heartbeat_ = *hb;
    last_received_ = now;
    Message reply(msg::Logon);
    reply.set(tag::EncryptMethod, 0).set(tag::HeartBtInt, heartbeat_);
    if (reset) reply.set(tag::ResetSeqNumFlag, true);
    r.out.push_back(send(std::move(reply), now));
    if (seq == expected) {
      store_->set_next_in(seq + 1);
    } else {
      // Logged on, but messages are missing: ask for them. The counterparty
      // resends them and gap-fills the Logon itself.
      Message rr(msg::ResendRequest);
      rr.set(tag::BeginSeqNo, expected).set(tag::EndSeqNo, 0);
      r.out.push_back(send(std::move(rr), now));
      resend_target_ = seq;
    }
    return r;
  }

  Result peer_logout(Steady now, Result& r) {
    if (!logout_sent_) r.out.push_back(logout("", now));
    r.disconnect = true;
    return r;
  }

  // SequenceReset in reset mode: jumps the expected number regardless of the
  // message's own sequence number. It may not move backwards.
  Result seq_reset(const Message& m, Steady now, Result& r) {
    const auto next = m.get_int<std::uint64_t>(tag::NewSeqNo);
    if (!next || *next < store_->next_in()) {
      r.out.push_back(send(reject(m, tag::NewSeqNo, 5, "NewSeqNo too low"), now));
      return r;
    }
    store_->set_next_in(*next);
    if (resend_target_ && *next > resend_target_) resend_target_ = 0;
    return r;
  }
  void gap_fill(const Message& m, std::uint64_t seq, Steady now, Result& r) {
    const auto next = m.get_int<std::uint64_t>(tag::NewSeqNo);
    if (!next || *next <= seq) {
      r.out.push_back(send(reject(m, tag::NewSeqNo, 5, "NewSeqNo too low"), now));
      return;
    }
    store_->set_next_in(*next);
    if (resend_target_ && *next > resend_target_) resend_target_ = 0;
  }

  // Answers a ResendRequest: saved application messages again with
  // PossDupFlag and OrigSendingTime, and one SequenceReset-GapFill for each run
  // of numbers with nothing to resend (admin messages are never resent).
  void resend(const Message& m, Steady now, Result& r) {
    const auto begin = m.get_int<std::uint64_t>(tag::BeginSeqNo);
    const auto end_req = m.get_int<std::uint64_t>(tag::EndSeqNo);
    const auto last_sent = store_->next_out() - 1;
    if (!begin || !end_req || *begin == 0 || (*end_req && *end_req < *begin)) {
      r.out.push_back(send(reject(m, tag::BeginSeqNo, 5, "bad resend range"), now));
      return;
    }
    const auto end = *end_req == 0 ? last_sent : std::min(*end_req, last_sent);
    if (*begin > end) return;
    std::uint64_t next = *begin;
    auto fill_to = [&](std::uint64_t upto) {  // Gap fill [next, upto).
      if (next >= upto) return;
      Message gf(msg::SequenceReset);
      gf.set(tag::SenderCompID, config_.sender).set(tag::TargetCompID, config_.target);
      gf.set(tag::MsgSeqNum, next).set(tag::PossDupFlag, true);
      const auto stamp = utc_timestamp(wall_());
      gf.set(tag::SendingTime, stamp).set(tag::OrigSendingTime, stamp);
      gf.set(tag::GapFillFlag, true).set(tag::NewSeqNo, upto);
      r.out.push_back(serialize(gf));
      next = upto;
    };
    for (auto& [seq, wire] : store_->load(*begin, end)) {
      fill_to(seq);
      auto parsed = parse(wire);
      if (parsed.status != Status::Ok) continue;  // Corrupt store entry: gap fill it.
      auto& again = parsed.message;
      again.set(tag::OrigSendingTime, std::string(again.get(tag::SendingTime).value_or("")));
      again.set(tag::SendingTime, utc_timestamp(wall_())).set(tag::PossDupFlag, true);
      r.out.push_back(serialize(again));
      next = seq + 1;
    }
    fill_to(end + 1);
    last_sent_ = now;
  }

  SessionConfig config_;
  std::unique_ptr<Store> store_;
  Wall wall_;
  bool logged_on_ = false;
  bool logout_sent_ = false;
  int heartbeat_ = 30;
  Steady last_sent_{}, last_received_{};
  std::optional<std::string> test_request_;
  std::uint64_t test_requests_ = 0;
  // Highest sequence number seen beyond a gap we asked to be resent. While it
  // is set, further gapped messages do not trigger another ResendRequest.
  std::uint64_t resend_target_ = 0;
};
}  // namespace ome::fix
