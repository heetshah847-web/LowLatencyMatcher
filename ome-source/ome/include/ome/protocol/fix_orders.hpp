#pragma once
// FIX application layer: NewOrderSingle, OrderCancelRequest and
// OrderCancelReplaceRequest become engine requests, and the engine's events
// become ExecutionReports and OrderCancelRejects. Transport-free: the engine is
// a callback, so tests can run it in process. See docs/protocols/fix.md.
#include <charconv>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>

#include "ome/contracts/types.hpp"
#include "ome/protocol/fix.hpp"

namespace ome::fix {
// Engine order IDs assigned by the gateway start here, so they cannot collide
// with IDs chosen by clients of the binary protocol on the same engine.
constexpr OrderId kGatewayIdBase = OrderId{1} << 40;

// FIX enumerations used in reports.
namespace exec {
constexpr char New = '0', PartiallyFilled = '1', Filled = '2', Canceled = '4', Replaced = '5',
               Rejected = '8', Trade = 'F';
}
namespace sess_reject {  // SessionRejectReason (373)
constexpr int RequiredTagMissing = 1, ValueIncorrect = 5, IncorrectDataFormat = 6,
              CompIdProblem = 9, SendingTimeAccuracy = 10, InvalidMsgType = 11;
}
namespace ord_reject {  // OrdRejReason (103)
constexpr int BrokerOption = 0, UnknownSymbol = 1, ExceedsLimit = 3, DuplicateOrder = 6,
              UnsupportedOrderCharacteristic = 11, Other = 99;
}
namespace cxl_reject {  // CxlRejReason (102)
constexpr int TooLateToCancel = 0, UnknownOrder = 1, BrokerOption = 2, DuplicateClOrdID = 6,
              Other = 99;
}

// What the gateway remembers about an order it entered. Quantities follow FIX:
// order_qty is the total including fills, so leaves = order_qty - cum - cancelled.
struct OrderState {
  std::string session;
  std::string clordid;  // Latest ClOrdID; a replace or cancel changes it.
  OrderId id{};
  Symbol symbol{};
  Side side{};
  Account account{};
  Price price{};
  Quantity order_qty{};
  Quantity cum{};
  Quantity leaves{};
  std::int64_t notional{};  // Sum of price * qty over fills, for AvgPx.
  bool operator==(const OrderState&) const = default;
};

// Outbound message for a session. The session layer adds the header.
struct Outbound {
  std::string session;
  Message message;
};

// Translates order-entry messages and routes the resulting reports. Fills on a
// resting order go to the session that entered it, even when another session's
// order triggered them.
//
// Duplicate protection: each session's ClOrdIDs are remembered for the life of
// the router (the trading day), including those of rejected, filled and
// cancelled orders. A NewOrderSingle, cancel or replace whose ClOrdID was
// already used is answered without reaching the engine, so a resent command
// cannot execute twice.
//
// Persistence: with set_persist(), every state change is written as one text
// record, and restore() replays them in a new process. The ClOrdID and the next
// engine ID are recorded before the request reaches the engine, so a crash
// cannot let a resent order through. Order state is recorded after the
// engine answers; reports produced in the instant before a crash can be lost.
class OrderRouter {
 public:
  using Submit = std::function<std::vector<Event>(const Request&)>;
  using Persist = std::function<void(const std::string& record)>;
  // `exec_prefix` starts every ExecID. Give each process run its own (the
  // gateway uses its start time) so IDs stay unique across restarts.
  explicit OrderRouter(Submit submit, OrderId first_id = kGatewayIdBase,
                       std::string exec_prefix = "E")
      : submit_(std::move(submit)), next_id_(first_id), exec_prefix_(std::move(exec_prefix)) {}

  void set_persist(Persist persist) { persist_ = std::move(persist); }

