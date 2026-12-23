// P28 scheduling lab: how a consumer's wait policy trades idle CPU for
// wake-up delay, tail latency and throughput.
//
//   ome_sched_lab handoff POLICY
//   ome_sched_lab pipeline POLICY [shards] [seconds] [STAGE_POLICY]
//
// handoff:  one producer, one consumer, one SPSC queue. Each item carries its
//           push time, so the consumer measures wake-up delay directly.
// pipeline: the server's Pipeline (gateway thread = this thread, N matching
//           workers, journal writer, publisher), journal on /dev/shm.
//
// Each scenario prints one line of key=value pairs. Run under taskset to
// choose dedicated cores or fewer CPUs than threads.
#include <sys/resource.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

#include "bench/flow.hpp"
#include "bench/histogram.hpp"
#include "ome/concurrency/spsc_queue.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/sched/wait.hpp"
#include "src/net/pipeline.hpp"

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

std::uint64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
      .count();
}

rusage usage_now() {
  rusage usage{};
  ::getrusage(RUSAGE_SELF, &usage);
  return usage;
}

// Process CPU time (user + system) in seconds.
double cpu_seconds(const rusage& usage) {
  auto sec = [](const timeval& t) { return t.tv_sec + t.tv_usec / 1e6; };
  return sec(usage.ru_utime) + sec(usage.ru_stime);
}

// CPU cores used over a window (CPU seconds per wall second), and voluntary
// and involuntary context switches per second.
class CpuMeter {
 public:
  CpuMeter() : start_(usage_now()), wall_(Clock::now()) {}
  [[nodiscard]] std::string summary() const {
    const auto end = usage_now();
    const double wall = std::chrono::duration<double>(Clock::now() - wall_).count();
    return "cores=" + std::to_string((cpu_seconds(end) - cpu_seconds(start_)) / wall) +
           " vcsw_per_s=" +
           std::to_string(static_cast<long>((end.ru_nvcsw - start_.ru_nvcsw) / wall)) +
           " ivcsw_per_s=" +
           std::to_string(static_cast<long>((end.ru_nivcsw - start_.ru_nivcsw) / wall));
  }

 private:
  rusage start_;
  Clock::time_point wall_;
};

void report(const std::string& scenario, const std::string& policy, const ome::Histogram& h,
            const std::string& extra) {
  std::cout << "scenario=" << scenario << " policy=" << policy << " n=" << h.count()
            << " p50_ns=" << h.percentile(50) << " p99_ns=" << h.percentile(99)
            << " p999_ns=" << h.percentile(99.9) << " max_ns=" << h.max() << ' ' << extra
            << '\n'
            << std::flush;
}

// ---------------------------------------------------------------- handoff
int handoff(const ome::WaitPolicy& policy) {
  const auto name = ome::to_string(policy);
  ome::SpscQueue<std::uint64_t> queue(1024);
  ome::Waiter waiter(policy);
  ome::Histogram delay;
  std::atomic<std::uint64_t> received{0};
  std::atomic<bool> record{false};
  constexpr std::uint64_t kStop = ~0ULL;
  std::jthread consumer([&] {
    ome::pin_thread(1);
    for (;;) {
      std::uint64_t stamp = 0;
      waiter.wait([&] { return queue.pop(stamp); });
      if (stamp == kStop) return;
      // The consumer owns the histogram; the producer reads it only after
      // seeing `received` advance, so the reads are ordered.
      if (record.load(std::memory_order_relaxed)) delay.add(now_ns() - stamp);
      received.fetch_add(1, std::memory_order_release);
    }
  });
  ome::pin_thread(0);
  std::uint64_t sent = 0;
  auto push = [&](std::uint64_t value) {
    while (!queue.push(value)) ome::spin_pause();
    waiter.notify();
  };
  auto drain = [&] {
    while (received.load(std::memory_order_acquire) != sent) ome::spin_pause();
  };
  auto reset = [&] {
    drain();
    delay = ome::Histogram{};
    record.store(true, std::memory_order_relaxed);
  };

  // Idle: nothing to do for one second.
  push(now_ns());
  ++sent;
  drain();
  std::this_thread::sleep_for(100ms);
  {
    CpuMeter meter;
    std::this_thread::sleep_for(1s);
    std::cout << "scenario=idle policy=" << name << ' ' << meter.summary() << '\n';
  }

  // Quiet periods: one item after each gap; delay is pure wake-up time.
  for (auto gap : {10us, 100us, 1000us, 10000us}) {
    reset();
    const auto sleeps = waiter.sleeps();
    const auto count = std::min<std::uint64_t>(2000, 1s / gap);
    for (std::uint64_t i = 0; i < count; ++i) {
      std::this_thread::sleep_for(gap);
      push(now_ns());
      ++sent;
      drain();
    }
    drain();
    report("quiet_" + std::to_string(gap.count()) + "us", name, delay,
           "sleeps=" + std::to_string(waiter.sleeps() - sleeps));
  }

  // Bursts: 1000 items back to back, then 1 ms of silence.
  reset();
  for (int burst = 0; burst < 50; ++burst) {
    for (int i = 0; i < 1000; ++i) {
      push(now_ns());
      ++sent;
    }
    drain();
    std::this_thread::sleep_for(1ms);
  }
  report("burst", name, delay, "");

  // Sustained: as fast as the queue allows for one second.
  reset();
  {
    CpuMeter meter;
    const auto start = Clock::now();
    const auto end = start + 1s;
    while (Clock::now() < end)
      for (int i = 0; i < 256; ++i) {
        push(now_ns());
        ++sent;
      }
    drain();
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    report("sustained", name, delay,
           "items_per_s=" + std::to_string(static_cast<std::uint64_t>(delay.count() / seconds)) +
               ' ' + meter.summary());
  }
  push(kStop);
  return 0;
}

