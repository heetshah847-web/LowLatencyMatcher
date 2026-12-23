// ome_momentum: runs the P40 momentum bot against a synthetic trending market
// inside the P42 latency simulator and reports its decisions and P&L.
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ome/simtime/momentum_scenario.hpp"

namespace ome::simtime {
namespace {

std::int64_t number(std::string_view s) {
  std::int64_t n{};
  const auto* end = s.data() + s.size();
  auto r = std::from_chars(s.data(), end, n);
  if (r.ec != std::errc{} || r.ptr != end)
    throw std::invalid_argument("invalid number: " + std::string(s));
  return n;
}

// BASE[:JITTER]
DelayModel delay(std::string_view s) {
  const auto colon = s.find(':');
  if (colon == std::string_view::npos) return DelayModel::constant(number(s));
  return DelayModel{.base = number(s.substr(0, colon)), .jitter = number(s.substr(colon + 1))};
}

constexpr const char* kUsage =
    "usage: ome_momentum [options]\n"
    "  --seed S             link, regime and matcher seed (1)\n"
    "  --market-seed S      fair value and noise flow seed (1)\n"
    "  --duration NS        simulated run length (200000000)\n"
    "  --takers N           noise takers (2)\n"
    "  --lookback NS        observation window (1000000)\n"
    "  --threshold TICKS    move that triggers an order (3)\n"
    "  --cooldown NS        minimum time between orders (500000)\n"
    "  --think NS           decision-to-send delay (0)\n"
    "  --clip Q             order size (5)\n"
    "  --max-position Q     hard position limit (50)\n"
    "  --slippage TICKS     limit price beyond the last trade (2)\n"
    "  --fok                send FOK instead of IOC\n"
    "  --fees MAKER:TAKER   fees in basis points, negative = rebate (-1:2)\n"
    "  --entry B[:J]        bot order-entry delay ns (5000:2000)\n"
    "  --feed B[:J]         bot market-data delay ns (5000:2000)\n"
    "  --response B[:J]     bot private response delay ns (5000:2000)\n"
    "  --decisions          print every decision\n";

struct Options {
  MomentumScenario scenario;
  bool decisions = false;
};

Options parse(int argc, char** argv) {
  Options o;
  auto& s = o.scenario;
  for (int i = 1; i < argc; ++i) {
    const std::string_view flag = argv[i];
    if (flag == "--help" || flag == "-h") {
      std::cout << kUsage;
      std::exit(0);
    }
    if (flag == "--decisions") {
      o.decisions = true;
      continue;
    }
    if (flag == "--fok") {
      s.bot.tif = TimeInForce::FOK;
      continue;
    }
    if (i + 1 >= argc) throw std::invalid_argument("missing value for " + std::string(flag));
    const std::string_view v = argv[++i];
    if (flag == "--seed") s.seed = static_cast<std::uint64_t>(number(v));
    else if (flag == "--market-seed") s.market_seed = static_cast<std::uint64_t>(number(v));
    else if (flag == "--duration") s.duration = number(v);
    else if (flag == "--takers") s.takers = static_cast<int>(number(v));
    else if (flag == "--lookback") s.bot.lookback = number(v);
    else if (flag == "--threshold") s.bot.threshold = number(v);
    else if (flag == "--cooldown") s.bot.cooldown = number(v);
    else if (flag == "--think") s.bot.think = number(v);
    else if (flag == "--clip") s.bot.clip = static_cast<Quantity>(number(v));
    else if (flag == "--max-position") s.bot.max_position = number(v);
    else if (flag == "--slippage") s.bot.slippage = number(v);
    else if (flag == "--entry") s.bot_entry = delay(v);
    else if (flag == "--feed") s.bot_feed = delay(v);
    else if (flag == "--response") s.bot_response = delay(v);
    else if (flag == "--fees") {
      const auto colon = v.find(':');
      if (colon == std::string_view::npos) throw std::invalid_argument("--fees needs MAKER:TAKER");
      s.bot.fees = FeeSchedule{static_cast<std::int32_t>(number(v.substr(0, colon))),
                               static_cast<std::int32_t>(number(v.substr(colon + 1)))};
    } else {
      throw std::invalid_argument("unknown option " + std::string(flag) + "\n" + kUsage);
    }
  }
  if (s.takers < 0 || s.duration <= 0) throw std::invalid_argument("invalid scenario");
  return o;
}

int run(const Options& o) {
  const auto r = o.scenario.run();
  const auto& bot = *r.bot;
  const auto& l = bot.ledger();
  const auto mark = r.mark();
  if (o.decisions) {
    std::printf("# decided sent side price qty move id\n");
    for (const auto& d : bot.decisions())
      std::printf("%lld %lld %s %lld %u %lld %llu\n", static_cast<long long>(d.decided),
                  static_cast<long long>(d.sent), d.order.side == Side::Buy ? "buy" : "sell",
                  static_cast<long long>(d.order.price), d.order.qty,
                  static_cast<long long>(d.move), static_cast<unsigned long long>(d.order.id));
  }
  const auto& t = bot.orders();
  std::printf(
      "decisions=%zu risk_refusals=%llu taker_fills=%llu maker_fills=%llu bought=%llu "
      "sold=%llu\n",
      bot.decisions().size(), static_cast<unsigned long long>(bot.risk_refusals()),
      static_cast<unsigned long long>(l.taker_fills),
      static_cast<unsigned long long>(l.maker_fills), static_cast<unsigned long long>(l.bought),
      static_cast<unsigned long long>(l.sold));
  std::printf("rejects=%llu unfilled=%llu duplicate=%llu capacity=%llu residual_cancels=%llu\n",
              static_cast<unsigned long long>(t.rejects()),
              static_cast<unsigned long long>(t.rejects(Reason::Unfilled)),
              static_cast<unsigned long long>(t.rejects(Reason::Duplicate)),
              static_cast<unsigned long long>(t.rejects(Reason::Capacity)),
              static_cast<unsigned long long>(t.cancels()));
  std::printf("position=%lld mark=%lld cash=%lld fees=%lld gross_pnl=%lld net_pnl=%lld\n",
              static_cast<long long>(l.position), static_cast<long long>(mark),
              static_cast<long long>(l.cash), static_cast<long long>(l.fees),
              static_cast<long long>(l.gross(mark)), static_cast<long long>(l.equity(mark)));
  std::printf("requests=%zu deliveries=%zu end_ns=%lld fingerprint=%016llx\n",
              r.sim->requests().size(), r.sim->deliveries().size(),
              static_cast<long long>(r.sim->now()),
              static_cast<unsigned long long>(r.fingerprint()));
  return r.sim->engine().valid() ? 0 : 1;
}

}  // namespace
}  // namespace ome::simtime

int main(int argc, char** argv) try {
  return ome::simtime::run(ome::simtime::parse(argc, argv));
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 2;
}