  // Applies one record written through set_persist(). Returns false for a
  // record it cannot read, which the caller should treat as the end of a torn
  // log.
  bool restore(std::string_view record) {
    std::vector<std::string> f;
    for (std::size_t at = 0; at <= record.size();) {
      auto end = record.find(' ', at);
      if (end == std::string_view::npos) end = record.size();
      f.push_back(unescape(record.substr(at, end - at)));
      at = end + 1;
    }
    auto num = [](const std::string& s, auto& out) {
      auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
      return ec == std::errc{} && p == s.data() + s.size();
    };
    if (f[0] == "N" && f.size() == 2) {
      OrderId id{};
      if (!num(f[1], id)) return false;
      next_id_ = std::max(next_id_, id);
      return true;
    }
    if (f[0] == "U" && f.size() == 3) {
      used_[f[1]].insert(f[2]);
      return true;
    }
    if (f[0] == "C" && f.size() == 4) {
      OrderId id{};
      if (!num(f[3], id)) return false;
      by_clordid_[{f[1], f[2]}] = id;
      return true;
    }
    if (f[0] == "S" && f.size() == 12) {
      OrderState s;
      s.session = f[2];
      s.clordid = f[3];
      unsigned side = 0;
      if (!num(f[1], s.id) || !num(f[4], s.symbol) || !num(f[5], side) || side > 1 ||
          !num(f[6], s.account) || !num(f[7], s.price) || !num(f[8], s.order_qty) ||
          !num(f[9], s.cum) || !num(f[10], s.leaves) || !num(f[11], s.notional))
        return false;
      s.side = static_cast<Side>(side);
      if (s.leaves)
        live_[s.id] = std::move(s);
      else
        live_.erase(s.id);
      return true;
    }
    return false;
  }

  // Handles one application message from `session` (already sequenced by the
  // session layer). Unsupported types get a session-level Reject.
  std::vector<Outbound> on_message(const std::string& session, const Message& m) {
    std::vector<Outbound> out;
    const auto type = m.type();
    if (type == msg::NewOrderSingle)
      new_order(session, m, out);
    else if (type == msg::OrderCancelRequest)
      cancel(session, m, out);
    else if (type == msg::OrderCancelReplaceRequest)
      replace(session, m, out);
    else
      out.push_back({session, session_reject(m, 0, sess_reject::InvalidMsgType,
                                             "unsupported MsgType")});
    return out;
  }

  [[nodiscard]] const OrderState* order(OrderId id) const {
    auto it = live_.find(id);
    return it == live_.end() ? nullptr : &it->second;
  }
  [[nodiscard]] std::size_t live_orders() const { return live_.size(); }
  [[nodiscard]] bool used(const std::string& session, const std::string& clordid) const {
    auto it = used_.find(session);
    return it != used_.end() && it->second.contains(clordid);
  }
  [[nodiscard]] OrderId next_id() const { return next_id_; }

  // Builds a session-level Reject (35=3) referring to message `m`.
  static Message session_reject(const Message& m, int ref_tag, int reason,
                                std::string_view text) {
    Message r(msg::Reject);
    if (auto seq = m.get(tag::MsgSeqNum)) r.set(tag::RefSeqNum, *seq);
    if (ref_tag) r.set(tag::RefTagID, ref_tag);
    if (!m.type().empty()) r.set(tag::RefMsgType, m.type());
    r.set(tag::SessionRejectReason, reason);
    r.set(tag::Text, text);
    return r;
  }

 private:
  struct Bad {  // A field that fails validation: answered with a session Reject.
    int tag;
    int reason;
    const char* text;
  };
  template <class T>
  static std::optional<T> number(const Message& m, int t, std::optional<Bad>& bad) {
    if (bad) return std::nullopt;
    if (!m.has(t)) {
      bad = Bad{t, sess_reject::RequiredTagMissing, "required tag missing"};
      return std::nullopt;
    }
    auto v = m.get_int<T>(t);
    if (!v) bad = Bad{t, sess_reject::IncorrectDataFormat, "incorrect data format"};
    return v;
  }
  static std::optional<std::string> text(const Message& m, int t, std::optional<Bad>& bad) {
    if (bad) return std::nullopt;
    if (auto v = m.get(t)) return std::string(*v);
    bad = Bad{t, sess_reject::RequiredTagMissing, "required tag missing"};
    return std::nullopt;
  }
  static std::optional<Side> side(const Message& m, std::optional<Bad>& bad) {
    if (bad) return std::nullopt;
    auto v = m.get(tag::Side);
    if (!v) bad = Bad{tag::Side, sess_reject::RequiredTagMissing, "required tag missing"};
    else if (*v == "1") return Side::Buy;
    else if (*v == "2") return Side::Sell;
    else bad = Bad{tag::Side, sess_reject::ValueIncorrect, "Side must be 1 or 2"};
    return std::nullopt;
  }
  static std::optional<OrderType> ord_type(const Message& m, std::optional<Bad>& bad) {
    if (bad) return std::nullopt;
    auto v = m.get(tag::OrdType);
    if (!v) bad = Bad{tag::OrdType, sess_reject::RequiredTagMissing, "required tag missing"};
    else if (*v == "1") return OrderType::Market;
    else if (*v == "2") return OrderType::Limit;
    else bad = Bad{tag::OrdType, sess_reject::ValueIncorrect, "OrdType must be 1 or 2"};
    return std::nullopt;
  }
  // Day (0) and GTC (1) both rest until cancelled: the engine has no session end.
  static std::optional<TimeInForce> tif(const Message& m, std::optional<Bad>& bad) {
    if (bad) return std::nullopt;
    auto v = m.get(tag::TimeInForce).value_or("0");
    if (v == "0" || v == "1") return TimeInForce::GTC;
    if (v == "3") return TimeInForce::IOC;
    if (v == "4") return TimeInForce::FOK;
    bad = Bad{tag::TimeInForce, sess_reject::ValueIncorrect, "TimeInForce must be 0, 1, 3 or 4"};
    return std::nullopt;
  }
  static Quantity positive_qty(const Message& m, int t, std::optional<Bad>& bad) {
    auto q = number<std::uint32_t>(m, t, bad);
    if (q && !*q) bad = Bad{t, sess_reject::ValueIncorrect, "quantity must be positive"};
    return q.value_or(0);
  }

