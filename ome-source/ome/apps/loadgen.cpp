#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <thread>

#include "bench/histogram.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/net/client.hpp"

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

int main(int argc, char** argv) try {
  auto rate = argc > 2 ? std::stoi(argv[2]) : 10000;
  auto port = argc > 3 ? std::stoi(argv[3]) : 9000;
  if (argc < 2 || argc > 4 || rate < 1 || rate > 1000000000 || port < 1 || port > 65535)
    throw std::invalid_argument("usage: ome_loadgen STREAM [rate] [port]");
  std::ifstream input(argv[1], std::ios::binary);
  if (!input) throw std::runtime_error("cannot open stream");
  std::vector<ome::Request> requests;
  ome::Bytes bytes{};
  while (input.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) {
    auto frame = ome::decode(bytes);
    auto request = frame ? ome::request_of(*frame) : std::nullopt;
    if (!request) throw std::invalid_argument("invalid order stream");
    requests.push_back(*request);
  }
  if (!input.eof() || input.gcount() != 0 || requests.empty())
    throw std::invalid_argument("empty or incomplete stream");
  ome::Client client(port);
  ome::Histogram rtt;
  std::array<Clock::time_point, 256> starts{};
  std::atomic<std::size_t> sent{}, received{};
  std::exception_ptr send_error;
  auto start = Clock::now();
  std::jthread writer([&](const std::stop_token& stop) {
    try {
      for (std::size_t i = 0; i < requests.size(); ++i) {
        const auto deadline = start + std::chrono::seconds(i / rate) +
                              std::chrono::nanoseconds(1000000000LL * (i % rate) / rate);
        if (deadline > Clock::now() + 25us) std::this_thread::sleep_until(deadline - 15us);
        while (i - received.load(std::memory_order_acquire) >= starts.size() ||
               Clock::now() < deadline) {
          if (stop.stop_requested()) return;
          ome::spin_pause();
        }
        starts[i % starts.size()] = Clock::now();
        (void)client.submit(requests[i]);
        sent.store(i + 1, std::memory_order_release);
      }
    } catch (...) {
      send_error = std::current_exception();
      client.shutdown();
    }
  });
  std::size_t rejected = 0;
  try {
    for (std::size_t i = 0; i < requests.size(); ++i) {
      auto events = client.receive(i + 2);
      auto end = Clock::now();
      while (sent.load(std::memory_order_acquire) <= i) ome::spin_pause();
      rtt.add(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - starts[i % starts.size()])
              .count());
      received.store(i + 1, std::memory_order_release);
      if (!events.empty() && std::holds_alternative<ome::Rejected>(events.front())) ++rejected;
    }
  } catch (...) {
    writer.request_stop();
    client.shutdown();
    writer.join();
    if (send_error) std::rethrow_exception(send_error);
    throw;
  }
  writer.join();
  double seconds = std::chrono::duration<double>(Clock::now() - start).count();
  std::cout << "requests=" << requests.size() << " rejected=" << rejected
            << " target/s=" << rate << " actual/s=" << requests.size() / seconds
            << " rtt_ns p50=" << rtt.percentile(50) << " p99=" << rtt.percentile(99) << '\n';
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
