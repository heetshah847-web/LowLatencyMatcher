// ome_md_subscriber: joins the feed of ome_md_publisher, rebuilds its level
// book, recovers missed packets over TCP and prints book and feed health.
#include <chrono>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

#include "ome/md/lossy.hpp"
#include "ome/md/net.hpp"

namespace {
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true); }

constexpr const char* kUsage =
    "usage: ome_md_subscriber [--feed HOST:PORT] [--recovery HOST:PORT] [--iface IP]\n"
    "         [--seconds T] [--idle T] [--top N] [--seed S]\n"
    "         [--drop P] [--dup P] [--reorder P]\n"
    "  --feed      multicast group, or 127.0.0.1:PORT for unicast (239.255.29.1:29001)\n"
    "  --recovery  publisher's TCP recovery service (127.0.0.1:29002)\n"
    "  --seconds   stop after T seconds (0 = until Ctrl+C or idle)\n"
    "  --idle      stop after T seconds without packets once synced (3)\n"
    "  --top       symbols to print each second (4)\n"
    "  --drop/--dup/--reorder  inject faults after the socket (seeded by --seed)\n";

void print_health(const ome::md::Subscriber& sub, const char* tag, double seconds) {
  const auto& h = sub.health();
  std::printf("%s t=%.1fs seq=%llu stale=%d levels=%zu packets=%llu messages=%llu gaps=%llu "
              "duplicates=%llu reordered=%llu malformed=%llu retransmit_requests=%llu "
              "retransmitted=%llu snapshots=%llu failures=%llu digest=%016llx\n",
              tag, seconds,
              static_cast<unsigned long long>(sub.expected() ? sub.expected() - 1 : 0),
              sub.stale(), sub.book().size(), static_cast<unsigned long long>(h.packets),
              static_cast<unsigned long long>(h.messages),
              static_cast<unsigned long long>(h.gaps),
              static_cast<unsigned long long>(h.duplicates),
              static_cast<unsigned long long>(h.reordered),
              static_cast<unsigned long long>(h.malformed),
              static_cast<unsigned long long>(h.retransmit_requests),
              static_cast<unsigned long long>(h.retransmitted),
              static_cast<unsigned long long>(h.snapshots),
              static_cast<unsigned long long>(h.recovery_failures),
              static_cast<unsigned long long>(sub.book().digest()));
}
}  // namespace

int main(int argc, char** argv) try {
  using Clock = std::chrono::steady_clock;
  ome::md::Endpoint feed{"239.255.29.1", 29001}, recovery{"127.0.0.1", 29002};
  std::string iface = "127.0.0.1";
  double seconds = 0, idle = 3;
  unsigned top = 4;
  std::uint64_t seed = 1;
  ome::md::Faults faults;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help") {
      std::cout << kUsage;
      return 0;
    }
    if (i + 1 >= argc) throw std::invalid_argument(kUsage);
    const std::string value = argv[++i];
    if (arg == "--feed") feed = ome::md::parse_endpoint(value);
    else if (arg == "--recovery") recovery = ome::md::parse_endpoint(value);
    else if (arg == "--iface") iface = value;
    else if (arg == "--seconds") seconds = std::stod(value);
    else if (arg == "--idle") idle = std::stod(value);
    else if (arg == "--top") top = static_cast<unsigned>(std::stoul(value));
    else if (arg == "--seed") seed = std::stoull(value);
    else if (arg == "--drop") faults.drop = std::stod(value);
    else if (arg == "--dup") faults.duplicate = std::stod(value);
    else if (arg == "--reorder") faults.reorder = std::stod(value);
    else throw std::invalid_argument(kUsage);
  }
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);

  ome::md::UdpReceiver receiver(feed.host, feed.port, iface);
  ome::md::TcpRecovery source(recovery.port, recovery.host);
  ome::md::Subscriber sub(&source);
  ome::md::LossyChannel link(faults, seed,
                             [&](std::span<const std::byte> b) { sub.on_packet(b); });
  std::cout << "LISTENING " << feed.host << ':' << receiver.port() << std::endl;

  const auto start = Clock::now();
  auto last_packet = start, last_report = start;
  auto elapsed = [&] { return std::chrono::duration<double>(Clock::now() - start).count(); };
  while (!stop) {
    const auto bytes = receiver.receive(20);
    const auto now = Clock::now();
    if (!bytes.empty()) {
      link.send(bytes);
      last_packet = now;
    } else {
      if (sub.session()) sub.poll();  // Before the first packet there is no publisher to ask.
    }
    if (seconds > 0 && elapsed() >= seconds) break;
    if (sub.synced() && std::chrono::duration<double>(now - last_packet).count() > idle) break;
    if (now - last_report >= std::chrono::seconds(1)) {
      last_report = now;
      print_health(sub, "HEALTH", elapsed());
      for (ome::Symbol s = 1; s <= top && s <= ome::kMaxSymbol; ++s) {
        const auto t = sub.book().top(s);
        if (!t.bid && !t.ask) continue;
        std::printf("  symbol %u  bid %llu @ %lld  |  ask %llu @ %lld\n", s,
                    static_cast<unsigned long long>(t.bid_size), static_cast<long long>(t.bid),
                    static_cast<unsigned long long>(t.ask_size),
                    static_cast<long long>(t.ask));
      }
      std::fflush(stdout);
    }
  }
  link.flush();
  if (sub.session()) sub.poll();
  print_health(sub, "FINAL", elapsed());
  return sub.stale() ? 2 : 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
