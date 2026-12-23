#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

#include "ome/core/matching_engine.hpp"
#include "tests/reference/reference.hpp"

namespace ome::reference {

// Each token controls one operation. Drawing some IDs from the current
// reference state gives the mutator plenty of valid cancels and replaces.
inline Request generate(std::uint64_t bits, const Book& model) {
  auto take = [&](unsigned width) {
    auto value = static_cast<unsigned>(bits & ((1ULL << width) - 1));
    bits >>= width;
    return value;
  };
  const auto choice = take(4);
  OrderId id = 1 + take(7);
  Symbol symbol = 1 + take(2);
  Account account = take(2);
  Price price = 995 + take(4);
  Quantity qty = 1 + take(4);
  if (choice < 6 && !model.snapshot().empty() && take(3)) {
    const auto& target = model.snapshot()[take(8) % model.snapshot().size()].order;
    id = target.id;
    symbol = target.symbol;
    if (take(3)) account = target.account;
    if (take(1)) price = target.price;
    if (take(1)) qty = std::max(1u, target.qty / 2);
  }
  switch (take(6)) {
    case 0:
      id = 0;
      break;
    case 1:
      symbol = kMaxSymbol + 1;
      break;
    case 2:
      qty = 0;
      break;
    case 3:
      price = -1;
      break;
    case 4:
      qty = UINT32_MAX;
      break;
    case 5:
      price = kMaxPrice;
      break;
    case 6:
      price = 1;
      break;
  }
  if (choice < 3) return CancelOrder{id, symbol, account};
  if (choice < 6) return ModifyOrder{id, symbol, price, qty, account};
  const auto side = take(1) ? Side::Buy : Side::Sell;
  const auto type = take(3) ? OrderType::Limit : OrderType::Market;
  const auto tif = take(3);
  const auto stp = static_cast<Stp>(take(4) % 3);
  // A quarter of new orders are icebergs with a small peak, so slices refresh
  // often. Some land on market, IOC or FOK orders and must be rejected.
  const Quantity display = take(2) == 0 ? 1 + take(3) : 0;
  return NewOrder{id,
                  symbol,
                  side,
                  type,
                  tif == 0   ? TimeInForce::FOK
                  : tif == 1 ? TimeInForce::IOC
                             : TimeInForce::GTC,
                  price,
                  qty,
                  account,
                  stp,
                  display};
}

template <bool Optimized = true>
class Differential {
 public:
  // Symbols 1 and 4 match FIFO, 2 pro-rata and 3 a 40% FIFO split, so every
  // policy sees the same mix of icebergs, self-trade prevention and FOK.
  explicit Differential(std::size_t capacity = 48)
      : model_(expected_, capacity), engine_(actual_, capacity) {
    for (auto [symbol, policy] : {std::pair{Symbol{2}, Allocation{Allocation::Kind::ProRata, 0}},
                                  std::pair{Symbol{3}, Allocation{Allocation::Kind::Split, 40}}}) {
      model_.set_allocation(symbol, policy);
      if (!engine_.set_allocation(symbol, policy)) throw std::logic_error("bad policy");
    }
  }

  void step(std::uint64_t bits) {
    const auto request = generate(bits, model_);
    expected_.events.clear();
    actual_.events.clear();
    model_.process(request);
    engine_.process(request);
    ++count_;
    if (expected_.events != actual_.events) {
      std::size_t i = 0;
      while (i < expected_.events.size() && i < actual_.events.size() &&
             expected_.events[i] == actual_.events[i])
        ++i;
      fail("event mismatch at index " + std::to_string(i));
    }
    if (count_ % 256 == 0) check();
  }
  void check() const {
    if (!engine_.valid()) fail("engine invariant failed");
    if (engine_.snapshot() != model_.snapshot()) fail("snapshot mismatch");
  }

  // Reuse preallocated engine storage across libFuzzer inputs.
  void reset() {
    while (!model_.snapshot().empty()) {
      const auto n = model_.snapshot().back().order;
      const CancelOrder c{n.id, n.symbol, n.account};
      model_.process(c);
      engine_.process(c);
    }
    count_ = 0;
  }

 private:
  [[noreturn]] void fail(const std::string& message) const {
    throw std::runtime_error(message + " after request " + std::to_string(count_));
  }
  RecordingSink expected_, actual_;
  Book model_;
  MatchingEngine<RecordingSink, Optimized> engine_;
  std::uint64_t count_{};
};

}  // namespace ome::reference
