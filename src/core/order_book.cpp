#include "ome/core/order_book.hpp"

#include <algorithm>

namespace ome {

namespace {

constexpr Quantity kZero{0};

// Would an incoming order trade against a resting level at `level_price`?
bool crosses(const NewOrder& request, Price level_price) noexcept {
  if (request.type == OrderType::Market) return true;
  return request.side == Side::Buy ? level_price <= request.price
                                   : level_price >= request.price;
}

}  // namespace

RejectReason OrderBook::validate(const NewOrder& request) const {
  if (request.symbol != symbol_) return RejectReason::WrongSymbol;
  if (request.qty <= kZero) return RejectReason::InvalidQuantity;
  if (request.type == OrderType::Limit && request.price <= Price{0}) {
    return RejectReason::InvalidPrice;
  }
  if (orders_.contains(request.id)) return RejectReason::DuplicateOrderId;
  return RejectReason::None;
}

AddResult OrderBook::add(const NewOrder& request, std::vector<Fill>& fills) {
  if (const RejectReason reason = validate(request);
      reason != RejectReason::None) {
    return {OrderStatus::Rejected, reason};
  }

  const bool is_buy = request.side == Side::Buy;

  // Fill-or-kill: check before touching the book so a kill leaves no trace.
  if (request.tif == TimeInForce::FOK) {
    const Quantity available = is_buy ? fillable(asks_, request, request.qty)
                                      : fillable(bids_, request, request.qty);
    if (available < request.qty) return {OrderStatus::Cancelled};
  }

  const Quantity remaining = is_buy ? match(asks_, request, fills)
                                    : match(bids_, request, fills);
  const Quantity filled = request.qty - remaining;

  if (remaining == kZero) {
    return {OrderStatus::Filled, RejectReason::None, filled};
  }

  // Market orders and IOC never rest; FOK cannot reach here with a remainder.
  if (request.type == OrderType::Market || request.tif != TimeInForce::GTC) {
    return {OrderStatus::Cancelled, RejectReason::None, filled};
  }

  rest(request, remaining);
  return {OrderStatus::Rested, RejectReason::None, filled, remaining};
}

template <class Levels>
Quantity OrderBook::match(Levels& levels, const NewOrder& request,
                          std::vector<Fill>& fills) {
  Quantity remaining = request.qty;
  while (remaining > kZero && !levels.empty()) {
    auto level_it = levels.begin();
    PriceLevel& level = level_it->second;
    if (!crosses(request, level.price())) break;

    while (remaining > kZero && !level.empty()) {
      Order* resting = level.front();
      const Quantity qty = std::min(remaining, resting->remaining);
      level.reduce(resting, qty);
      remaining -= qty;
      fills.push_back(Fill{
          .symbol = symbol_,
          .aggressor_id = request.id,
          .aggressor_account = request.account,
          .resting_id = resting->id,
          .resting_account = resting->account,
          .aggressor_side = request.side,
          .price = level.price(),
          .qty = qty,
          .aggressor_leaves = remaining,
          .resting_leaves = resting->remaining,
      });
      if (resting->remaining == kZero) {
        const OrderId resting_id = resting->id;
        level.remove(resting);
        orders_.erase(resting_id);
      }
    }
    if (level.empty()) levels.erase(level_it);
  }
  return remaining;
}

template <class Levels>
Quantity OrderBook::fillable(const Levels& levels, const NewOrder& request,
                             Quantity needed) {
  Quantity available{};
  for (const auto& [price, level] : levels) {
    if (!crosses(request, price)) break;
    available += level.total_quantity();
    if (available >= needed) break;
  }
  return available;
}

void OrderBook::rest(const NewOrder& request, Quantity remaining) {
  auto [it, inserted] = orders_.try_emplace(request.id);
  Order& order = it->second;
  order.id = request.id;
  order.account = request.account;
  order.symbol = symbol_;
  order.side = request.side;
  order.price = request.price;
  order.qty = request.qty;
  order.remaining = remaining;
  order.seq = next_seq_;
  next_seq_ = Sequence{next_seq_.value() + 1};

  if (request.side == Side::Buy) {
    bids_.try_emplace(request.price, request.price).first->second.push_back(&order);
  } else {
    asks_.try_emplace(request.price, request.price).first->second.push_back(&order);
  }
}

template <class Levels>
void OrderBook::unlink(Levels& levels, Order& order) {
  auto level_it = levels.find(order.price);
  level_it->second.remove(&order);
  if (level_it->second.empty()) levels.erase(level_it);
}

bool OrderBook::cancel(OrderId id) {
  auto it = orders_.find(id);
  if (it == orders_.end()) return false;
  Order& order = it->second;
  if (order.side == Side::Buy) {
    unlink(bids_, order);
  } else {
    unlink(asks_, order);
  }
  orders_.erase(it);
  return true;
}

std::optional<Price> OrderBook::best_bid() const {
  if (bids_.empty()) return std::nullopt;
  return bids_.begin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
  if (asks_.empty()) return std::nullopt;
  return asks_.begin()->first;
}

Quantity OrderBook::volume_at(Side side, Price price) const {
  if (side == Side::Buy) {
    const auto it = bids_.find(price);
    return it == bids_.end() ? kZero : it->second.total_quantity();
  }
  const auto it = asks_.find(price);
  return it == asks_.end() ? kZero : it->second.total_quantity();
}

const Order* OrderBook::find(OrderId id) const {
  const auto it = orders_.find(id);
  return it == orders_.end() ? nullptr : &it->second;
}

std::size_t OrderBook::level_count(Side side) const noexcept {
  return side == Side::Buy ? bids_.size() : asks_.size();
}

}  // namespace ome
