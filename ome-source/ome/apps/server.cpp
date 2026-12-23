#include "ome/net/server.hpp"

#include <csignal>
#include <iostream>
#include <sstream>
#include <string>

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
  auto port = argc > 1 ? std::stoi(argv[1]) : 9000;
  auto shards = argc > 2 ? std::stoi(argv[2]) : 1;
  if (port < 0 || port > 65535 || shards < 1 || shards > static_cast<int>(ome::kMaxSymbol) ||
      argc > 6)
    throw std::invalid_argument(
        "usage: ome_server [port] [shards] [journal] [allocation] [risk]");
  config.port = port;
  config.shards = shards;
  if (argc > 3) config.journal = argv[3];
  if (argc > 4) parse_allocation(argv[4], config);
  if (argc > 5) parse_risk(argv[5], config);
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  ome::run_server(config, stop);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
