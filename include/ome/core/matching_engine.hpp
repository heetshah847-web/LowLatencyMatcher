#pragma once

#include <unordered_map>
#include <vector>

#include "ome/contracts/events.hpp"
#include "ome/contracts/requests.hpp"
#include "ome/contracts/types.hpp"
#include "ome/core/order_book.hpp"

namespace ome {

// Routes requests to the order book of their symbol.
class MatchingEngine {
 public:
  // Returns false if the symbol already exists.
  bool add_symbol(SymbolId symbol);

  // Rejects with UnknownSymbol if the symbol was never added.
  AddResult add(const NewOrder& request, std::vector<Fill>& fills);

  bool cancel(const CancelOrder& request);

  // nullptr if the symbol is unknown.
  [[nodiscard]] const OrderBook* book(SymbolId symbol) const;

 private:
  std::unordered_map<SymbolId, OrderBook> books_;
};

}  // namespace ome
