#include "ome/net/client.hpp"

#include <iostream>
#include <sstream>
#include <string>

namespace ome {
namespace {
Request parse(const std::string& action, std::istream& args) {
  OrderId id{};
  Symbol symbol{};
  Account account{};
  Price price{};
  Quantity qty{};
  if (action == "auction" || action == "uncross") {
    if (!(args >> symbol)) throw std::invalid_argument("expected symbol");
    if (action == "auction") return SetPhase{symbol, Phase::Auction, 0};
    Price reference = 0;
    if (!(args >> reference)) reference = 0;
    return SetPhase{symbol, Phase::Continuous, reference};
  }
  if (!(args >> id >> symbol)) throw std::invalid_argument("expected id symbol");
  if (action == "cancel" && args >> account) return CancelOrder{id, symbol, account};
  if (!(args >> price >> qty >> account))
    throw std::invalid_argument("expected price qty account");
  if (action == "modify") return ModifyOrder{id, symbol, price, qty, account};
  if (action != "buy" && action != "sell") throw std::invalid_argument("unknown command");
  std::string tif;
  Quantity display = 0;
  for (std::string option; args >> option;) {
    if (option == "gtc" || option == "ioc" || option == "fok") {
      tif = option;
    } else if (option.starts_with("show=")) {
      display = static_cast<Quantity>(std::stoul(option.substr(5)));
    } else {
      throw std::invalid_argument("expected gtc|ioc|fok or show=PEAK");
    }
  }
  return NewOrder{id,
                  symbol,
                  action == "buy" ? Side::Buy : Side::Sell,
                  price ? OrderType::Limit : OrderType::Market,
                  tif == "ioc"   ? TimeInForce::IOC
                  : tif == "fok" ? TimeInForce::FOK
                                 : TimeInForce::GTC,
                  price,
                  qty,
                  account,
                  Stp::None,
                  display};
}
void show(const Accepted& e) { std::cout << "accepted " << e.id; }
void show(const Rejected& e) {
  std::cout << "rejected " << e.id << " reason " << static_cast<int>(e.reason);
}
void show(const Cancelled& e) {
  std::cout << "cancelled " << e.id << " qty " << e.qty << " reason "
            << static_cast<int>(e.reason);
}
void show(const Modified& e) {
  std::cout << "modified " << e.id << " qty " << e.qty << " @ " << e.price;
}
void show(const Fill& e) {
  std::cout << "fill maker " << e.maker << " taker " << e.taker << " qty " << e.qty << " @ "
            << e.price;
}
void show(const PhaseChanged& e) {
  std::cout << "symbol " << e.symbol;
  if (e.phase == Phase::Auction) {
    std::cout << " auction";
  } else {
    std::cout << " continuous uncross " << e.volume << " @ " << e.price << " imbalance "
              << e.imbalance;
  }
}
void show(const BookUpdate& e) {
  std::cout << "symbol " << e.symbol << (e.side == Side::Buy ? " bid " : " ask ") << e.total
            << " @ " << e.price << " best " << e.best_total << " @ " << e.best;
}
}  // namespace
}  // namespace ome

int main(int argc, char** argv) try {
  int port = argc > 1 ? std::stoi(argv[1]) : 9000;
  if (port < 1 || port > 65535 || argc > 2)
    throw std::invalid_argument("usage: ome_client [port]");
  ome::Client client(port);
  std::string line;
  while (std::getline(std::cin, line)) {
    std::istringstream args(line);
    std::string cmd;
    if (!(args >> cmd)) continue;
    if (cmd == "quit") break;
    if (cmd == "ping") {
      client.ping();
      std::cout << "pong\n";
      continue;
    }
    try {
      for (const auto& e : client.execute(ome::parse(cmd, args))) {
        std::visit([](auto value) { ome::show(value); }, e);
        std::cout << '\n';
      }
    } catch (const std::invalid_argument& error) {
      std::cerr << error.what() << '\n';
    }
  }
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
