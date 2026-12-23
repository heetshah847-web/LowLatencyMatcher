#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "ome/contracts/events.hpp"
#include "ome/contracts/requests.hpp"
#include "ome/contracts/types.hpp"
#include "ome/core/order.hpp"
#include "ome/core/price_level.hpp"

namespace ome {

// Outcome of OrderBook::add. Temporary: P2 replaces return values with
// events delivered through an EventSink.
enum class OrderStatus : std::uint8_t {
  Rested,     // remainder is now on the book (may have partially filled first)
  Filled,     // fully executed on arrival
  Cancelled,  // IOC/Market remainder dropped, or FOK could not fill in full
  Rejected,   // invalid request; nothing happened
};

struct AddResult {
  OrderStatus status;
  RejectReason reason = RejectReason::None;
  Quantity filled{};   // executed on arrival
  Quantity resting{};  // left on the book

  friend bool operator==(const AddResult&, const AddResult&) = default;
};

// Limit order book for one symbol. Price-time priority; every fill prints
// at the resting order's price.
//
// Order ids must be unique among the orders resting in this book. An id is
// free again once its order has filled or been cancelled (global uniqueness
// arrives in P2).
class OrderBook {
 public:
  explicit OrderBook(SymbolId symbol) : symbol_(symbol) {}

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;
  OrderBook(OrderBook&&) = default;
  OrderBook& operator=(OrderBook&&) = default;

  // Processes a new order. Fills are appended to `fills` (it is not
  // cleared first).
  AddResult add(const NewOrder& request, std::vector<Fill>& fills);

  // Removes a resting order. Returns false if the id is not on the book.
  bool cancel(OrderId id);

  [[nodiscard]] std::optional<Price> best_bid() const;
  [[nodiscard]] std::optional<Price> best_ask() const;

  // Total open quantity resting at one price on one side (0 if none).
  [[nodiscard]] Quantity volume_at(Side side, Price price) const;

  [[nodiscard]] const Order* find(OrderId id) const;
  [[nodiscard]] std::size_t order_count() const noexcept { return orders_.size(); }
  [[nodiscard]] std::size_t level_count(Side side) const noexcept;
  [[nodiscard]] SymbolId symbol() const noexcept { return symbol_; }

 private:
  using Bids = std::map<Price, PriceLevel, std::greater<>>;  // best = highest
  using Asks = std::map<Price, PriceLevel>;                  // best = lowest

  [[nodiscard]] RejectReason validate(const NewOrder& request) const;

  template <class Levels>
  Quantity match(Levels& levels, const NewOrder& request,
                 std::vector<Fill>& fills);

  template <class Levels>
  [[nodiscard]] static Quantity fillable(const Levels& levels,
                                         const NewOrder& request,
                                         Quantity needed);

  template <class Levels>
  static void unlink(Levels& levels, Order& order);

  void rest(const NewOrder& request, Quantity remaining);

  SymbolId symbol_;
  Sequence next_seq_{1};
  Bids bids_;
  Asks asks_;
  // Node-based, so Order addresses stay valid across rehashing; the
  // intrusive links in PriceLevel rely on that.
  std::unordered_map<OrderId, Order> orders_;
};

}  // namespace ome
