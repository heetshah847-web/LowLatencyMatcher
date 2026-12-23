// ome_md_publisher: runs a matching engine over a generated or recorded
// request stream and publishes its book changes as a sequenced UDP feed, with
// a TCP snapshot/retransmit service for subscribers that miss packets.
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

#include "bench/md_flow.hpp"
#include "ome/core/matching_engine.hpp"
#include "ome/md/lossy.hpp"
#include "ome/md/net.hpp"
#include "ome/protocol/codec.hpp"

namespace {
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true); }

constexpr const char* kUsage =
    "usage: ome_md_publisher [--feed HOST:PORT]... [--recovery PORT] [--iface IP] [--ttl N]\n"
    "         [--requests N] [--rate PER_SEC] [--seed S] [--input FILE] [--linger SECONDS]\n"
    "         [--batch N] [--session N] [--drop P] [--dup P] [--reorder P]\n"
    "  --feed      multicast group or unicast subscriber, repeatable (239.255.29.1:29001)\n"
    "  --recovery  TCP snapshot/retransmit port on 127.0.0.1 (29002, 0 = any)\n"
    "  --rate      requests per second, 0 = unpaced (20000)\n"
    "  --batch     requests per packet flush; heartbeats also flush (1)\n"
    "  --input     replay a stream written by ome_replay --generate instead of generating\n"
    "  --linger    keep heartbeating and serving recovery after the stream (5)\n"
    "  --drop/--dup/--reorder  inject faults before the socket (seeded by --seed)\n";

struct Options {
  std::vector<ome::md::Endpoint> feeds;
  std::uint16_t recovery = 29002;
  ome::md::UdpSender::Options udp;
  std::uint64_t requests = 100'000, seed = 42;
  double rate = 20'000, linger = 5;
  std::uint64_t batch = 1;
  std::string input;
  std::uint32_t session = 0;
  ome::md::Faults faults;
};

Options parse(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help") {
      std::cout << kUsage;
      std::exit(0);
    }
    if (i + 1 >= argc) throw std::invalid_argument(kUsage);
    const std::string value = argv[++i];
    if (arg == "--feed") o.feeds.push_back(ome::md::parse_endpoint(value));
    else if (arg == "--recovery") o.recovery = static_cast<std::uint16_t>(std::stoul(value));
    else if (arg == "--iface") o.udp.iface = value;
    else if (arg == "--ttl") o.udp.ttl = std::stoi(value);
    else if (arg == "--requests") o.requests = std::stoull(value);
    else if (arg == "--rate") o.rate = std::stod(value);
    else if (arg == "--batch") o.batch = std::max<std::uint64_t>(1, std::stoull(value));
    else if (arg == "--seed") o.seed = std::stoull(value);
    else if (arg == "--input") o.input = value;
    else if (arg == "--linger") o.linger = std::stod(value);
    else if (arg == "--session") o.session = static_cast<std::uint32_t>(std::stoul(value));
    else if (arg == "--drop") o.faults.drop = std::stod(value);
    else if (arg == "--dup") o.faults.duplicate = std::stod(value);
    else if (arg == "--reorder") o.faults.reorder = std::stod(value);
    else throw std::invalid_argument(kUsage);
  }
  if (o.feeds.empty()) o.feeds.push_back({"239.255.29.1", 29001});
  if (!o.session)
    o.session = static_cast<std::uint32_t>(
        std::chrono::system_clock::now().time_since_epoch().count() & 0x7fffffff);
  return o;
}

// Requests from a recorded stream, or generated.
class Source {
 public:
  explicit Source(const Options& o) : flow_(o.seed), limit_(o.requests) {
    if (!o.input.empty()) {
      in_.open(o.input, std::ios::binary);
      if (!in_) throw std::runtime_error("cannot open " + o.input);
    }
  }
  bool next(ome::Request& r) {
    if (count_ >= limit_) return false;
    ++count_;
    if (!in_.is_open()) {
      r = flow_.next();
      return true;
    }
    std::array<char, 64> buffer{};
    if (!in_.read(buffer.data(), buffer.size())) return false;
    auto frame = ome::decode(std::bit_cast<ome::Bytes>(buffer));
    auto request = frame ? ome::request_of(*frame) : std::nullopt;
    if (!request) throw std::runtime_error("invalid frame " + std::to_string(count_));
    r = *request;
    return true;
  }

 private:
  ome::bench::BookFlow flow_;
  std::ifstream in_;
  std::uint64_t count_ = 0, limit_;
};
}  // namespace

int main(int argc, char** argv) try {
  using Clock = std::chrono::steady_clock;
  const auto options = parse(argc, argv);
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);

  ome::md::UdpSender sender(options.feeds, options.udp);
  ome::md::LossyChannel faults(options.faults, options.seed,
                               [&](std::span<const std::byte> b) { sender.send(b); });
  std::mutex lock;
  ome::md::Publisher publisher(options.session,
                               [&](std::span<const std::byte> b) { faults.send(b); });
  ome::MatchingEngine<ome::md::Publisher> engine(publisher);
  ome::md::RecoveryServer recovery(options.recovery, [&](const ome::md::RecoveryRequest& r) {
    std::lock_guard guard(lock);
    return ome::md::serve(publisher, r);
  });
  std::cout << "RECOVERY " << recovery.port() << " SESSION " << options.session << std::endl;

  Source source(options);
  const auto start = Clock::now();
  auto last_beat = start, last_report = start;
  std::uint64_t done = 0;
  ome::Request request;
  auto report = [&](const char* tag) {
    std::lock_guard guard(lock);
    const auto& s = publisher.stats();
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    std::printf("%s t=%.1fs requests=%llu seq=%llu packets=%llu bytes=%llu levels=%zu "
                "dropped=%llu send_errors=%llu recovery_requests=%llu digest=%016llx\n",
                tag, seconds, static_cast<unsigned long long>(done),
                static_cast<unsigned long long>(publisher.last_seq()),
                static_cast<unsigned long long>(s.packets),
                static_cast<unsigned long long>(s.bytes), publisher.book().size(),
                static_cast<unsigned long long>(faults.stats().dropped),
                static_cast<unsigned long long>(sender.errors()),
                static_cast<unsigned long long>(recovery.requests()),
                static_cast<unsigned long long>(publisher.book().digest()));
    std::fflush(stdout);
  };
  while (!stop) {
    auto now = Clock::now();
    if (options.rate > 0) {
      const auto due = start + std::chrono::duration_cast<Clock::duration>(
                                   std::chrono::duration<double>(done / options.rate));
      if (now < due) {
        if (due - now > std::chrono::microseconds(200))
          std::this_thread::sleep_for(std::chrono::microseconds(100));
        continue;
      }
    }
    {
      std::lock_guard guard(lock);
      if (!source.next(request)) break;
      engine.process(request);
      if (++done % options.batch == 0) publisher.flush();
      if (now - last_beat > std::chrono::milliseconds(100)) {
        publisher.heartbeat();
        last_beat = now;
      }
    }
    if (now - last_report > std::chrono::seconds(1)) {
      last_report = now;
      report("STATS");
    }
  }
  const auto linger_end =
      Clock::now() + std::chrono::duration_cast<Clock::duration>(
                         std::chrono::duration<double>(options.linger));
  while (!stop && Clock::now() < linger_end) {
    {
      std::lock_guard guard(lock);
      publisher.heartbeat();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  report("FINAL");
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
