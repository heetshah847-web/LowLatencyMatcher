#pragma once

#include "ome/types.hpp"

namespace ome {

// A resting order. `prev`/`next` are the intrusive links of its PriceLevel.
struct Order {
  OrderId id = 0;
  SymbolId symbol = 0;
  Side side = Side::Buy;
  Price price = 0;
  Quantity qty = 0;        // original size
  Quantity remaining = 0;  // still open
  Sequence seq = 0;

  Order* prev = nullptr;
  Order* next = nullptr;
};

}  // namespace ome
