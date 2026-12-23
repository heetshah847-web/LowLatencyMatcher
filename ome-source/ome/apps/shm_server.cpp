#include <csignal>
#include <iostream>
#include <string>
#include <string_view>

#include "ome/contracts/types.hpp"
#include "ome/ipc/shm_server.hpp"

namespace {
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true, std::memory_order_relaxed); }

ome::WaitPolicy policy(std::string_view text) {
  auto parsed = ome::parse_wait(text);
  if (!parsed)
    throw std::invalid_argument("wait: use spin, adaptive[:SPINS[:SLEEP_US]] or block[:SPINS]");
  return *parsed;
}
}  // namespace

int main(int argc, char** argv) try {
  ome::ShmServerConfig config;
  int positional = 0;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg = argv[i];
    auto value = [&] { return arg.substr(arg.find('=') + 1); };
    if (arg.starts_with("--capacity="))
      config.capacity = std::stoull(std::string(value()));
    else if (arg.starts_with("--start-index="))
      config.start_index = std::stoull(std::string(value()));
    else if (arg.starts_with("--wait="))
      config.wait = policy(value());
    else if (arg.starts_with("--workers="))
      config.workers = policy(value());
    else if (arg.starts_with("--stages="))
      config.stages = policy(value());
    else if (positional == 0 && ++positional)
      config.name = arg;
    else if (positional == 1 && ++positional)
      config.shards = std::stoul(std::string(arg));
    else if (positional == 2 && ++positional)
      config.journal = arg;
    else
      positional = 99;
  }
  if (positional < 1 || positional > 3 || !config.name.starts_with("/") || config.shards < 1 ||
      config.shards > ome::kMaxSymbol)
    throw std::invalid_argument(
        "usage: ome_shm_server /NAME [shards] [journal] [--capacity=N] [--start-index=N] "
        "[--wait=P] [--workers=P] [--stages=P]");
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  ome::run_shm_server(config, stop);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
