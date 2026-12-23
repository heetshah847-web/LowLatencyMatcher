#pragma once
#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include "ome/contracts/types.hpp"

// Deterministic state checksums (P45). The logical state of a book is
// serialized in a canonical order (symbol, side, price best first, then FIFO)
// with fixed-width little-endian fields, and hashed with 64-bit FNV-1a.
// Pointers, pool slots, padding, wall-clock values and the engine's internal
// sequence counter are excluded, so two engines that would behave identically
// from now on produce the same checksum: optimized or tree-based, fresh or
// restored from a snapshot, one shard or several.
namespace ome {

// One resting order. `priority` ranks the order among all resting orders of
// its symbol (both sides), 0 being the earliest. Only the relative order is
// logical state: an auction uncross uses it across sides, and restoring a
// snapshot renumbers the engine's sequence without changing it.
struct CanonicalOrder {
  Symbol symbol{};
  Side side{};
  Price price{};
  std::uint32_t priority{};
  OrderId id{};
  Account account{};
  Quantity shown{}, hidden{}, display{};
  Stp stp{};
  bool operator==(const CanonicalOrder&) const = default;
};

// Per-symbol settings that change how the book behaves next.
struct SymbolState {
  Phase phase = Phase::Continuous;
  Allocation allocation{};
  bool operator==(const SymbolState&) const = default;
};
using SymbolStates = std::array<SymbolState, kMaxSymbol>;

struct CanonicalState {
  SymbolStates symbols{};
  // Sorted by symbol, side (buy first), price best first, then priority.
  std::vector<CanonicalOrder> orders;
  bool operator==(const CanonicalState&) const = default;
};

namespace state_detail {
inline bool before(const CanonicalOrder& a, const CanonicalOrder& b) {
  if (a.symbol != b.symbol) return a.symbol < b.symbol;
  if (a.side != b.side) return a.side < b.side;
  if (a.price != b.price) return a.side == Side::Buy ? a.price > b.price : a.price < b.price;
  return a.priority < b.priority;
}
}  // namespace state_detail

// `resting` lists orders in priority-acquisition order within each symbol, as
// MatchingEngine::snapshot() and the reference model return them. Snapshots
// of several shards may be concatenated: a symbol lives on one shard only.
// Throws std::out_of_range for a symbol outside 1..kMaxSymbol.
inline CanonicalState canonical(std::span<const RestingOrder> resting,
                                const SymbolStates& symbols = {}) {
  CanonicalState state{symbols, {}};
  state.orders.reserve(resting.size());
  std::array<std::uint32_t, kMaxSymbol> next{};
  for (const auto& [o, shown] : resting) {
    auto& rank = next.at(o.symbol - 1);
    state.orders.push_back({o.symbol, o.side, o.price, rank++, o.id, o.account, shown,
                            o.qty - shown, o.display, o.stp});
  }
  std::sort(state.orders.begin(), state.orders.end(), state_detail::before);
  return state;
}

template <class Engine>
concept StateSource = requires(const Engine& e, Symbol s) {
  { e.snapshot() } -> std::convertible_to<std::vector<RestingOrder>>;
  { e.phase(s) } -> std::same_as<Phase>;
  { e.allocation(s) } -> std::same_as<Allocation>;
};

template <class Engine>
SymbolStates symbol_states(const Engine& engine) {
  SymbolStates out{};
  for (Symbol s = 1; s <= kMaxSymbol; ++s) out[s - 1] = {engine.phase(s), engine.allocation(s)};
  return out;
}

// Sorts the snapshot: O(n log n). Call at checkpoints, not per request.
template <StateSource Engine>
CanonicalState canonical(const Engine& engine) {
  const auto resting = engine.snapshot();
  return canonical(resting, symbol_states(engine));
}

// 64-bit FNV-1a over explicit little-endian bytes, independent of the host's
// byte order and struct layout. Not cryptographic: it detects accidental
// divergence, not a forger. Each step is a bijection of the hash state, so two
// equal-length inputs that differ in a single byte always hash differently.
class Fnv1a {
 public:
  template <std::integral T>
  void put(T value) {
    using U = std::make_unsigned_t<T>;
    auto bits = static_cast<std::uint64_t>(static_cast<U>(value));
    for (std::size_t i = 0; i < sizeof(T); ++i, bits >>= 8) {
      hash_ ^= bits & 0xff;
      hash_ *= 1099511628211ULL;
    }
  }
  template <class E>
    requires std::is_enum_v<E>
  void put(E value) {
    put(static_cast<std::underlying_type_t<E>>(value));
  }
  [[nodiscard]] std::uint64_t value() const { return hash_; }

 private:
  std::uint64_t hash_ = 14695981039346656037ULL;
};

// "OMEST001": bump the digit whenever the encoding below changes, so a stored
// checksum is never compared against a different format.
inline constexpr std::uint64_t kStateFormat = 0x3130305453454d4fULL;

// One digest per symbol: its settings, its order count, then each order.
inline std::array<std::uint64_t, kMaxSymbol> symbol_checksums(const CanonicalState& state) {
  std::array<std::uint64_t, kMaxSymbol> out{};
  auto it = state.orders.begin();
  for (Symbol s = 1; s <= kMaxSymbol; ++s) {
    const auto end = std::find_if(it, state.orders.end(),
                                  [s](const CanonicalOrder& o) { return o.symbol != s; });
    const auto& config = state.symbols[s - 1];
    Fnv1a h;
    h.put(kStateFormat);
    h.put(s);
    h.put(config.phase);
    h.put(config.allocation.kind);
    h.put(config.allocation.fifo_percent);
    h.put(static_cast<std::uint64_t>(end - it));
    for (; it != end; ++it) {
      h.put(it->side);
      h.put(it->price);
      h.put(it->priority);
      h.put(it->id);
      h.put(it->account);
      h.put(it->shown);
      h.put(it->hidden);
      h.put(it->display);
      h.put(it->stp);
    }
    out[s - 1] = h.value();
  }
  return out;
}

// The whole state: the format tag followed by the per-symbol digests, so a
// mismatch can be narrowed to a symbol without re-serializing.
inline std::uint64_t checksum(const std::array<std::uint64_t, kMaxSymbol>& symbols) {
  Fnv1a h;
  h.put(kStateFormat);
  for (auto digest : symbols) h.put(digest);
  return h.value();
}
inline std::uint64_t checksum(const CanonicalState& state) {
  return checksum(symbol_checksums(state));
}
template <StateSource Engine>
std::uint64_t checksum(const Engine& engine) {
  return checksum(canonical(engine));
}
}  // namespace ome
