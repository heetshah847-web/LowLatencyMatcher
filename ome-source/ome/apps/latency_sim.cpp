// ome_latency_sim: replays a request stream through the P42 latency simulator.
//
// Requests are offered at a fixed rate, independent of completions, so a
// matcher that falls behind shows growing queue time instead of a lower send
// rate. Each request goes to participant (account mod N), which keeps an
// order and its cancel on the same FIFO entry link.
#include <array>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ome/protocol/codec.hpp"
#include "ome/simtime/trace.hpp"

namespace ome::simtime {
namespace {

std::int64_t number(std::string_view s) {
  std::int64_t n{};
  const auto* end = s.data() + s.size();
  auto r = std::from_chars(s.data(), end, n);
  if (r.ec != std::errc{} || r.ptr != end) throw std::invalid_argument("invalid number: " + std::string(s));
  return n;
}

// Splits "a:b:c" into exactly `n` numbers.
std::vector<std::int64_t> fields(std::string_view s, std::size_t n) {
  std::vector<std::int64_t> out;
  while (true) {
    const auto colon = s.find(':');
    out.push_back(number(s.substr(0, colon)));
    if (colon == std::string_view::npos) break;
    s.remove_prefix(colon + 1);
  }
  if (out.size() != n) throw std::invalid_argument("expected " + std::to_string(n) + " fields");
  return out;
}

// BASE[:JITTER]
DelayModel delay(std::string_view s) {
  if (s.find(':') == std::string_view::npos) return DelayModel::constant(number(s));
  const auto f = fields(s, 2);
  return DelayModel{.base = f[0], .jitter = f[1]};
}

struct Options {
  const char* path = nullptr;
  std::uint32_t participants = 2;
  std::int64_t rate = 100'000;  // Requests per second offered.
  std::uint64_t limit = 0;      // 0 = whole stream.
  SimConfig config{.matching = DelayModel::constant(500)};
  DelayModel entry = DelayModel::constant(5000), response = DelayModel::constant(5000),
             feed = DelayModel::constant(5000);
  bool trace = false;
};

constexpr const char* kUsage =
    "usage: ome_latency_sim FILE [options]\n"
    "  --participants N        participants, request -> account mod N (default 2)\n"
    "  --rate R                offered requests per second (default 100000)\n"
    "  --limit N               only the first N requests\n"
    "  --seed S                simulator seed (default 1)\n"
    "  --entry B[:J]           order-entry delay ns, base and uniform jitter (5000)\n"
    "  --response B[:J]        private response delay ns (5000)\n"
    "  --feed B[:J]            public market-data delay ns (5000)\n"
    "  --match B[:J]           matcher service time ns per request (500)\n"
    "  --per-event NS          extra service time per emitted event (0)\n"
    "  --spike PPM:NS          add NS to a link message with probability PPM/1e6\n"
    "  --burst START:END:NS    add NS to every link message sent in [START, END)\n"
    "  --slow NMIN:NMAX:SMIN:SMAX:PCT\n"
    "                          shared regime: normal and slow period lengths, and\n"
    "                          the delay percentage while slow (correlated slowdown)\n"
    "  --trace                 print one line per request timeline\n";

Options parse(int argc, char** argv) {
  if (argc < 2) throw std::invalid_argument(kUsage);
  if (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
    std::cout << kUsage;
    std::exit(0);
  }
  Options o;
  o.path = argv[1];
  std::uint32_t spike_ppm = 0;
  Nanos spike = 0;
  std::vector<Burst> bursts;
  for (int i = 2; i < argc; ++i) {
    const std::string_view flag = argv[i];
    if (flag == "--trace") {
      o.trace = true;
      continue;
    }
    if (i + 1 >= argc) throw std::invalid_argument("missing value for " + std::string(flag));
    const std::string_view v = argv[++i];
    if (flag == "--participants") o.participants = static_cast<std::uint32_t>(number(v));
    else if (flag == "--rate") o.rate = number(v);
    else if (flag == "--limit") o.limit = static_cast<std::uint64_t>(number(v));
    else if (flag == "--seed") o.config.seed = static_cast<std::uint64_t>(number(v));
    else if (flag == "--entry") o.entry = delay(v);
    else if (flag == "--response") o.response = delay(v);
    else if (flag == "--feed") o.feed = delay(v);
    else if (flag == "--match") o.config.matching = delay(v);
    else if (flag == "--per-event") o.config.per_event = number(v);
    else if (flag == "--spike") {
      const auto f = fields(v, 2);
      spike_ppm = static_cast<std::uint32_t>(f[0]);
      spike = f[1];
    } else if (flag == "--burst") {
      const auto f = fields(v, 3);
      bursts.push_back(Burst{f[0], f[1], f[2]});
    } else if (flag == "--slow") {
      const auto f = fields(v, 5);
      o.config.regime = RegimeModel{f[0], f[1], f[2], f[3], static_cast<std::uint32_t>(f[4])};
    } else {
      throw std::invalid_argument("unknown option " + std::string(flag) + "\n" + kUsage);
    }
  }
  if (o.participants == 0 || o.rate <= 0) throw std::invalid_argument("participants and rate must be positive");
  for (auto* m : {&o.entry, &o.response, &o.feed}) {
    m->spike_ppm = spike_ppm;
    m->spike = spike;
    m->bursts = bursts;
  }
  return o;
}

std::vector<Request> load(const char* path, std::uint64_t limit) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open input stream");
  std::vector<Request> out;
  std::array<char, 64> buffer{};
  while ((!limit || out.size() < limit) && in.read(buffer.data(), buffer.size())) {
    const auto frame = decode(std::bit_cast<Bytes>(buffer));
    const auto request = frame ? request_of(*frame) : std::nullopt;
    if (!request) throw std::runtime_error("invalid request at frame " + std::to_string(out.size() + 1));
    out.push_back(*request);
  }
  return out;
}

Account account_of(const Request& r) {
  return std::visit(
      [](const auto& v) -> Account {
        // An auction phase command (P15) belongs to no account.
        if constexpr (requires { v.account; }) return v.account;
        else return 0;
      },
      r);
}

void row(const char* name, const Percentiles& p) {
  std::printf("%-9s %9zu %9lld %9lld %9lld %9lld %9lld %9lld\n", name, p.count,
              static_cast<long long>(p.min), static_cast<long long>(p.p50),
              static_cast<long long>(p.p90), static_cast<long long>(p.p99),
              static_cast<long long>(p.p999), static_cast<long long>(p.max));
}

int run(const Options& o) {
  const auto requests = load(o.path, o.limit);
  std::vector<Links> links(o.participants,
                           Links{.entry = o.entry, .response = o.response, .feed = o.feed});
  LatencySim sim(o.config, links);
  // Integer schedule: request i is offered at floor(i * 1e9 / rate).
  for (std::size_t i = 0; i < requests.size(); ++i) {
    const auto n = static_cast<std::int64_t>(i);
    const auto at = n / o.rate * 1'000'000'000 + n % o.rate * 1'000'000'000 / o.rate;
    sim.send(account_of(requests[i]) % o.participants, at, requests[i]);
  }
  sim.run();

  std::uint64_t fills = 0, rejects = 0;
  for (const auto& d : sim.deliveries()) {
    if (d.route != Route::Public) {
      rejects += std::holds_alternative<Rejected>(d.event);
      continue;
    }
    fills += std::holds_alternative<Fill>(d.event);
  }
  if (o.trace) {
    std::printf("# request participant sent arrived started done events\n");
    for (std::size_t i = 0; i < sim.requests().size(); ++i) {
      const auto& r = sim.requests()[i];
      std::printf("%zu %u %lld %lld %lld %lld %u\n", i, r.participant,
                  static_cast<long long>(r.sent), static_cast<long long>(r.arrived),
                  static_cast<long long>(r.started), static_cast<long long>(r.done), r.events);
    }
  }
  const auto last = sim.requests().empty() ? Nanos{0} : sim.requests().back().sent;
  const auto end = sim.now();
  std::printf("requests=%zu fills=%llu rejects=%llu max_queue=%zu offered_span_ns=%lld "
              "end_ns=%lld fingerprint=%016llx\n",
              sim.requests().size(), static_cast<unsigned long long>(fills),
              static_cast<unsigned long long>(rejects), sim.max_queue_depth(),
              static_cast<long long>(last), static_cast<long long>(end),
              static_cast<unsigned long long>(fingerprint(sim)));
  const auto report = stage_report(sim);
  std::printf("%-9s %9s %9s %9s %9s %9s %9s %9s\n", "stage_ns", "count", "min", "p50", "p90",
              "p99", "p99.9", "max");
  row("entry", report.entry);
  row("queue", report.queue);
  row("service", report.service);
  row("response", report.response);
  row("feed", report.feed);
  row("ack", report.ack);
  return sim.engine().valid() ? 0 : 1;
}

}  // namespace
}  // namespace ome::simtime

int main(int argc, char** argv) try {
  return ome::simtime::run(ome::simtime::parse(argc, argv));
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 2;
}
