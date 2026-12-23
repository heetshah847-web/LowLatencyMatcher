// ome_recon: runs a simulator scenario through the engine, publishes the public
// feed over a faulty link and rebuilds the book in a subscriber, then reports
// how often the subscriber was stale, how it recovered and whether it was
// ever wrong while claiming to be live.
#include <charconv>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/recon/channel.hpp"
#include "ome/recon/subscriber.hpp"
#include "ome/sim/generator.hpp"

namespace {
using namespace ome;

std::uint64_t number(std::string_view arg) {
  std::uint64_t n{};
  const auto* end = arg.data() + arg.size();
  if (auto r = std::from_chars(arg.data(), end, n); r.ec != std::errc{} || r.ptr != end)
    throw std::invalid_argument("invalid number: " + std::string(arg));
  return n;
}

struct Options {
  sim::Scenario scenario;
  std::uint64_t count = 0, seed = 42, wait = 16, every = 8;
  recon::Faults faults;
};

int run(const Options& o) {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine(sink, std::size_t{o.scenario.max_live} + 1);
  sim::Generator generator(o.scenario, o.seed);
  recon::Publisher publisher;
  recon::Channel link(o.faults, o.seed + 1);
  recon::Subscriber sub;
  std::vector<recon::Message> sent, arrived;
  std::uint64_t stale = 0, stale_for = 0, checked = 0, wrong = 0, wrong_top = 0;
  for (std::uint64_t i = 0; i < o.count; ++i) {
    sink.events.clear();
    engine.process(generator.next().request);
    sent.clear();
    for (const auto& e : sink.events) {
      generator.observe(e);
      publisher.publish(e, sent);
    }
    arrived.clear();
    for (const auto& m : sent) link.send(m, arrived);
    for (const auto& m : arrived) sub.on(m);
    // Recovery policy: a snapshot at once when waiting cannot help, otherwise
    // after `wait` requests in case late messages close the gap.
    stale_for = sub.live() ? 0 : stale_for + 1;
    if (sub.needs_snapshot() || (stale_for > o.wait)) {
      sub.recover(recon::snapshot_of(publisher, engine));
      stale_for = 0;
    }
    stale += !sub.live();
    if (sub.live() && sub.last_seq() == publisher.seq() && i % o.every == 0) {
      ++checked;
      const auto truth = recon::visible_depth(engine);
      wrong += sub.depth() != truth;
      for (Symbol s = 1; s <= o.scenario.symbols; ++s)
        for (auto side : {Side::Buy, Side::Sell})
          wrong_top += sub.depth().best(s, side) != truth.best(s, side);
    }
  }
  const auto& c = sub.counters();
  const auto& s = o.scenario;
  std::printf("scenario=%.*s requests=%llu feed messages=%llu dropped=%llu corrupted=%llu\n",
              int(s.name.size()), s.name.data(), static_cast<unsigned long long>(o.count),
              static_cast<unsigned long long>(publisher.seq()),
              static_cast<unsigned long long>(link.dropped()),
              static_cast<unsigned long long>(link.corrupted()));
  std::printf(
      "subscriber: gaps=%llu duplicates=%llu integrity=%llu overflow=%llu recoveries=%llu "
      "stale=%.3f%% of requests\n",
      static_cast<unsigned long long>(c.gaps), static_cast<unsigned long long>(c.duplicates),
      static_cast<unsigned long long>(c.integrity),
      static_cast<unsigned long long>(c.overflow),
      static_cast<unsigned long long>(c.recoveries), 100.0 * stale / o.count);
  std::printf("checkpoints (live and caught up): %llu, wrong depth: %llu, wrong top: %llu\n",
              static_cast<unsigned long long>(checked), static_cast<unsigned long long>(wrong),
              static_cast<unsigned long long>(wrong_top));
  // Without corruption a wrong live book is a bug. With corruption, only the
  // top of book is guaranteed.
  return wrong_top || (!o.faults.corrupt && wrong) ? 3 : 0;
}
}  // namespace

int main(int argc, char** argv) try {
  std::vector<std::string_view> args(argv + 1, argv + argc);
  if (args.size() < 2) {
    std::cerr << "usage: ome_recon SCENARIO COUNT [--seed N] [--drop PPM] [--dup PPM] "
                 "[--delay PPM] [--corrupt PPM] [--wait REQUESTS] [--every N]\n"
                 "  PPM = per million messages; scenarios from ome_sim --list\n";
    return 2;
  }
  Options o;
  const auto scenario = sim::preset(args[0]);
  if (!scenario) throw std::invalid_argument("unknown scenario (see ome_sim --list)");
  o.scenario = *scenario;
  o.scenario.symbols = 4;
  o.count = number(args[1]);
  for (std::size_t i = 2; i + 1 < args.size(); i += 2) {
    const auto key = args[i];
    const auto value = number(args[i + 1]);
    const auto ppm = static_cast<std::uint32_t>(std::min<std::uint64_t>(value, 1'000'000));
    if (key == "--seed")
      o.seed = value;
    else if (key == "--drop")
      o.faults.drop = ppm;
    else if (key == "--dup")
      o.faults.duplicate = ppm;
    else if (key == "--delay")
      o.faults.delay = ppm;
    else if (key == "--corrupt")
      o.faults.corrupt = ppm;
    else if (key == "--wait")
      o.wait = value;
    else if (key == "--every" && value)
      o.every = value;
    else
      throw std::invalid_argument("unknown option: " + std::string(key));
  }
  if (args.size() % 2) throw std::invalid_argument("option without a value");
  return run(o);
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
