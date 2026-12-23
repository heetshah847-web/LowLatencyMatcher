#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <type_traits>
#include <variant>

#include "ome/simtime/ledger.hpp"

// A trader's own view of its orders (P40), built only from what it sent and
// the private events delivered back to it. It never looks at the engine, so it
// can lag reality: an order the matcher has already filled still counts as
// open until the fill arrives. Exposure checks use this lagging view, which is
// exactly the risk a real trader with a slow link runs.
namespace ome::simtime {

class OrderTracker {
 public:
  struct Live {
    NewOrder order;
    Quantity open{};    // Not yet filled or cancelled, as far as we know.
    bool acked = false;
  };

  // Records an order handed to the entry link.
  void sent(const NewOrder& n) { live_[n.id] = Live{n, n.qty, false}; }

  // Applies one private event. Returns true if it concerned one of our
  // orders. Fills are booked to `ledger` with the right liquidity role.
  bool on(const Event& e, Ledger& ledger, const FeeSchedule& fees) {
    return std::visit(
        [&](const auto& v) -> bool {
          using T = std::decay_t<decltype(v)>;
          if constexpr (std::is_same_v<T, Accepted>) {
            auto it = live_.find(v.id);
            if (it == live_.end()) return false;
            it->second.acked = true;
            return true;
          } else if constexpr (std::is_same_v<T, Rejected>) {
            if (!live_.erase(v.id)) return false;
            ++rejects_[static_cast<std::size_t>(v.reason)];
            return true;
          } else if constexpr (std::is_same_v<T, Cancelled>) {
            if (!live_.erase(v.id)) return false;
            ++cancels_;
            return true;
          } else if constexpr (std::is_same_v<T, Fill>) {
            const bool maker = book(v.maker, v, true, ledger, fees);
            const bool taker = book(v.taker, v, false, ledger, fees);
            return maker || taker;
          } else {
            return false;
          }
        },
        e);
  }

  // Worst-case position if every open order filled: long side adds open
  // buys, short side subtracts open sells.
  [[nodiscard]] std::int64_t open(Side side) const {
    std::int64_t total = 0;
    for (const auto& [id, live] : live_)
      if (live.order.side == side) total += live.open;
    return total;
  }
  [[nodiscard]] std::size_t live() const { return live_.size(); }
  [[nodiscard]] const Live* find(OrderId id) const {
    const auto it = live_.find(id);
    return it == live_.end() ? nullptr : &it->second;
  }
  [[nodiscard]] std::uint64_t rejects(Reason r) const {
    return rejects_[static_cast<std::size_t>(r)];
  }
  [[nodiscard]] std::uint64_t rejects() const {
    std::uint64_t total = 0;
    for (auto n : rejects_) total += n;
    return total;
  }
  [[nodiscard]] std::uint64_t cancels() const { return cancels_; }

 private:
  bool book(OrderId id, const Fill& f, bool maker, Ledger& ledger, const FeeSchedule& fees) {
    auto it = live_.find(id);
    if (it == live_.end()) return false;
    auto& live = it->second;
    ledger.fill(live.order.side, f.price, f.qty, maker, fees);
    live.open -= std::min(live.open, f.qty);
    // A resting GTC order fully filled is finished; IOC and FOK orders end
    // with a fill or a Cancelled for their residual.
    if (live.open == 0) live_.erase(it);
    return true;
  }

  // Ordered map: iteration order is by id, never by hash or address.
  std::map<OrderId, Live> live_;
  static_assert(static_cast<std::size_t>(Reason::Phase) < 16, "one counter per reason");
  std::array<std::uint64_t, 16> rejects_{};
  std::uint64_t cancels_ = 0;
};

}  // namespace ome::simtime
