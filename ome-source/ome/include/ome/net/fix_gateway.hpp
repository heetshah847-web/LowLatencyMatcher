#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

namespace ome {
// A FIX 4.4 acceptor in front of ome_server. It speaks the binary protocol to
// the engine over one connection and keeps its own state in `state`: one
// session store per counterparty CompID and the order router log.
struct FixGatewayConfig {
  std::uint16_t port = 9878;  // 0 picks an ephemeral port.
  std::uint16_t engine_port = 9000;
  std::string comp_id = "OME";
  std::filesystem::path state = "fix_state";
};
// Prints "FIX_PORT <port>" once listening, then runs until `stop`.
void run_fix_gateway(const FixGatewayConfig& config, const std::atomic_bool& stop);
}  // namespace ome