  void new_order(const std::string& session, const Message& m, std::vector<Outbound>& out) {
    std::optional<Bad> bad;
    auto clordid = text(m, tag::ClOrdID, bad);
    NewOrder n;
    n.symbol = number<Symbol>(m, tag::Symbol, bad).value_or(0);
    n.side = side(m, bad).value_or(Side::Buy);
    n.qty = positive_qty(m, tag::OrderQty, bad);
    n.type = ord_type(m, bad).value_or(OrderType::Limit);
    if (n.type == OrderType::Limit) n.price = number<Price>(m, tag::Price, bad).value_or(0);
    n.tif = tif(m, bad).value_or(TimeInForce::GTC);
    if (!bad && m.has(tag::Account))
      n.account = number<Account>(m, tag::Account, bad).value_or(0);
    if (!bad && m.has(tag::MaxFloor))
      n.display = number<Quantity>(m, tag::MaxFloor, bad).value_or(0);
    if (!bad && m.has(tag::SelfTradePrevention)) {
      auto stp = number<std::uint8_t>(m, tag::SelfTradePrevention, bad);
      if (stp && *stp > 2)
        bad = Bad{tag::SelfTradePrevention, sess_reject::ValueIncorrect, "STP must be 0-2"};
      n.stp = static_cast<Stp>(stp.value_or(0));
    }
    if (bad) {
      out.push_back({session, session_reject(m, bad->tag, bad->reason, bad->text)});
      return;
    }
    if (!use(session, *clordid)) {
      out.push_back({session, order_reject(m, *clordid, ord_reject::DuplicateOrder,
                                           "duplicate ClOrdID")});
      return;
    }
    n.id = next_id_++;
    record({"N", std::to_string(next_id_)});
    OrderState state{session, *clordid, n.id, n.symbol, n.side, n.account, n.price, n.qty, 0,
                     n.qty, 0};
    pending_ = Pending{Kind::New, n.id, session, *clordid, {}, &state};
    auto events = submit_(n);
    apply(events, out);
    pending_.reset();
    // Accepted with a residual: keep tracking it.
    if (state.leaves && accepted_) live_.emplace(n.id, std::move(state));
    accepted_ = false;
  }

  // Shared by cancel and replace: resolves OrigClOrdID within the session.
  OrderState* resolve(const std::string& session, const std::string& orig) {
    auto it = by_clordid_.find({session, orig});
    if (it == by_clordid_.end()) return nullptr;
    auto live = live_.find(it->second);
    return live == live_.end() ? nullptr : &live->second;
  }

  void cancel(const std::string& session, const Message& m, std::vector<Outbound>& out) {
    std::optional<Bad> bad;
    auto clordid = text(m, tag::ClOrdID, bad);
    auto orig = text(m, tag::OrigClOrdID, bad);
    (void)side(m, bad);
    if (bad) {
      out.push_back({session, session_reject(m, bad->tag, bad->reason, bad->text)});
      return;
    }
    if (!use(session, *clordid)) {
      out.push_back({session, cancel_reject(*clordid, *orig, nullptr, '1',
                                            cxl_reject::DuplicateClOrdID, "duplicate ClOrdID")});
      return;
    }
    auto* state = resolve(session, *orig);
    if (!state) {
      out.push_back({session, cancel_reject(*clordid, *orig, nullptr, '1',
                                            unknown_reason(session, *orig), "unknown order")});
      return;
    }
    pending_ = Pending{Kind::Cancel, state->id, session, *clordid, *orig, nullptr};
    apply(submit_(CancelOrder{state->id, state->symbol, state->account}), out);
    pending_.reset();
  }

