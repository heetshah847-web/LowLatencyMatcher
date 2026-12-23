#include "ome/net/server.hpp"

#include <csignal>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "ome/contracts/types.hpp"

namespace {
static_assert(std::atomic_bool::is_always_lock_free);
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true, std::memory_order_relaxed); }

// "2:prorata,3:split40" -> pro-rata on symbol 2, 40% FIFO split on symbol 3.
// Unlisted symbols stay FIFO.
void parse_allocation(const std::string& spec, ome::ServerConfig& config) {
  std::istringstream items(spec);
  for (std::string item; std::getline(items, item, ',');) {
    const auto colon = item.find(':');
    if (colon == std::string::npos)
      throw std::invalid_argument("allocation: expected SYMBOL:POLICY");
    const auto symbol = std::stoul(item.substr(0, colon));
    const auto name = item.substr(colon + 1);
    ome::Allocation policy;
    if (name == "prorata") {
      policy.kind = ome::Allocation::Kind::ProRata;
    } else if (name.starts_with("split")) {
      policy.kind = ome::Allocation::Kind::Split;
      const auto percent = std::stoul(name.substr(5));
      if (percent > 100) throw std::invalid_argument("allocation: split percent above 100");
      policy.fifo_percent = static_cast<std::uint8_t>(percent);
    } else if (name != "fifo") {
      throw std::invalid_argument("allocation: use fifo, prorata or splitNN");
    }
    if (symbol < 1 || symbol > ome::kMaxSymbol)
      throw std::invalid_argument("allocation: bad symbol");
    config.allocation[symbol - 1] = policy;
  }
}
}  // namespace
int main(int argc, char** argv) try {
  ome::ServerConfig config;
  // --wait=POLICY and --stage-wait=POLICY may appear anywhere; the rest are
  // positional.
  int kept = 1;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg = argv[i];
    auto* target = arg.starts_with("--wait=")         ? &config.wait
                   : arg.starts_with("--stage-wait=") ? &config.stage_wait
                                                      : nullptr;
    if (!target) {
      argv[kept++] = argv[i];
      continue;
    }
    auto policy = ome::parse_wait(arg.substr(arg.find('=') + 1));
    if (!policy)
      throw std::invalid_argument("wait: use spin, adaptive[:SPINS[:SLEEP_US]] or block[:SPINS]");
    *target = *policy;
  }
  argc = kept;
  auto port = argc > 1 ? std::stoi(argv[1]) : 9000;
  auto shards = argc > 2 ? std::stoi(argv[2]) : 1;
  if (port < 0 || port > 65535 || shards < 1 || shards > static_cast<int>(ome::kMaxSymbol) ||
      argc > 5)
    throw std::invalid_argument(
        "usage: ome_server [port] [shards] [journal] [allocation] [--wait=P] [--stage-wait=P]");
  config.port = port;
  config.shards = shards;
  if (argc > 3) config.journal = argv[3];
  if (argc > 4) parse_allocation(argv[4], config);
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  ome::run_server(config, stop);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
