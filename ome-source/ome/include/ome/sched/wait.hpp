#pragma once

#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "ome/concurrency/thread_utils.hpp"

namespace ome {

// How an idle consumer waits for its queue.
//   Spin      polls continuously with a pause instruction. Lowest wake-up
//             delay, burns a whole CPU while idle.
//   Adaptive  polls `spins` times, then sleeps `sleep` between polls. This is
//             the pipeline's original strategy (512 polls, 10 us).
//   Block     polls `spins` times, then sleeps on a futex until a producer
//             calls notify(). spins=0 blocks immediately.
enum class WaitKind : std::uint8_t { Spin, Adaptive, Block };

struct WaitPolicy {
  WaitKind kind = WaitKind::Adaptive;
  unsigned spins = 512;
  std::chrono::microseconds sleep{10};

  friend bool operator==(const WaitPolicy&, const WaitPolicy&) = default;
};

// "spin", "adaptive[:SPINS[:SLEEP_US]]" or "block[:SPINS]".
inline std::optional<WaitPolicy> parse_wait(std::string_view text) {
  const auto colon = text.find(':');
  const auto name = text.substr(0, colon);
  std::string_view rest = colon == std::string_view::npos ? "" : text.substr(colon + 1);
  if (colon != std::string_view::npos && rest.empty()) return std::nullopt;
  auto number = [&rest](unsigned& out) {
    if (rest.empty()) return true;
    const auto end = rest.find(':');
    const auto field = rest.substr(0, end);
    rest = end == std::string_view::npos ? "" : rest.substr(end + 1);
    unsigned value{};
    const auto [ptr, ec] = std::from_chars(field.data(), field.data() + field.size(), value);
    if (ec != std::errc{} || ptr != field.data() + field.size() || field.empty()) return false;
    out = value;
    return true;
  };
  WaitPolicy policy;
  if (name == "spin") {
    policy.kind = WaitKind::Spin;
    policy.spins = 0;
  } else if (name == "adaptive") {
    unsigned sleep_us = 10;
    if (!number(policy.spins) || !number(sleep_us)) return std::nullopt;
    policy.sleep = std::chrono::microseconds(sleep_us);
  } else if (name == "block") {
    policy.kind = WaitKind::Block;
    policy.spins = 0;
    if (!number(policy.spins)) return std::nullopt;
  } else {
    return std::nullopt;
  }
  if (!rest.empty()) return std::nullopt;
  return policy;
}

inline std::string to_string(const WaitPolicy& policy) {
  switch (policy.kind) {
    case WaitKind::Spin:
      return "spin";
    case WaitKind::Adaptive:
      return "adaptive:" + std::to_string(policy.spins) + ":" +
             std::to_string(policy.sleep.count());
    case WaitKind::Block:
      return "block:" + std::to_string(policy.spins);
  }
  return "?";
}

// A futex event count. A consumer announces itself with prepare(), checks its
// condition once more, then either cancel()s or wait()s. A producer makes the
// condition true and then calls notify(). Both sides use a read-modify-write
// on `waiters_`: whichever comes second in its modification order either sees
// the waiter (producer) or synchronizes with the producer's publication
// (consumer), so a wake-up cannot be lost. RMWs rather than fences keep the
// argument visible to ThreadSanitizer. Placed in shared memory with shared=true it works
// between processes: the futex word is addressed by its physical page.
class EventCount {
 public:
  std::uint32_t prepare() noexcept {
    waiters_.fetch_add(1, std::memory_order_seq_cst);
    return epoch_.load(std::memory_order_acquire);
  }
  void cancel() noexcept { waiters_.fetch_sub(1, std::memory_order_relaxed); }

  // Returns false if `timeout` elapsed first. Spurious futex returns re-check
  // the epoch, so a true result always follows a notify().
  bool wait(std::uint32_t key, bool shared = false,
            std::optional<std::chrono::nanoseconds> timeout = std::nullopt) noexcept {
    bool woken = true;
    timespec ts{};
    if (timeout) {
      ts.tv_sec = static_cast<time_t>(timeout->count() / 1'000'000'000);
      ts.tv_nsec = static_cast<long>(timeout->count() % 1'000'000'000);
    }
    while (epoch_.load(std::memory_order_acquire) == key) {
      const long rc = ::syscall(SYS_futex, word(), shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE, key,
                                timeout ? &ts : nullptr, nullptr, 0);
      if (rc != 0 && errno == ETIMEDOUT) {
        woken = epoch_.load(std::memory_order_acquire) != key;
        break;
      }
    }
    waiters_.fetch_sub(1, std::memory_order_relaxed);
    return woken;
  }

  void notify(bool shared = false) noexcept {
    if (waiters_.fetch_add(0, std::memory_order_seq_cst) == 0) return;
    epoch_.fetch_add(1, std::memory_order_release);
    ::syscall(SYS_futex, word(), shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE, INT_MAX, nullptr,
              nullptr, 0);
  }

 private:
  std::uint32_t* word() noexcept { return reinterpret_cast<std::uint32_t*>(&epoch_); }
  static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t));
  static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
  std::atomic<std::uint32_t> epoch_{0};
  std::atomic<std::uint32_t> waiters_{0};
};

// Polls `ready` until it returns true, idling between polls as the policy
// says. `ready` is the consumer's non-blocking take (e.g. a queue pop) and
// may also test a stop flag; whoever sets that flag must call notify() too.
// With a `slice`, a blocked consumer also wakes at least that often to poll
// `ready` again, for conditions nobody notifies (a peer process dying).
// Returns the number of times the consumer slept or blocked.
template <class Ready>
unsigned wait_until(const WaitPolicy& policy, EventCount& events, Ready&& ready,
                    bool shared = false,
                    std::optional<std::chrono::nanoseconds> slice = std::nullopt) {
  unsigned sleeps = 0;
  for (unsigned n = 0;; ++n) {
    if (ready()) return sleeps;
    if (policy.kind == WaitKind::Spin || n < policy.spins) {
      spin_pause();
      continue;
    }
    ++sleeps;
    if (policy.kind == WaitKind::Adaptive) {
      std::this_thread::sleep_for(policy.sleep);
      continue;
    }
    const auto key = events.prepare();
    if (ready()) {
      events.cancel();
      return sleeps;
    }
    events.wait(key, shared, slice);
  }
}

// One consumer's policy, event count and sleep counter. Producers call
// notify() after each push. It does nothing unless the policy blocks; then it
// costs one locked instruction, plus a futex wake if the consumer sleeps.
class Waiter {
 public:
  explicit Waiter(WaitPolicy policy = {}) : policy_(policy) {}
  Waiter(const Waiter&) = delete;
  Waiter& operator=(const Waiter&) = delete;

  template <class Ready>
  void wait(Ready&& ready) {
    if (const auto n = wait_until(policy_, events_, ready))
      sleeps_.fetch_add(n, std::memory_order_relaxed);
  }
  void notify() noexcept {
    if (policy_.kind == WaitKind::Block) events_.notify();
  }
  [[nodiscard]] const WaitPolicy& policy() const noexcept { return policy_; }
  [[nodiscard]] std::uint64_t sleeps() const noexcept {
    return sleeps_.load(std::memory_order_relaxed);
  }

 private:
  WaitPolicy policy_;
  EventCount events_;
  std::atomic<std::uint64_t> sleeps_{0};
};

}  // namespace ome
