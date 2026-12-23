#include <csignal>
#include <iostream>
#include <string>

#include "ome/net/fix_gateway.hpp"

namespace {
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true, std::memory_order_relaxed); }
}  // namespace

int main(int argc, char** argv) try {
  if (argc > 5) {
    std::cerr << "usage: ome_fix_gateway [fix_port] [engine_port] [state_dir] [comp_id]\n";
    return 1;
  }
  ome::FixGatewayConfig config;
  auto port = [](const char* text) {
    const auto value = std::stoi(text);
    if (value < 0 || value > 65535) throw std::invalid_argument("port out of range");
    return static_cast<std::uint16_t>(value);
  };
  if (argc > 1) config.port = port(argv[1]);
  if (argc > 2) config.engine_port = port(argv[2]);
  if (argc > 3) config.state = argv[3];
  if (argc > 4) config.comp_id = argv[4];
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  ome::run_fix_gateway(config, stop);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
