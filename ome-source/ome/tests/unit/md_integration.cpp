#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <thread>

#include "ome/core/matching_engine.hpp"
#include "ome/md/lossy.hpp"
#include "ome/md/net.hpp"

// The whole path over real sockets: a matching engine publishes into UDP
// multicast, three subscriber threads receive it through seeded fault
// injection, and recover over the TCP service. At each checkpoint every
// subscriber must reach the publisher's sequence and book digest.
namespace ome::md {
namespace {
using namespace std::chrono_literals;

bool multicast_works() {
  try {
    UdpReceiver probe("239.255.29.4", 29104);
    UdpSender sender({{"239.255.29.4", 29104}});
    const std::byte b{1};
    sender.send(std::span(&b, 1));
    return !probe.receive(1000).empty();
  } catch (const std::exception&) {
    return false;
  }
}

struct Remote {
  Faults faults;
  std::unique_ptr<UdpReceiver> receiver;
  std::unique_ptr<TcpRecovery> recovery;
  std::unique_ptr<Subscriber> subscriber;
  std::unique_ptr<LossyChannel> link;
  // Published by the subscriber thread for the checkpoint loop.
  std::atomic<std::uint64_t> expected{0}, digest{0};
  std::atomic<bool> stale{true};
  std::jthread thread;

  void start(const std::stop_token& stop_all) {
    thread = std::jthread([this, stop_all](const std::stop_token& stop) {
      while (!stop.stop_requested() && !stop_all.stop_requested()) {
        auto bytes = receiver->receive(5);
        if (!bytes.empty())
          link->send(bytes);
        else
          subscriber->poll();  // Idle: recover any gap a heartbeat revealed.
        expected = subscriber->expected();
        digest = subscriber->book().digest();
        stale = subscriber->stale();
      }
    });
  }
};

TEST(MdIntegration, SubscribersConvergeOverUdpWithFaults) {
  const bool multicast = multicast_works();
  if (!multicast) GTEST_LOG_(WARNING) << "multicast unavailable: using unicast fan-out";
  const std::vector<Faults> faults{
      {}, {.drop = 0.05, .duplicate = 0.05}, {.drop = 0.02, .reorder = 0.1, .max_delay = 12}};

  std::vector<std::unique_ptr<Remote>> remotes;
  std::vector<Endpoint> destinations;
  if (multicast) destinations.push_back({"239.255.29.3", 29103});
  for (std::size_t i = 0; i < faults.size(); ++i) {
    auto r = std::make_unique<Remote>();
    r->faults = faults[i];
    r->receiver = multicast ? std::make_unique<UdpReceiver>("239.255.29.3", 29103)
                            : std::make_unique<UdpReceiver>("127.0.0.1", 0);
    if (!multicast) destinations.push_back({"127.0.0.1", r->receiver->port()});
    remotes.push_back(std::move(r));
  }

  std::mutex lock;
  UdpSender sender(destinations);
  Publisher publisher(0x2929, [&](std::span<const std::byte> b) { sender.send(b); }, 1 << 14);
  MatchingEngine<Publisher> engine(publisher);
  RecoveryServer server(0, [&](const RecoveryRequest& r) {
    std::lock_guard guard(lock);
    return serve(publisher, r);
  });
  std::stop_source stop;
  for (std::size_t i = 0; i < remotes.size(); ++i) {
    auto& r = *remotes[i];
    r.recovery = std::make_unique<TcpRecovery>(server.port());
    r.subscriber = std::make_unique<Subscriber>(r.recovery.get());
    r.link = std::make_unique<LossyChannel>(
        r.faults, 290 + i,
        [sub = r.subscriber.get()](std::span<const std::byte> b) { sub->on_packet(b); });
    r.start(stop.get_token());
  }

  std::mt19937_64 random(29);
  OrderId id = 0;
  for (int checkpoint = 0; checkpoint < 8; ++checkpoint) {
    {
      std::lock_guard guard(lock);
      for (int i = 0; i < 2'000; ++i) {
        const Symbol symbol = 1 + random() % 4;
        const auto side = random() % 2 ? Side::Buy : Side::Sell;
        const Price offset = static_cast<Price>(random() % 20) - 3;
        const Price price = side == Side::Buy ? 1000 - offset : 1000 + offset;
        if (random() % 4 == 0 && id > 10)
          engine.process(CancelOrder{id - random() % 10, symbol, 1});
        else
          engine.process(NewOrder{++id, symbol, side, OrderType::Limit, TimeInForce::GTC,
                                  price, static_cast<Quantity>(1 + random() % 9), 1});
        publisher.flush();
      }
    }
    std::uint64_t target = 0, digest = 0;
    {
      std::lock_guard guard(lock);
      target = publisher.last_seq() + 1;
      digest = publisher.book().digest();
    }
    const auto deadline = std::chrono::steady_clock::now() + 20s;
    auto converged = [&] {
      for (auto& r : remotes)
        if (r->stale || r->expected != target || r->digest != digest) return false;
      return true;
    };
    while (!converged() && std::chrono::steady_clock::now() < deadline) {
      {
        std::lock_guard guard(lock);
        publisher.heartbeat();
      }
      std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(converged()) << "checkpoint " << checkpoint << " target " << target;
  }
  stop.request_stop();
  for (auto& r : remotes) r->thread.join();

  for (std::size_t i = 0; i < remotes.size(); ++i) {
    const auto& h = remotes[i]->subscriber->health();
    SCOPED_TRACE(i);
    EXPECT_EQ(remotes[i]->subscriber->book(), publisher.book());
    EXPECT_EQ(h.malformed + h.foreign + h.recovery_failures, 0u);
    std::cout << "subscriber " << i << ": packets " << h.packets << " gaps " << h.gaps
              << " duplicates " << h.duplicates << " reordered " << h.reordered
              << " retransmitted " << h.retransmitted << " snapshots " << h.snapshots << '\n';
  }
  EXPECT_GT(remotes[1]->subscriber->health().gaps, 0u);
  EXPECT_GT(remotes[1]->subscriber->health().duplicates, 0u);
  EXPECT_GT(remotes[2]->subscriber->health().reordered, 0u);
  EXPECT_GT(server.requests(), 0u);
  std::cout << (multicast ? "multicast" : "unicast") << ", " << publisher.stats().messages
            << " messages in " << publisher.stats().packets << " packets, " << sender.errors()
            << " send errors\n";
}
}  // namespace
}  // namespace ome::md