  void replace(const std::string& session, const Message& m, std::vector<Outbound>& out) {
    std::optional<Bad> bad;
    auto clordid = text(m, tag::ClOrdID, bad);
    auto orig = text(m, tag::OrigClOrdID, bad);
    (void)side(m, bad);
    const auto qty = positive_qty(m, tag::OrderQty, bad);
    const auto type = ord_type(m, bad);
    if (!bad && type != OrderType::Limit)
      bad = Bad{tag::OrdType, sess_reject::ValueIncorrect, "only limit orders can be replaced"};
    const auto price = number<Price>(m, tag::Price, bad);
    if (bad) {
      out.push_back({session, session_reject(m, bad->tag, bad->reason, bad->text)});
      return;
    }
    if (!use(session, *clordid)) {
      out.push_back({session, cancel_reject(*clordid, *orig, nullptr, '2',
                                            cxl_reject::DuplicateClOrdID, "duplicate ClOrdID")});
      return;
    }
    auto* state = resolve(session, *orig);
    if (!state) {
      out.push_back({session, cancel_reject(*clordid, *orig, nullptr, '2',
                                            unknown_reason(session, *orig), "unknown order")});
      return;
    }
    // FIX OrderQty is the new total including fills; the engine wants what is
    // left to trade.
    if (qty <= state->cum) {
      out.push_back({session, cancel_reject(*clordid, *orig, state, '2',
                                            cxl_reject::BrokerOption,
                                            "OrderQty must exceed CumQty")});
      return;
    }
    pending_ = Pending{Kind::Replace, state->id, session, *clordid, *orig, nullptr};
    apply(submit_(ModifyOrder{state->id, state->symbol, *price, qty - state->cum,
                              state->account}),
          out);
    pending_.reset();
  }
  // An order that existed but is no longer live is "too late"; one never seen
  // is unknown.
  int unknown_reason(const std::string& session, const std::string& orig) const {
    return by_clordid_.contains({session, orig}) ? cxl_reject::TooLateToCancel
                                                 : cxl_reject::UnknownOrder;
  }

  enum class Kind : std::uint8_t { New, Cancel, Replace };
  struct Pending {
    Kind kind;
    OrderId id;
    std::string session;
    std::string clordid, orig;
    OrderState* fresh;  // New only: state not yet in live_.
  };

