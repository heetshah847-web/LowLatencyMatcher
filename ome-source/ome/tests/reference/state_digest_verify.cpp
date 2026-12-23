// P45 against the reference model: three independent implementations fed the
// same random stream must agree on the state checksum at every checkpoint, a
// restored engine must agree with the live one, and any single altered field
// must be caught and located.
#include <gtest/gtest.h>

#include <random>
#include <string>

#include "ome/core/state_digest.hpp"
#include "tests/reference/differential.hpp"

namespace ome {
namespace {
// Same policies as reference::Differential.
SymbolStates policies() {
  SymbolStates s{};
  s[1].allocation = {Allocation::Kind::ProRata, 0};
  s[2].allocation = {Allocation::Kind::Split, 40};
  return s;
}

template <class Engine>
void configure(Engine& engine) {
  const auto states = policies();
  for (Symbol s = 1; s <= kMaxSymbol; ++s)
    ASSERT_TRUE(engine.set_allocation(s, states[s - 1].allocation));
}

class Trio {
 public:
  explicit Trio(std::size_t capacity)
      : model_(sm_, capacity), flat_(sf_, capacity), tree_(st_, capacity) {
    const auto states = policies();
    for (Symbol s = 1; s <= kMaxSymbol; ++s) model_.set_allocation(s, states[s - 1].allocation);
    configure(flat_);
    configure(tree_);
  }
  void step(std::uint64_t bits) {
    const auto request = reference::generate(bits, model_);
    for (auto* sink : {&sm_, &sf_, &st_}) sink->events.clear();
    model_.process(request);
    flat_.process(request);
    tree_.process(request);
  }
  // The generator also drives auction phases (P15), so the model's own phase
  // goes into its expected state.
  [[nodiscard]] CanonicalState model() const {
    auto states = policies();
    for (Symbol s = 1; s <= kMaxSymbol; ++s) states[s - 1].phase = model_.phase(s);
    return canonical(model_.snapshot(), states);
  }
  const MatchingEngine<RecordingSink, true>& flat() const { return flat_; }
  const MatchingEngine<RecordingSink, false>& tree() const { return tree_; }

 private:
  RecordingSink sm_, sf_, st_;
  reference::Book model_;
  MatchingEngine<RecordingSink, true> flat_;
  MatchingEngine<RecordingSink, false> tree_;
};

void agree(std::uint64_t seed, std::size_t capacity, std::size_t steps) {
  SCOPED_TRACE("seed " + std::to_string(seed));
  std::mt19937_64 rng(seed);
  Trio trio(capacity);
  std::size_t nonempty = 0;
  for (std::size_t i = 1; i <= steps; ++i) {
    trio.step(rng());
    if (i % 64) continue;
    const auto expected = trio.model();
    const auto flat = canonical(trio.flat());
    if (auto diff = first_difference(expected, flat))
      FAIL() << "flat engine at step " << i << ": " << *diff;
    if (auto diff = first_difference(expected, canonical(trio.tree())))
      FAIL() << "tree engine at step " << i << ": " << *diff;
    ASSERT_EQ(checksum(expected), checksum(trio.flat()));
    ASSERT_EQ(checksum(expected), checksum(trio.tree()));
    nonempty += !expected.orders.empty();

    // A fresh engine restored from the snapshot is the same state.
    RecordingSink sink;
    MatchingEngine<RecordingSink> restored(sink, capacity);
    configure(restored);
    // A crossed call-phase book restores only once its symbol is in auction,
    // as the server journal does with a SetPhase record before the orders.
    for (Symbol s = 1; s <= kMaxSymbol; ++s)
      if (trio.flat().phase(s) == Phase::Auction) {
        ASSERT_TRUE(restored.start_auction(s));
      }
    for (const auto& r : trio.flat().snapshot()) ASSERT_TRUE(restored.restore(r));
    ASSERT_EQ(checksum(restored), checksum(expected)) << "restore at step " << i;
  }
  EXPECT_GT(nonempty, steps / 128);  // The stream really built books.
}

TEST(StateDigestDifferential, ModelFlatAndTreeAgreeAtEveryCheckpoint) {
  agree(0x45, 48, 20000);
  agree(0xc0ffee, 8, 5000);
}

// Alter each field of one random resting order in turn: the checksum must
// change and first_difference must name that symbol and order.
TEST(StateDigestDifferential, EverySingleFieldAlterationIsDetectedAndLocated) {
  std::mt19937_64 rng(4545);
  Trio trio(48);
  std::size_t checked = 0;
  for (std::size_t i = 1; i <= 20000; ++i) {
    trio.step(rng());
    if (i % 97) continue;
    const auto resting = trio.flat().snapshot();
    if (resting.empty()) continue;
    const auto base = canonical(resting, policies());
    const auto sum = checksum(base);
    const auto victim = rng() % resting.size();
    for (int field = 0; field < 5; ++field) {
      auto altered = resting;
      auto& [o, shown] = altered[victim];
      switch (field) {
        case 0:
          ++o.qty;  // One more hidden unit (or a bigger plain order with shown).
          if (!o.display) ++shown;
          break;
        case 1:
          o.price += o.side == Side::Buy ? -1 : 1;
          break;
        case 2:
          ++o.account;
          break;
        case 3:
          o.id += 1000;
          break;
        case 4:
          o.stp = o.stp == Stp::None ? Stp::CancelOldest : Stp::None;
          break;
      }
      const auto changed = canonical(altered, policies());
      EXPECT_NE(checksum(changed), sum) << "field " << field << " at step " << i;
      const auto where = first_difference(base, changed);
      ASSERT_TRUE(where) << "field " << field;
      EXPECT_EQ(where->rfind("symbol " + std::to_string(o.symbol) + ": order ", 0), 0U)
          << *where;
    }
    ++checked;
  }
  EXPECT_GT(checked, 100U);
}
}  // namespace
}  // namespace ome
