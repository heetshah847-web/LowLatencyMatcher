#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "ome/order.hpp"
#include "ome/price_level.hpp"
#include "ome/types.hpp"

namespace ome {

// Limit order book for one symbol. Price-time priority; every trade prints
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

  // Processes a new order. Trades are appended to `trades` (it is not
  // cleared first).
  AddResult add(const OrderRequest& request, std::vector<Trade>& trades);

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

  [[nodiscard]] RejectReason validate(const OrderRequest& request) const;

  template <class Levels>
  Quantity match(Levels& levels, const OrderRequest& request,
                 std::vector<Trade>& trades);

  template <class Levels>
  [[nodiscard]] static Quantity fillable(const Levels& levels,
                                         const OrderRequest& request,
                                         Quantity needed);

  template <class Levels>
  static void unlink(Levels& levels, Order& order);

  void rest(const OrderRequest& request, Quantity remaining);

  SymbolId symbol_;
  Sequence next_seq_ = 1;
  Bids bids_;
  Asks asks_;
  // Node-based, so Order addresses stay valid across rehashing; the
  // intrusive links in PriceLevel rely on that.
  std::unordered_map<OrderId, Order> orders_;
};

}  // namespace ome