  OrderState* find(OrderId id) {
    if (pending_ && pending_->fresh && pending_->fresh->id == id) return pending_->fresh;
    auto it = live_.find(id);
    return it == live_.end() ? nullptr : &it->second;
  }
  void apply(const std::vector<Event>& events, std::vector<Outbound>& out) {
    for (const auto& e : events) std::visit([&](const auto& v) { on(v, out); }, e);
  }
  void on(const BookUpdate&, std::vector<Outbound>&) {}
  // Auction phase changes (P15) are market-wide, not execution reports.
  void on(const PhaseChanged&, std::vector<Outbound>&) {}
  void on(const Accepted& a, std::vector<Outbound>& out) {
    auto* s = find(a.id);
    if (!s) return;
    accepted_ = true;
    map_clordid(*s);
    out.push_back({s->session, report(*s, exec::New)});
    record_state(*s);
  }
  void on(const Rejected& r, std::vector<Outbound>& out) {
    if (!pending_ || pending_->id != r.id) return;
    if (pending_->kind == Kind::New) {
      auto* s = pending_->fresh;
      s->leaves = 0;
      auto m = report(*s, exec::Rejected);
      m.set(tag::OrdRejReason, ord_reason(r.reason));
      m.set(tag::Text, reason_text(r.reason));
      out.push_back({s->session, std::move(m)});
      return;
    }
    auto* s = find(r.id);
    const char to = pending_->kind == Kind::Cancel ? '1' : '2';
    const int why = r.reason == Reason::Unknown ? cxl_reject::TooLateToCancel
                                                : cxl_reject::Other;
    out.push_back({pending_->session,
                   cancel_reject(pending_->clordid, pending_->orig, s, to, why,
                                 reason_text(r.reason))});
  }
  void on(const Fill& f, std::vector<Outbound>& out) {
    for (OrderId id : {f.maker, f.taker}) {
      auto* s = find(id);
      if (!s) continue;
      s->cum += f.qty;
      s->leaves -= f.qty;
      s->notional += static_cast<std::int64_t>(f.price) * f.qty;
      auto m = report(*s, exec::Trade);
      m.set(tag::LastQty, f.qty);
      m.set(tag::LastPx, f.price);
      out.push_back({s->session, std::move(m)});
      record_state(*s);
      if (!s->leaves) retire(id);
    }
  }
  void on(const Cancelled& c, std::vector<Outbound>& out) {
    auto* s = find(c.id);
    if (!s) return;
    s->leaves = 0;
    Message m;
    if (pending_ && pending_->kind == Kind::Cancel && pending_->id == c.id) {
      s->clordid = pending_->clordid;
      map_clordid(*s);
      m = report(*s, exec::Canceled);
      m.set(tag::OrigClOrdID, pending_->orig);
    } else {
      m = report(*s, exec::Canceled);
      m.set(tag::Text, reason_text(c.reason));
    }
    out.push_back({s->session, std::move(m)});
    record_state(*s);
    retire(c.id);
  }
  void on(const Modified& mod, std::vector<Outbound>& out) {
    auto* s = find(mod.id);
    if (!s) return;
    s->price = mod.price;
    s->leaves = mod.qty;
    s->order_qty = s->cum + mod.qty;
    std::string orig = s->clordid;
    if (pending_ && pending_->kind == Kind::Replace && pending_->id == mod.id) {
      s->clordid = pending_->clordid;
      orig = pending_->orig;
    }
    map_clordid(*s);
    auto m = report(*s, exec::Replaced);
    m.set(tag::OrigClOrdID, orig);
    out.push_back({s->session, std::move(m)});
    record_state(*s);
  }
  bool use(const std::string& session, const std::string& clordid) {
    if (!used_[session].insert(clordid).second) return false;
    record({"U", session, clordid});
    return true;
  }
  void map_clordid(const OrderState& s) {
    auto [it, fresh] = by_clordid_.try_emplace({s.session, s.clordid}, s.id);
    if (!fresh && it->second == s.id) return;
    it->second = s.id;
    record({"C", s.session, s.clordid, std::to_string(s.id)});
  }
  void record_state(const OrderState& s) {
    if (!persist_) return;
    record({"S", std::to_string(s.id), s.session, s.clordid, std::to_string(s.symbol),
            std::to_string(static_cast<unsigned>(s.side)), std::to_string(s.account),
            std::to_string(s.price), std::to_string(s.order_qty), std::to_string(s.cum),
            std::to_string(s.leaves), std::to_string(s.notional)});
  }
  void record(std::initializer_list<std::string> fields) {
    if (!persist_) return;
    std::string line;
    for (const auto& f : fields) {
      if (!line.empty()) line += ' ';
      line += escape(f);
    }
    persist_(line);
  }
  // Records are space-separated and FIX strings may contain spaces, so bytes
  // at or below space, '%' and DEL are written as %XX.
  static std::string escape(std::string_view v) {
    std::string out;
    for (unsigned char c : v) {
      if (c <= ' ' || c == '%' || c == 0x7f) {
        constexpr char hex[] = "0123456789ABCDEF";
        out += '%';
        out += hex[c >> 4];
        out += hex[c & 15];
      } else {
        out += static_cast<char>(c);
      }
    }
    return out;
  }
  static std::string unescape(std::string_view v) {
    std::string out;
    auto digit = [](char c) {
      return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    for (std::size_t i = 0; i < v.size(); ++i) {
      if (v[i] == '%' && i + 2 < v.size() && digit(v[i + 1]) >= 0 && digit(v[i + 2]) >= 0) {
        out += static_cast<char>(digit(v[i + 1]) * 16 + digit(v[i + 2]));
        i += 2;
      } else {
        out += v[i];
      }
    }
    return out;
  }

  // A terminal order stays resolvable by ClOrdID (for "too late" answers) but
  // leaves the live table.
  void retire(OrderId id) {
    if (pending_ && pending_->fresh && pending_->fresh->id == id) return;
    live_.erase(id);
  }

  static char status(const OrderState& s, char exec_type) {
    if (exec_type == exec::Canceled) return exec::Canceled;
    if (exec_type == exec::Rejected) return exec::Rejected;
    if (!s.leaves && s.cum) return exec::Filled;
    return s.cum ? exec::PartiallyFilled : exec::New;
  }
  static std::string avg_px(const OrderState& s) {
    if (!s.cum) return "0";
    const auto whole = s.notional / s.cum;
    auto frac = (s.notional % s.cum) * 1'000'000 / s.cum;
    if (!frac) return std::to_string(whole);
    std::string digits = std::to_string(frac);
    digits.insert(0, 6 - digits.size(), '0');
    while (digits.back() == '0') digits.pop_back();
    return std::to_string(whole) + "." + digits;
  }
  Message report(const OrderState& s, char exec_type) {
    Message m(msg::ExecutionReport);
    m.set(tag::OrderID, s.id);
    m.set(tag::ClOrdID, s.clordid);
    m.set(tag::ExecID, exec_prefix_ + std::to_string(++exec_id_));
    m.set(tag::ExecType, exec_type);
    m.set(tag::OrdStatus, status(s, exec_type));
    m.set(tag::Symbol, s.symbol);
    m.set(tag::Side, s.side == Side::Buy ? '1' : '2');
    m.set(tag::OrderQty, s.order_qty);
    if (s.price) m.set(tag::Price, s.price);
    m.set(tag::LeavesQty, s.leaves);
    m.set(tag::CumQty, s.cum);
    m.set(tag::AvgPx, avg_px(s));
    m.set(tag::Account, s.account);
    return m;
  }
  // A NewOrderSingle refused before it reached the engine.
  Message order_reject(const Message& m, const std::string& clordid, int reason,
                       std::string_view why) {
    Message r(msg::ExecutionReport);
    r.set(tag::OrderID, "NONE");
    r.set(tag::ClOrdID, clordid);
    r.set(tag::ExecID, exec_prefix_ + std::to_string(++exec_id_));
    r.set(tag::ExecType, exec::Rejected);
    r.set(tag::OrdStatus, exec::Rejected);
    for (int t : {tag::Symbol, tag::Side, tag::OrderQty})
      if (auto v = m.get(t)) r.set(t, *v);
    r.set(tag::LeavesQty, 0);
    r.set(tag::CumQty, 0);
    r.set(tag::AvgPx, 0);
    r.set(tag::OrdRejReason, reason);
    r.set(tag::Text, why);
    return r;
  }
  static Message cancel_reject(const std::string& clordid, const std::string& orig,
                               const OrderState* s, char response_to, int reason,
                               std::string_view why) {
    Message r(msg::OrderCancelReject);
    if (s)
      r.set(tag::OrderID, s->id);
    else
      r.set(tag::OrderID, "NONE");
    r.set(tag::ClOrdID, clordid);
    r.set(tag::OrigClOrdID, orig);
    r.set(tag::OrdStatus, s ? status(*s, '\0') : exec::Rejected);
    r.set(tag::CxlRejResponseTo, response_to);
    r.set(tag::CxlRejReason, reason);
    r.set(tag::Text, why);
    return r;
  }
  static int ord_reason(Reason r) {
    switch (r) {
      case Reason::Invalid:
        return ord_reject::UnsupportedOrderCharacteristic;
      case Reason::Duplicate:
        return ord_reject::DuplicateOrder;
      case Reason::Capacity:
      case Reason::Risk:
        return ord_reject::ExceedsLimit;
      default:
        return ord_reject::Other;
    }
  }
  static const char* reason_text(Reason r) {
    switch (r) {
      case Reason::Invalid: return "invalid order";
      case Reason::Duplicate: return "duplicate order id";
      case Reason::Unknown: return "unknown order";
      case Reason::Unauthorized: return "account mismatch";
      case Reason::Capacity: return "book full";
      case Reason::Unfilled: return "not filled";
      case Reason::SelfTrade: return "self-trade prevention";
      case Reason::User: return "cancelled";
      case Reason::Sequence: return "sequence";
      case Reason::Phase: return "not allowed in current trading phase";
      case Reason::Risk: return "pre-trade risk limit";
    }
    return "rejected";
  }

  Submit submit_;
  OrderId next_id_;
  std::uint64_t exec_id_ = 0;
  std::unordered_map<OrderId, OrderState> live_;
  std::map<std::pair<std::string, std::string>, OrderId> by_clordid_;
  std::unordered_map<std::string, std::set<std::string>> used_;
  std::optional<Pending> pending_;
  std::string exec_prefix_;
  Persist persist_;
  bool accepted_ = false;
};
}  // namespace ome::fix
