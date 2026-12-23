#include "ome/net/server.hpp"

#include <csignal>
#include <iostream>
#include <string>
#include <string_view>

#include "ome/contracts/types.hpp"
#include "ome/persist/state_log.hpp"

namespace {
static_assert(std::atomic_bool::is_always_lock_free);
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true, std::memory_order_relaxed); }

// "qty=100,notional=50000,open=200000,position=1000" -> limits for every
// account. Omitted fields stay unlimited.
void parse_risk(const std::string& spec, ome::ServerConfig& config) {
  std::istringstream items(spec);
  for (std::string item; std::getline(items, item, ',');) {
    const auto equals = item.find('=');
    if (equals == std::string::npos) throw std::invalid_argument("risk: expected NAME=VALUE");
    const auto name = item.substr(0, equals);
    const auto value = std::stoull(item.substr(equals + 1));
    auto& r = config.risk;
    if (name == "qty") {
      if (value > UINT32_MAX) throw std::invalid_argument("risk: qty above 2^32-1");
      r.max_order_qty = static_cast<ome::Quantity>(value);
    } else if (name == "notional") {
      r.max_order_notional = value;
    } else if (name == "open") {
      r.max_open_notional = value;
    } else if (name == "position") {
      r.max_position = value;
    } else {
      throw std::invalid_argument("risk: use qty, notional, open or position");
    }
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
      argc > 7)
    throw std::invalid_argument(
        "usage: ome_server [port] [shards] [journal] [allocation] [checksum_every] [risk] "
        "[--wait=P] [--stage-wait=P]");
  config.port = port;
  config.shards = shards;
  if (argc > 3) config.journal = argv[3];
  // "2:prorata,3:split40" -> pro-rata on symbol 2, 40% FIFO split on symbol
  // 3; "-" keeps every symbol FIFO.
  if (argc > 4) config.allocation = ome::parse_allocation_spec(argv[4]);
  // After the allocation, in either order: a number sets checksum_every and a
  // NAME=VALUE list sets the risk limits ("-" leaves them off).
  for (int i = 5; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "-") continue;
    if (arg.find('=') != std::string::npos)
      parse_risk(arg, config);
    else
      config.checksum_every = std::stoull(arg);
  }
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  ome::run_server(config, stop);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
