#pragma once
#include <stdexcept>

#include "ome/core/matching_engine.hpp"

namespace ome {
// A bound, non-owning view. Multiple views on one engine share the ID index.
// Requests retain their symbol on the wire, so reject misrouted traffic.
template <EventSink Sink, bool Optimized = true>
class OrderBook {
 public:
  OrderBook(Symbol symbol, MatchingEngine<Sink, Optimized>& engine)
      : symbol_(symbol), engine_(engine) {
    if (!symbol || symbol > kMaxSymbol) throw std::invalid_argument("invalid book symbol");
  }

  void process(const Request& request) {
    const auto symbol = std::visit([](const auto& r) { return r.symbol; }, request);
    if (symbol != symbol_) throw std::invalid_argument("request for another symbol");
    engine_.process(request);
  }
  [[nodiscard]] std::optional<NewOrder> find(OrderId id) const {
    auto order = engine_.find(id);
    if (order && order->symbol == symbol_) return order;
    return std::nullopt;
  }

 private:
  Symbol symbol_;
  MatchingEngine<Sink, Optimized>& engine_;
};
}  // namespace ome
