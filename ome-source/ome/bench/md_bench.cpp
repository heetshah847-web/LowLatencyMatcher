// ome_md_bench: P29 market-data costs.
//   1. Engine + publisher (encode, sequence, history, level book) against the
//      engine alone, per request and per published message.
//   2. Subscriber decode + apply per message.
//   3. UDP multicast loopback: publish-to-apply latency and delivery at
//      several offered packet rates, one and two receivers.
//   4. Recovery time over TCP: retransmit of K missed messages, and snapshot
//      of a book with L levels.
// usage: ome_md_bench [requests=200000] [repetitions=5]
// Above ~300,000 requests BookFlow fills the engine and requests start to be
// rejected, which lowers messages per request.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bench/histogram.hpp"
#include "bench/md_flow.hpp"
#include "ome/core/matching_engine.hpp"
#include "ome/md/net.hpp"

namespace ome::md {
namespace {
using Clock = std::chrono::steady_clock;
double since(Clock::time_point t) {
  return std::chrono::duration<double>(Clock::now() - t).count();
}
double median(std::vector<double> v) {
  std::ranges::sort(v);
  return v[v.size() / 2];
}
std::vector<Request> workload(std::size_t n) {
  bench::BookFlow flow(42);
  std::vector<Request> out(n);
  for (auto& r : out) r = flow.next();
  return out;
}

struct NullSink {
  std::uint64_t events = 0;
  template <class T>
  void on(const T&) {
    ++events;
  }
};

void publish_cost(const std::vector<Request>& requests, int reps) {
  std::printf("== 1. Engine alone vs engine + publisher, %zu requests, median of %d\n",
              requests.size(), reps);
  std::vector<double> base, pub1, pub16;
  std::uint64_t messages = 0, packets = 0, bytes = 0, packets16 = 0;
  for (int rep = 0; rep < reps; ++rep) {
    {
      NullSink sink;
      MatchingEngine<NullSink> engine(sink);
      const auto t = Clock::now();
      for (const auto& r : requests) engine.process(r);
      base.push_back(since(t));
    }
    for (std::size_t batch : {1, 16}) {
      std::uint64_t sent = 0;
      Publisher publisher(1, [&](std::span<const std::byte> b) { sent += b.size(); });
      MatchingEngine<Publisher> engine(publisher);
      const auto t = Clock::now();
      std::size_t i = 0;
      for (const auto& r : requests) {
        engine.process(r);
        if (++i % batch == 0) publisher.flush();
      }
      publisher.flush();
      (batch == 1 ? pub1 : pub16).push_back(since(t));
      if (batch == 1) {
        messages = publisher.stats().messages;
        packets = publisher.stats().packets;
        bytes = sent;
      } else {
        packets16 = publisher.stats().packets;
      }
    }
  }
  const double n = requests.size();
  std::printf("engine alone          %7.1f ns/request\n", median(base) / n * 1e9);
  std::printf("engine + publisher    %7.1f ns/request  flush every request: %llu packets\n",
              median(pub1) / n * 1e9, static_cast<unsigned long long>(packets));
  std::printf("engine + publisher    %7.1f ns/request  flush every 16:      %llu packets\n",
              median(pub16) / n * 1e9, static_cast<unsigned long long>(packets16));
  std::printf("published %llu messages (%.2f per request), %llu bytes, %.1f bytes/packet\n",
              static_cast<unsigned long long>(messages), messages / n,
              static_cast<unsigned long long>(bytes), double(bytes) / packets);
  std::printf("publisher overhead    %7.1f ns/message (flush 1), %.1f ns/message (flush 16)\n",
              (median(pub1) - median(base)) / messages * 1e9,
              (median(pub16) - median(base)) / messages * 1e9);
  std::printf("throughput            %.2f M messages/s encoded with flush 1\n\n",
              messages / median(pub1) / 1e6);
}

void subscribe_cost(const std::vector<Request>& requests, int reps) {
  std::vector<Buffer> packets;
  auto keep = [&](std::span<const std::byte> b) { packets.emplace_back(b.begin(), b.end()); };
  Publisher publisher(1, keep);
  MatchingEngine<Publisher> engine(publisher);
  for (const auto& r : requests) {
    engine.process(r);
    publisher.flush();
  }
  std::vector<double> times;
  for (int rep = 0; rep < reps; ++rep) {
    // Join at sequence 1 with an empty snapshot: the stream is complete.
    struct Join : RecoverySource {
      std::vector<Buffer> request(const RecoveryRequest&) override {
        return {encode({kVersion, kSnapshot | kLastSnapshot, 0, 1, 0}, {})};
      }
    } join;
    Subscriber s(&join);
    const auto t = Clock::now();
    for (const auto& p : packets) s.on_packet(p);
    times.push_back(since(t));
    if (s.book() != publisher.book()) std::printf("MISMATCH\n");
  }
  std::printf("== 2. Subscriber decode + apply: %.1f ns/message, %.1f ns/packet "
              "(%zu packets)\n\n",
              median(times) / publisher.stats().messages * 1e9,
              median(times) / packets.size() * 1e9, packets.size());
}

// Pre-encoded packets with a send timestamp slot each; receivers look the
// packet up by its first sequence.
void udp_latency(const std::vector<Request>& requests) {
  std::printf("== 3. UDP multicast loopback 239.255.29.9:29109, publish-to-apply latency\n");
  std::printf("%10s %5s %10s %10s %9s %8s %8s %8s %9s %9s\n", "offered/s", "rx", "sent/s",
              "send ns", "deliver%", "p50 us", "p99 us", "p99.9 us", "max us", "recover");
  std::vector<Buffer> packets;
  std::vector<std::uint64_t> first;
  auto keep = [&](std::span<const std::byte> b) { packets.emplace_back(b.begin(), b.end()); };
  Publisher source(9, keep,
                   1 << 20);
  MatchingEngine<Publisher> engine(source);
  for (std::size_t i = 0; i < std::min<std::size_t>(requests.size(), 400'000); ++i) {
    engine.process(requests[i]);
    source.flush();
  }
  for (const auto& p : packets) first.push_back(decode(p)->header.seq);
  for (double rate : {50'000.0, 100'000.0, 200'000.0, 0.0}) {
    for (int receivers : {1, 2}) {
      const std::size_t count =
          rate > 0 ? std::min<std::size_t>(packets.size(), rate) : packets.size();
      std::vector<std::atomic<std::int64_t>> sent_at(count);
      std::vector<std::unique_ptr<UdpReceiver>> rx;
      for (int r = 0; r < receivers; ++r)
        rx.push_back(std::make_unique<UdpReceiver>("239.255.29.9", 29109));
      std::mutex lock;
      Publisher replay(9, [](std::span<const std::byte>) {}, 1 << 20);  // Serves recovery.
      for (std::size_t i = 0; i < count; ++i) {
        auto p = decode(packets[i]);
        for (auto& m : p->messages) replay.publish(m);
      }
      RecoveryServer server(0, [&](const RecoveryRequest& r) {
        std::lock_guard g(lock);
        return serve(replay, r);
      });
      std::atomic<bool> done{false};
      std::vector<Histogram> hist(receivers);
      std::vector<std::uint64_t> applied(receivers), retransmitted(receivers);
      std::vector<std::jthread> threads;
      for (int r = 0; r < receivers; ++r)
        threads.emplace_back([&, r] {
          TcpRecovery recovery(server.port());
          struct First : RecoverySource {
            RecoverySource* inner;
            bool joined = false;
            std::vector<Buffer> request(const RecoveryRequest& q) override {
              if (!joined && q.kind == RecoveryRequest::Kind::Snapshot) {
                joined = true;  // Start from sequence 1: the empty book.
                return {encode({kVersion, kSnapshot | kLastSnapshot, 0, 9, 0}, {})};
              }
              return inner->request(q);
            }
          } src;
          src.inner = &recovery;
          Subscriber sub(&src);
          Packet header;
          for (;;) {
            auto bytes = rx[r]->receive(done ? 0 : 50);
            if (bytes.empty()) {
              if (done) break;
              continue;
            }
            sub.on_packet(bytes);
            if (!decode(bytes, header)) continue;
            auto it = std::ranges::lower_bound(first, header.header.seq);
            if (it == first.end() || *it != header.header.seq) continue;
            const auto i = static_cast<std::size_t>(it - first.begin());
            if (i >= count) continue;
            const auto now = Clock::now().time_since_epoch().count();
            hist[r].add(static_cast<std::uint64_t>(now - sent_at[i].load()));
          }
          sub.poll();
          applied[r] = sub.health().packets;
          retransmitted[r] = sub.health().retransmitted;
        });
      UdpSender sender({{"239.255.29.9", 29109}});
      const auto start = Clock::now();
      for (std::size_t i = 0; i < count; ++i) {
        if (rate > 0) {
          const auto due =
              start + std::chrono::nanoseconds(static_cast<std::int64_t>(i * 1e9 / rate));
          while (Clock::now() < due) {
          }
        }
        sent_at[i] = Clock::now().time_since_epoch().count();
        sender.send(packets[i]);
      }
      const double elapsed = since(start);
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      done = true;
      threads.clear();
      for (int r = 0; r < receivers; ++r)
        std::printf("%10.0f %3d/%d %10.0f %10.0f %8.2f%% %8.1f %8.1f %8.1f %9.1f %9llu\n",
                    rate,
                    r + 1, receivers, count / elapsed, elapsed / count * 1e9,
                    100.0 * hist[r].count() / count, hist[r].percentile(50) / 1e3,
                    hist[r].percentile(99) / 1e3, hist[r].percentile(99.9) / 1e3,
                    hist[r].max() / 1e3, static_cast<unsigned long long>(retransmitted[r]));
    }
  }
  std::printf("(rate 0 = unpaced; rx = receiver i of n; deliver%% = packets received "
              "first-hand; recover = messages "
              "retransmitted over TCP afterwards)\n\n");
}

void recovery_time(const std::vector<Request>& requests, int reps) {
  std::printf("== 4. Recovery over TCP loopback, median of %d\n", reps);
  std::mutex lock;
  Publisher publisher(4, [](std::span<const std::byte>) {}, 1 << 17);
  MatchingEngine<Publisher> engine(publisher);
  for (const auto& r : requests) engine.process(r);
  publisher.flush();
  RecoveryServer server(0, [&](const RecoveryRequest& r) {
    std::lock_guard g(lock);
    return serve(publisher, r);
  });
  std::printf("%-28s %10s %12s %14s\n", "case", "messages", "median ms", "M messages/s");
  for (std::uint64_t missed : {100, 1'000, 10'000, 100'000}) {
    std::vector<double> times;
    for (int rep = 0; rep < reps; ++rep) {
      TcpRecovery tcp(server.port());
      // Synced at last_seq - missed, then a heartbeat reveals the gap.
      struct At : RecoverySource {
        RecoverySource* inner;
        std::uint64_t covered;
        std::vector<Buffer> request(const RecoveryRequest& q) override {
          if (q.kind == RecoveryRequest::Kind::Snapshot)
            return {encode({kVersion, kSnapshot | kLastSnapshot, 0, 4, covered}, {})};
          return inner->request(q);
        }
      } src;
      src.inner = &tcp;
      src.covered = publisher.last_seq() - missed;
      Subscriber sub(&src, {.max_retransmit = kMaxRetransmit});
      sub.poll();  // Join (book contents are irrelevant to the timing).
      const auto beat = encode({kVersion, 0, 0, 4, publisher.last_seq() + 1}, {});
      const auto t = Clock::now();
      sub.on_packet(beat);
      sub.poll();
      times.push_back(since(t));
      if (sub.stale()) std::printf("STILL STALE\n");
    }
    std::printf("retransmit %-17llu %10llu %12.3f %14.2f\n",
                static_cast<unsigned long long>(missed),
                static_cast<unsigned long long>(missed), median(times) * 1e3,
                missed / median(times) / 1e6);
  }
  for (std::size_t levels : {250, 2'000, 16'000}) {
    Publisher big(5, [](std::span<const std::byte>) {});
    for (std::size_t i = 0; i < levels; ++i) {
      const auto side = (i / 16) % 2 ? Side::Buy : Side::Sell;
      big.publish(LevelUpdate{static_cast<Symbol>(1 + i % 16), side,
                              static_cast<Price>(1 + i / 32), 10});
    }
    big.flush();
    RecoveryServer snap(0, [&](const RecoveryRequest& r) { return serve(big, r); });
    std::vector<double> times;
    for (int rep = 0; rep < reps; ++rep) {
      TcpRecovery tcp(snap.port());
      Subscriber sub(&tcp);
      const auto t = Clock::now();
      sub.poll();
      times.push_back(since(t));
      if (sub.book() != big.book()) std::printf("SNAPSHOT MISMATCH\n");
    }
    std::printf("snapshot %-19zu %10zu %12.3f %14.2f\n", levels, levels, median(times) * 1e3,
                levels / median(times) / 1e6);
  }
  std::printf("(the first request of each run includes the TCP connect)\n");
}
}  // namespace
}  // namespace ome::md

int main(int argc, char** argv) {
  const std::size_t n = argc > 1 ? std::stoul(argv[1]) : 200'000;
  const int reps = argc > 2 ? std::stoi(argv[2]) : 5;
  const auto requests = ome::md::workload(n);
  ome::md::publish_cost(requests, reps);
  ome::md::subscribe_cost(requests, reps);
  ome::md::udp_latency(requests);
  ome::md::recovery_time(requests, std::max(reps, 21));
}
