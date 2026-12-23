#pragma once
#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/sim/ledger.hpp"
#include "ome/sim/market_view.hpp"

namespace ome::sim {

// Rebuilds one account's ledger from a request stream and the events it
// produces, without any of the strategy's code: its orders are recognised by
// account in the NewOrder requests, its fills by order id. Call request()
// before the engine processes each request and on() for every event.
//
// Valuation follows the market maker exactly: the pre-trade mid, else the
// last trade (counted one_sided), and the mark is the mid, else the last
// trade, else `start`.
class AccountReplay {
 public:
  AccountReplay(Symbol symbol, Account account, Fees fees, Price start)
      : symbol_(symbol), account_(account), fees_(fees), start_(start), view_(symbol) {}

  void request(const Request& r) {
    if (const auto* n = std::get_if<NewOrder>(&r);
        n && n->account == account_ && n->symbol == symbol_)
      sides_.emplace(n->id, n->side);
  }
  template <class T>
  void on(const T& e) {
    if constexpr (std::is_same_v<T, Fill>) fill(e);
    view_.on(e);
  }
  void on(const Event& e) {
    std::visit([this](const auto& x) { on(x); }, e);
  }

  [[nodiscard]] const Ledger& ledger() const { return ledger_; }
  [[nodiscard]] const MarketView& view() const { return view_; }
  [[nodiscard]] Money mark() const {
    if (const auto mid = view_.mid()) return mid;
    return money(view_.last_trade() ? view_.last_trade() : start_);
  }
  [[nodiscard]] std::size_t orders() const { return sides_.size(); }

 private:
  void fill(const Fill& f) {
    if (f.symbol != symbol_) return;
    auto it = sides_.find(f.maker);
    const bool maker = it != sides_.end();
    if (!maker) it = sides_.find(f.taker);
    if (it == sides_.end()) return;
    const auto mid = view_.mid();
    const auto last = view_.last_trade();
    ledger_.fill(it->second, f.price, f.qty, maker, mid ? mid : (last ? money(last) : 0), fees_,
                 !mid);
  }
  Symbol symbol_;
  Account account_;
  Fees fees_;
  Price start_;
  MarketView view_;
  Ledger ledger_;
  std::unordered_map<OrderId, Side> sides_;
};

// The replayed account at one point of the stream.
struct ReplayPoint {
  std::uint64_t requests = 0;  // Requests applied so far.
  Ledger ledger;
  Money mark = 0;
  // Position range since the previous point, checked after every event.
  std::int64_t min_position = 0, max_position = 0;
  bool operator==(const ReplayPoint&) const = default;
};

struct ReplayResult {
  std::vector<ReplayPoint> points;  // One per requested checkpoint, then the end.
  std::uint64_t requests = 0, events = 0, rejects = 0;
  std::size_t resting = 0;  // Orders left in the book.
  bool book_valid = true;
};

namespace detail {
struct ReplaySink {
  AccountReplay* account;
  ReplayResult* result;
  ReplayPoint* point;
  template <class T>
  void on(const T& e) {
    ++result->events;
    if constexpr (std::is_same_v<T, Rejected>) ++result->rejects;
    account->on(e);
    const auto p = account->ledger().position;
    point->min_position = std::min(point->min_position, p);
    point->max_position = std::max(point->max_position, p);
  }
};
}  // namespace detail

// Applies `next()` requests (std::optional<Request>, nullopt at the end) to a
// fresh engine and reports the account at each request count in `at`
// (ascending) and at the end of the stream.
template <class Next>
ReplayResult replay(AccountReplay& account, std::size_t capacity,
                    const std::vector<std::uint64_t>& at, Next&& next) {
  ReplayResult result;
  ReplayPoint point;
  detail::ReplaySink sink{&account, &result, &point};
  auto engine = std::make_unique<MatchingEngine<detail::ReplaySink>>(sink, capacity);
  auto checkpoint = at.begin();
  const auto close = [&] {
    point.requests = result.requests;
    point.ledger = account.ledger();
    point.mark = account.mark();
    result.points.push_back(point);
    point.min_position = point.max_position = account.ledger().position;
  };
  while (auto r = next()) {
    account.request(*r);
    engine->process(*r);
    ++result.requests;
    for (; checkpoint != at.end() && *checkpoint == result.requests; ++checkpoint) close();
  }
  close();
  result.resting = engine->size();
  result.book_valid = engine->valid();
  return result;
}

}  // namespace ome::sim
