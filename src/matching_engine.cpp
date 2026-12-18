#include "ome/matching_engine.hpp"

namespace ome {

bool MatchingEngine::add_symbol(SymbolId symbol) {
  return books_.try_emplace(symbol, symbol).second;
}

AddResult MatchingEngine::add(const OrderRequest& request,
                              std::vector<Trade>& trades) {
  auto it = books_.find(request.symbol);
  if (it == books_.end()) {
    return {OrderStatus::Rejected, RejectReason::UnknownSymbol};
  }
  return it->second.add(request, trades);
}

bool MatchingEngine::cancel(SymbolId symbol, OrderId id) {
  auto it = books_.find(symbol);
  return it != books_.end() && it->second.cancel(id);
}

const OrderBook* MatchingEngine::book(SymbolId symbol) const {
  const auto it = books_.find(symbol);
  return it == books_.end() ? nullptr : &it->second;
}

}  // namespace ome