// --------------------------------------------------------------- pipeline
struct ScratchDir {
  std::filesystem::path path =
      std::filesystem::path("/dev/shm") / ("ome-laneC-sched-" + std::to_string(::getpid()));
  ScratchDir() {
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path);
  }
  ~ScratchDir() { std::filesystem::remove_all(path); }
};

int pipeline(const ome::WaitPolicy& policy, unsigned shards, double seconds,
             const ome::WaitPolicy& stages) {
  const auto name = ome::to_string(policy) + "/" + ome::to_string(stages);
  ScratchDir dir;
  ome::net::Pipeline pipe(shards, dir.path / "orders", {}, policy, stages);
  ome::bench::Flow flow(42, ome::kMaxSymbol);
  std::array<ome::net::Job, ome::net::kBatch> jobs;
  std::uint64_t seq = 0;
  auto run = [&](std::size_t size) {
    for (std::size_t i = 0; i < size; ++i) jobs[i].reset(++seq, flow.next());
    const auto start = now_ns();
    pipe.execute(std::span(jobs).first(size), 1);
    return now_ns() - start;
  };
  const auto window = std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(seconds));
  // Warm up; bounded in time because spinning on too few CPUs is very slow.
  for (auto end = Clock::now() + 500ms; Clock::now() < end;) run(ome::net::kBatch);

  {
    std::this_thread::sleep_for(100ms);
    CpuMeter meter;
    std::this_thread::sleep_for(1s);
    std::cout << "scenario=idle policy=" << name << " shards=" << shards << ' '
              << meter.summary() << '\n';
  }

  // Hot single requests back to back: the latency floor with awake workers.
  ome::Histogram hot;
  for (auto end = Clock::now() + window / 2; Clock::now() < end;) hot.add(run(1));
  report("single_hot", name, hot, "shards=" + std::to_string(shards));

  // Quiet: one request per millisecond, so workers have gone idle each time.
  ome::Histogram quiet;
  {
    CpuMeter meter;
    for (auto end = Clock::now() + window; Clock::now() < end && quiet.count() < 2000;) {
      std::this_thread::sleep_for(1ms);
      quiet.add(run(1));
    }
    report("quiet_1ms", name, quiet,
           "shards=" + std::to_string(shards) + ' ' + meter.summary() + " wake_est_ns=" +
               std::to_string(static_cast<std::int64_t>(quiet.percentile(50)) -
                              static_cast<std::int64_t>(hot.percentile(50))));
  }

  // Bursts: 20 full batches back to back, then 2 ms idle.
  ome::Histogram burst;
  {
    std::uint64_t requests = 0, busy_ns = 0;
    for (auto end = Clock::now() + window; Clock::now() < end;) {
      for (int i = 0; i < 20; ++i) {
        const auto ns = run(ome::net::kBatch);
        burst.add(ns);
        busy_ns += ns;
        requests += ome::net::kBatch;
      }
      std::this_thread::sleep_for(2ms);
    }
    report("burst", name, burst,
           "shards=" + std::to_string(shards) + " in_burst_req_per_s=" +
               std::to_string(static_cast<std::uint64_t>(requests * 1e9 / busy_ns)));
  }

  // Sustained: full batches back to back.
  ome::Histogram sustained;
  {
    CpuMeter meter;
    std::uint64_t requests = 0;
    const auto start = Clock::now();
    for (auto end = start + window; Clock::now() < end;) {
      sustained.add(run(ome::net::kBatch));
      requests += ome::net::kBatch;
    }
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    report("sustained", name, sustained,
           "shards=" + std::to_string(shards) + " req_per_s=" +
               std::to_string(static_cast<std::uint64_t>(requests / elapsed)) + ' ' +
               meter.summary());
  }
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  const std::string mode = argc > 1 ? argv[1] : "";
  const auto policy = argc > 2 ? ome::parse_wait(argv[2]) : std::nullopt;
  if ((mode != "handoff" && mode != "pipeline") || !policy || argc > 6)
    throw std::invalid_argument(
        "usage: ome_sched_lab handoff POLICY | pipeline POLICY [shards] [seconds] [STAGES]");
  if (mode == "handoff") return handoff(*policy);
  const unsigned shards = argc > 3 ? std::stoul(argv[3]) : 4;
  const double seconds = argc > 4 ? std::stod(argv[4]) : 2.0;
  const auto stages = argc > 5 ? ome::parse_wait(argv[5]) : ome::net::kBlockingStages;
  if (!stages) throw std::invalid_argument("bad stage policy");
  return pipeline(*policy, shards, seconds, *stages);
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
