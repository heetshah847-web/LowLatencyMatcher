#pragma once

#include <unordered_map>
#include <vector>

#include "ome/order_book.hpp"
#include "ome/types.hpp"

namespace ome {

// Routes requests to the order book of their symbol.
class MatchingEngine {
 public:
  // Returns false if the symbol already exists.
  bool add_symbol(SymbolId symbol);

  // Rejects with UnknownSymbol if the symbol was never added.
  AddResult add(const OrderRequest& request, std::vector<Trade>& trades);

  bool cancel(SymbolId symbol, OrderId id);

  // nullptr if the symbol is unknown.
  [[nodiscard]] const OrderBook* book(SymbolId symbol) const;

 private:
  std::unordered_map<SymbolId, OrderBook> books_;
};

}  // namespace ome
