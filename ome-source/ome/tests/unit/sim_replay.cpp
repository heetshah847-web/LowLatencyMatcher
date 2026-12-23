#include <gtest/gtest.h>

#include <map>
#include <string_view>

#include "ome/core/matching_engine.hpp"
#include "ome/protocol/codec.hpp"
#include "ome/sim/generator.hpp"

namespace ome::sim {
namespace {

// FNV-1a over the wire encoding of each request plus its arrival time, so the
// fingerprint covers every field that leaves the generator.
struct Fingerprint {
  std::uint64_t value = 0xcbf29ce484222325ULL;
  void bytes(const void* data, std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) {
      value ^= static_cast<const unsigned char*>(data)[i];
      value *= 0x100000001b3ULL;
    }
  }
  void arrival(std::uint64_t seq, const Arrival& a) {
    const auto frame = encode(frame_of(seq, a.request));
    bytes(frame.data(), frame.size());
    bytes(&a.time_ns, sizeof a.time_ns);
  }
  template <class T>
  void event(const T& e) {
    const auto frame = encode(frame_of(0, Event{e}));
    bytes(frame.data(), frame.size());
  }
};

std::uint64_t open_loop(const Scenario& s, std::uint64_t seed, int count) {
  Generator g(s, seed);
  Fingerprint f;
  for (int i = 1; i <= count; ++i) f.arrival(i, g.next());
  return f.value;
}

// Done when: the same seed reproduces the same stream. Pinned per preset so a
// change to the generator, a scenario or the random source shows up here.
// Update the values only for an intended change, and say so in the commit.
TEST(SimReplay, OpenLoopStreamsArePinned) {
  const std::map<std::string_view, std::uint64_t> pinned{
      {"calm", 0x7ac0f35dde8c06ceULL},         {"bursty", 0x34cbeb73558a21dbULL},
      {"concentrated", 0x22c6b53cae60a7e3ULL}, {"wide", 0x2080d5a8ad1a3564ULL},
      {"sweepy", 0x4fea8c20b9674a70ULL},
  };
  for (const auto& s : kPresets) {
    const auto value = open_loop(s, 42, 100'000);
    EXPECT_EQ(value, open_loop(s, 42, 100'000)) << s.name;
    EXPECT_EQ(value, pinned.at(s.name)) << s.name << " is 0x" << std::hex << value;
  }
}

// Closed loop: the generator reacts to engine events, and two runs still
// produce identical requests and identical events.
TEST(SimReplay, ClosedLoopRunsAreIdentical) {
  auto run = [](const Scenario& s) {
    RecordingSink sink;
    MatchingEngine<RecordingSink> engine(sink, 8'192);
    Generator g(s, 7);
    Fingerprint f;
    for (int i = 1; i <= 50'000; ++i) {
      const auto a = g.next();
      f.arrival(i, a);
      sink.events.clear();
      engine.process(a.request);
      for (const auto& e : sink.events) {
        std::visit([&](const auto& v) { f.event(v); }, e);
        g.observe(e);
      }
    }
    return f.value;
  };
  for (auto s : kPresets) {
    s.symbols = 2;
    s.max_live = 4'000;
    EXPECT_EQ(run(s), run(s)) << s.name;
  }
}

}  // namespace
}  // namespace ome::sim
