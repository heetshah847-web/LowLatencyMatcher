// Simulated market maker (P39): runs seeded background flow against a
// two-sided quoting bot in process, prints a per-period profit-and-loss
// table, and can record the request stream and replay it later.
#include <array>
#include <bit>
#include <charconv>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ome/protocol/codec.hpp"
#include "ome/sim/report.hpp"

namespace ome::sim {
namespace {

constexpr std::string_view kUsage = R"(usage:
  ome_market_maker run [options] [--record FILE]
  ome_market_maker replay FILE [--account A] [--fees M,T] [--start P] [--symbol S]
  ome_market_maker sweep [options] [--spreads H,...] [--skews K,...] [--seeds N]

run options (defaults in brackets):
  --seed N            background flow seed [42]
  --periods SPEC      regime:steps,...  regimes balanced, buying, selling
                      [balanced:2000,selling:1000,balanced:1000,buying:1000]
  --spread H          ticks from the reservation price to each quote [2]
  --size Q            units per side [10]
  --limit L           hard inventory limit, units [100]
  --skew K            units per tick of reservation-price skew, 0 = off [20]
  --start P           starting price [10000]
  --fees M,T          maker and taker fee per unit in 1/100 tick, negative
                      for a rebate [-1,3]
  --take P            percent of background requests that take [20]
  --bias P            pressure side's percent of takers when one-sided [85]
  --cancel P          percent of background requests that cancel [30]
  --actions N         background requests per step [4]
  --requote N         steps between quote updates [1]
  --account A         the bot's account [99]
  --record FILE       write every request as a 64-byte wire frame; the
                      period boundaries go to FILE.periods

replay reads FILE (and FILE.periods if present) into a fresh engine and
rebuilds account A's ledger from the stream alone.

sweep runs every spread and skew pair (defaults 1,2,3,5 and 0,10,25,50) on
seeds --seed .. --seed+N-1 (N defaults to 5) with the other run options and
prints per-seed means: P&L split into balanced and one-sided periods.
)";

template <class T>
T number(std::string_view text, std::string_view what) {
  T value{};
  const auto* end = text.data() + text.size();
  const auto [ptr, ec] = std::from_chars(text.data(), end, value);
  if (ec != std::errc{} || ptr != end || text.empty())
    throw std::invalid_argument(std::string("invalid ") + std::string(what) + ": " +
                                std::string(text));
  return value;
}

std::vector<std::string_view> split(std::string_view text, char sep) {
  std::vector<std::string_view> out;
  while (true) {
    const auto at = text.find(sep);
    out.push_back(text.substr(0, at));
    if (at == std::string_view::npos) return out;
    text.remove_prefix(at + 1);
  }
}

Regime regime(std::string_view text) {
  for (const auto r : {Regime::Balanced, Regime::Buying, Regime::Selling})
    if (name(r) == text) return r;
  throw std::invalid_argument("unknown regime: " + std::string(text));
}

std::vector<Period> periods(std::string_view spec) {
  std::vector<Period> out;
  for (const auto item : split(spec, ',')) {
    const auto parts = split(item, ':');
    if (parts.size() != 2) throw std::invalid_argument("period needs regime:steps");
    out.push_back({regime(parts[0]), number<std::uint32_t>(parts[1], "steps")});
  }
  return out;
}

Fees fees(std::string_view text) {
  const auto parts = split(text, ',');
  if (parts.size() != 2) throw std::invalid_argument("fees need MAKER,TAKER");
  return {number<Money>(parts[0], "maker fee"), number<Money>(parts[1], "taker fee")};
}

struct Options {
  MakerScenario scenario;
  std::optional<std::string> record;
  std::string input;
  std::vector<Price> spreads{1, 2, 3, 5};
  std::vector<std::int64_t> skews{0, 10, 25, 50};
  std::uint64_t seeds = 5;
};

template <class T>
std::vector<T> list(std::string_view text, std::string_view what) {
  std::vector<T> out;
  for (const auto item : split(text, ',')) out.push_back(number<T>(item, what));
  return out;
}

Options parse(int argc, char** argv, bool replaying) {
  Options o;
  auto& s = o.scenario;
  s.periods = periods("balanced:2000,selling:1000,balanced:1000,buying:1000");
  s.fees = {-1, 3};
  int i = 2;
  if (replaying) {
    if (argc < 3) throw std::invalid_argument("replay needs a FILE");
    o.input = argv[i++];
  }
  for (; i < argc; ++i) {
    const std::string_view flag = argv[i];
    if (i + 1 >= argc) throw std::invalid_argument("missing value for " + std::string(flag));
    const std::string_view value = argv[++i];
    if (flag == "--account") {
      s.bot = number<Account>(value, "account");
    } else if (flag == "--fees") {
      s.fees = fees(value);
    } else if (flag == "--start") {
      s.flow.start = s.quote.start = number<Price>(value, "start");
    } else if (flag == "--symbol" && replaying) {
      s.flow.symbol = number<Symbol>(value, "symbol");
    } else if (replaying) {
      throw std::invalid_argument("unknown replay option: " + std::string(flag));
    } else if (flag == "--seed") {
      s.seed = number<std::uint64_t>(value, "seed");
    } else if (flag == "--periods") {
      s.periods = periods(value);
    } else if (flag == "--spread") {
      s.quote.half_spread = number<Price>(value, "spread");
    } else if (flag == "--size") {
      s.quote.size = number<Quantity>(value, "size");
    } else if (flag == "--limit") {
      s.quote.limit = number<std::int64_t>(value, "limit");
    } else if (flag == "--skew") {
      s.quote.skew = number<std::int64_t>(value, "skew");
    } else if (flag == "--take") {
      s.flow.take_percent = number<std::uint32_t>(value, "take");
    } else if (flag == "--bias") {
      s.flow.bias_percent = number<std::uint32_t>(value, "bias");
    } else if (flag == "--cancel") {
      s.flow.cancel_percent = number<std::uint32_t>(value, "cancel");
    } else if (flag == "--actions") {
      s.flow.actions = number<std::uint32_t>(value, "actions");
    } else if (flag == "--requote") {
      s.requote_every = number<std::uint32_t>(value, "requote");
    } else if (flag == "--record") {
      o.record = std::string(value);
    } else if (flag == "--spreads") {
      o.spreads = list<Price>(value, "spread");
    } else if (flag == "--skews") {
      o.skews = list<std::int64_t>(value, "skew");
    } else if (flag == "--seeds") {
      o.seeds = number<std::uint64_t>(value, "seeds");
      if (!o.seeds) throw std::invalid_argument("--seeds must be positive");
    } else {
      throw std::invalid_argument("unknown option: " + std::string(flag));
    }
  }
  if (!replaying && !valid(s)) throw std::invalid_argument("invalid scenario settings");
  return o;
}

int run(const Options& o) {
  const auto& s = o.scenario;
  std::ofstream out;
  if (o.record) {
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(*o.record, std::ios::binary | std::ios::trunc);
  }
  std::uint64_t seq = 0;
  const auto report = simulate(s, [&](const Request& r) {
    if (!o.record) return;
    const auto bytes = std::bit_cast<std::array<char, 64>>(encode(frame_of(++seq, r)));
    out.write(bytes.data(), bytes.size());
  });
  if (o.record) {
    out.close();
    std::ofstream marks(*o.record + ".periods", std::ios::trunc);
    marks.exceptions(std::ios::badbit | std::ios::failbit);
    for (const auto& c : report.checkpoints)
      marks << name(c.period.regime) << ' ' << c.requests << '\n';
  }
  std::cout << "seed " << s.seed << "  quote +/-" << s.quote.half_spread << " x "
            << s.quote.size << "  limit " << s.quote.limit << "  skew " << s.quote.skew
            << "  fees maker " << format_money(s.fees.maker) << " taker "
            << format_money(s.fees.taker) << " per unit\n\n";
  std::cout << format_table(rows(report)) << '\n';
  const auto& c = report.counters;
  std::cout << "requests " << report.requests << "  events " << report.events << "  rejects "
            << report.rejects << "\nbot orders: new " << c.news << "  modify " << c.modifies
            << "  cancel " << c.cancels << "  rejected " << c.rejects << "\nworst case inventory "
            << report.worst_short << " .. " << report.worst_long << " (limit " << s.quote.limit
            << ")\nfinal mark " << format_money(report.checkpoints.back().mark)
            << "  book valid " << (report.book_valid ? "yes" : "NO") << '\n';
  if (o.record) std::cout << "recorded " << seq << " frames to " << *o.record << '\n';
  return report.book_valid && report.worst_long <= s.quote.limit &&
                 report.worst_short >= -s.quote.limit
             ? 0
             : 1;
}

int replay_file(const Options& o) {
  const auto& s = o.scenario;
  std::ifstream in(o.input, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open " + o.input);
  std::vector<std::uint64_t> at;
  std::vector<std::string> labels;
  if (std::ifstream marks(o.input + ".periods"); marks) {
    std::string label;
    std::uint64_t requests = 0;
    while (marks >> label >> requests) {
      labels.push_back(label);
      at.push_back(requests);
    }
  }
  AccountReplay account(s.flow.symbol, s.bot, s.fees, s.quote.start);
  std::uint64_t seq = 0;
  std::array<char, 64> buffer{};
  auto result = replay(account, 1 << 16, at, [&]() -> std::optional<Request> {
    if (!in.read(buffer.data(), buffer.size())) {
      if (in.gcount() != 0) throw std::runtime_error("truncated frame at the end");
      return std::nullopt;
    }
    const auto frame = decode(std::bit_cast<Bytes>(buffer));
    if (!frame || frame->seq != ++seq) throw std::runtime_error("invalid frame " + std::to_string(seq));
    auto request = request_of(*frame);
    if (!request) throw std::runtime_error("not a request at frame " + std::to_string(seq));
    return request;
  });
  labels.resize(at.size());
  labels.emplace_back("end");
  std::cout << "replayed " << result.requests << " requests for account " << s.bot << " ("
            << account.orders() << " orders)\n\n"
            << format_table(rows(result, labels)) << '\n'
            << "events " << result.events << "  rejects " << result.rejects << "  resting "
            << result.resting << "  book valid " << (result.book_valid ? "yes" : "NO") << '\n';
  return result.book_valid ? 0 : 1;
}

// Each pair runs on the same seeds, so pairs face identical background flow.
int sweep(const Options& o) {
  const auto& base = o.scenario;
  std::cout << "seeds " << base.seed << ".." << base.seed + o.seeds - 1 << "  size "
            << base.quote.size << "  limit " << base.quote.limit << "  take "
            << base.flow.take_percent << "%  bias " << base.flow.bias_percent
            << "%  means per seed, P&L in ticks\n\n";
  std::cout << std::format("{:>6} {:>5} {:>7} {:>8} {:>10} {:>9} {:>12} {:>12} {:>11} {:>11}\n",
                           "spread", "skew", "fills", "max|inv|", "spread", "fees",
                           "pnl balanced", "pnl 1-sided", "total pnl", "worst seed");
  const auto mean = [&](Money m) {
    return format_money(m / static_cast<Money>(o.seeds));
  };
  for (const auto spread : o.spreads) {
    for (const auto skew : o.skews) {
      auto s = base;
      s.quote.half_spread = spread;
      s.quote.skew = skew;
      if (!valid(s)) throw std::invalid_argument("invalid sweep point");
      std::uint64_t fills = 0;
      std::int64_t max_inventory = 0;
      Money captured = 0, paid = 0, balanced = 0, one_sided = 0, total = 0;
      Money worst = std::numeric_limits<Money>::max();
      for (std::uint64_t k = 0; k < o.seeds; ++k) {
        s.seed = base.seed + k;
        const auto report = simulate(s);
        Money prev = 0;
        for (const auto& c : report.checkpoints) {
          const auto pnl = c.ledger.pnl(c.mark);
          (c.period.regime == Regime::Balanced ? balanced : one_sided) += pnl - prev;
          prev = pnl;
          max_inventory = std::max({max_inventory, c.max_position, -c.min_position});
        }
        const auto& end = report.checkpoints.back().ledger;
        fills += end.fills;
        captured += end.spread;
        paid += end.fees;
        total += prev;
        worst = std::min(worst, prev);
      }
      std::cout << std::format("{:>6} {:>5} {:>7} {:>8} {:>10} {:>9} {:>12} {:>12} {:>11} {:>11}\n",
                               spread, skew, fills / o.seeds, max_inventory, mean(captured),
                               mean(paid), mean(balanced), mean(one_sided), mean(total),
                               format_money(worst));
    }
  }
  return 0;
}

}  // namespace
}  // namespace ome::sim

int main(int argc, char** argv) {
  try {
    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode == "run") return ome::sim::run(ome::sim::parse(argc, argv, false));
    if (mode == "replay") return ome::sim::replay_file(ome::sim::parse(argc, argv, true));
    if (mode == "sweep") return ome::sim::sweep(ome::sim::parse(argc, argv, false));
    std::cerr << ome::sim::kUsage;
    return mode == "--help" || mode == "-h" ? 0 : 2;
  } catch (const std::exception& e) {
    std::cerr << "ome_market_maker: " << e.what() << '\n';
    return 2;
  }
}
