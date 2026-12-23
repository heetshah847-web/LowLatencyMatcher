#pragma once

#include "ome/contracts/types.hpp"

namespace ome {

// A resting order. `prev`/`next` are the intrusive links of its PriceLevel.
struct Order {
  OrderId id;
  AccountId account;
  SymbolId symbol;
  Side side = Side::Buy;
  Price price;
  Quantity qty;        // original size
  Quantity remaining;  // still open
  Sequence seq;

  Order* prev = nullptr;
  Order* next = nullptr;
};

}  // namespace ome
