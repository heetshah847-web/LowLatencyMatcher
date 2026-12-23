#pragma once
#include <cstdint>
#include <variant>
#include <vector>

#include "ome/contracts/types.hpp"

namespace ome::recon {

// Public market data: what any subscriber may see. No order IDs, accounts or
// private acknowledgements. Every message carries one feed-wide sequence
// number, so a subscriber can tell exactly when it has missed something.
struct LevelUpdate {
  Symbol symbol{};
  Side side{};
  Price price{};
  std::uint64_t total{};  // Visible quantity now resting at this price; 0 = level gone.
  // The side's best price and its total after this change (0 if the side is
  // empty). Redundant on purpose: lets a subscriber check its own book.
  Price best{};
  std::uint64_t best_total{};
  bool operator==(const LevelUpdate&) const = default;
};
struct Trade {
  Symbol symbol{};
  Price price{};
  Quantity qty{};
  bool operator==(const Trade&) const = default;
};
using Body = std::variant<LevelUpdate, Trade>;
struct Message {
  std::uint64_t seq{};
  Body body;
  bool operator==(const Message&) const = default;
};

// Turns the engine's events into the public feed, in event order. Private
// events (accepts, rejects, cancels, modifies) produce nothing: their effect on
// the book already arrives as a LevelUpdate.
class Publisher {
 public:
  // Appends the public messages for one engine event to `out`.
  void publish(const Event& event, std::vector<Message>& out) {
    if (const auto* b = std::get_if<BookUpdate>(&event)) {
      out.push_back({++seq_, LevelUpdate{b->symbol, b->side, b->price, b->total, b->best,
                                         b->best_total}});
    } else if (const auto* f = std::get_if<Fill>(&event)) {
      out.push_back({++seq_, Trade{f->symbol, f->price, f->qty}});
    }
  }
  [[nodiscard]] std::uint64_t seq() const { return seq_; }

 private:
  std::uint64_t seq_ = 0;
};

}  // namespace ome::recon
