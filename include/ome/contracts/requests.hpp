#pragma once

// FROZEN CONTRACT (P1). What clients ask the engine to do. The P5 protocol
// maps 1:1 onto these structs.

#include "ome/contracts/types.hpp"

namespace ome {

// Market orders ignore `price`.
struct NewOrder {
  OrderId id;
  AccountId account;
  SymbolId symbol;
  Side side;
  OrderType type;
  TimeInForce tif;
  Price price;
  Quantity qty;

  friend bool operator==(const NewOrder&, const NewOrder&) = default;
};

struct CancelOrder {
  OrderId id;
  SymbolId symbol;

  friend bool operator==(const CancelOrder&, const CancelOrder&) = default;
};

// Sets a resting order's price and total open quantity. Reducing quantity
// at the same price keeps time priority; any other change loses it (P2).
struct ModifyOrder {
  OrderId id;
  SymbolId symbol;
  Price price;
  Quantity qty;

  friend bool operator==(const ModifyOrder&, const ModifyOrder&) = default;
};

}  // namespace ome
