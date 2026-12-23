#include "ome/core/matching_engine.hpp"

namespace ome {

bool MatchingEngine::add_symbol(SymbolId symbol) {
  return books_.try_emplace(symbol, symbol).second;
}

AddResult MatchingEngine::add(const NewOrder& request,
                              std::vector<Fill>& fills) {
  auto it = books_.find(request.symbol);
  if (it == books_.end()) {
    return {OrderStatus::Rejected, RejectReason::UnknownSymbol};
  }
  return it->second.add(request, fills);
}

bool MatchingEngine::cancel(const CancelOrder& request) {
  auto it = books_.find(request.symbol);
  return it != books_.end() && it->second.cancel(request.id);
}

const OrderBook* MatchingEngine::book(SymbolId symbol) const {
  const auto it = books_.find(symbol);
  return it == books_.end() ? nullptr : &it->second;
}

}  // namespace ome
