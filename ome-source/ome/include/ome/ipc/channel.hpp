#pragma once

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <thread>

#include "ome/ipc/region.hpp"
#include "ome/ipc/ring.hpp"
#include "ome/protocol/codec.hpp"

namespace ome::ipc {

// One fixed 128-byte record. `frame` holds exactly the 64 bytes a TCP client
// would send or receive; the envelope adds which gateway session it belongs
// to. Open and Close carry no frame.
enum class Kind : std::uint32_t { Open = 1, Data = 2, Close = 3 };
struct alignas(64) Envelope {
  std::uint64_t session{};
  Kind kind{};
  std::uint32_t reserved{};
  std::byte pad[48]{};
  Bytes frame{};
};
static_assert(sizeof(Envelope) == 128);
static_assert(std::is_trivially_copyable_v<Envelope>);

inline constexpr std::uint64_t kMagic = 0x314e4d48534d4f00ULL;  // "\0OMSHMN1"
inline constexpr std::uint32_t kVersion = 1;

// Start of the region. One matcher (the server) creates and owns it; one
// gateway process (the client) attaches at a time. The rings start at the
// recorded offsets, so the layout is self-describing.
//
// Attach: the client claims `client_pid`, bumps `attach_request` and rings the
// request ring's doorbell. The server drops every session of the previous
// client, resets both rings, then publishes `attach_ack`. Only then does the
// client touch the rings, so a reset never races with a live peer.
struct alignas(64) Control {
  std::uint64_t magic;
  std::uint32_t version;
  std::uint32_t record_size;
  std::uint64_t capacity;
  std::uint64_t requests_offset;
  std::uint64_t responses_offset;
  std::atomic<std::int32_t> server_pid;
  std::atomic<std::int32_t> client_pid;
  std::atomic<std::uint64_t> attach_request;
  std::atomic<std::uint64_t> attach_ack;
  EventCount attached;
  std::atomic<std::uint32_t> ready;  // set last by the server
};

constexpr std::size_t round_up(std::size_t n) { return (n + 63) / 64 * 64; }
constexpr std::size_t region_bytes(std::size_t capacity) {
  return round_up(sizeof(Control)) + 2 * ring_bytes(capacity, sizeof(Envelope));
}

// kill(pid, 0) succeeds for a live process (and for an unreaped zombie; a
// parent that kills a peer must also reap it). EPERM means it exists.
inline bool process_alive(std::int32_t pid) {
  return pid > 0 && (::kill(pid, 0) == 0 || errno == EPERM);
}

class ServerChannel {
 public:
  ServerChannel(const std::string& name, std::size_t capacity, std::uint64_t start_index = 0)
      : region_(Region::create(name, region_bytes(capacity))), start_(start_index) {
    auto* base = region_.base();
    control_ = ::new (base) Control{};
    control_->magic = kMagic;
    control_->version = kVersion;
    control_->record_size = sizeof(Envelope);
    control_->capacity = capacity;
    control_->requests_offset = round_up(sizeof(Control));
    control_->responses_offset =
        control_->requests_offset + ring_bytes(capacity, sizeof(Envelope));
    reset_rings();
    control_->server_pid.store(::getpid(), std::memory_order_relaxed);
    control_->ready.store(1, std::memory_order_release);
  }

  Ring<Envelope>& requests() noexcept { return requests_; }
  Ring<Envelope>& responses() noexcept { return responses_; }

  [[nodiscard]] bool attach_pending() const noexcept {
    return control_->attach_request.load(std::memory_order_acquire) !=
           control_->attach_ack.load(std::memory_order_relaxed);
  }
  // Call with no session traffic in flight: resets the rings for the new
  // client and lets it start.
  void accept_attach() {
    const auto request = control_->attach_request.load(std::memory_order_acquire);
    reset_rings();
    control_->attach_ack.store(request, std::memory_order_release);
    control_->attached.notify(true);
  }
  // False once the attached client process has gone without detaching.
  [[nodiscard]] bool client_alive() const {
    const auto pid = control_->client_pid.load(std::memory_order_acquire);
    return pid == 0 || process_alive(pid);
  }
  [[nodiscard]] bool client_attached() const {
    return control_->client_pid.load(std::memory_order_acquire) != 0;
  }
  // Forget a dead client so the next one can claim the channel.
  void drop_client() {
    auto pid = control_->client_pid.load(std::memory_order_acquire);
    if (pid != 0 && !process_alive(pid))
      control_->client_pid.compare_exchange_strong(pid, 0, std::memory_order_acq_rel);
  }
  [[nodiscard]] const std::string& name() const noexcept { return region_.name(); }

 private:
  void reset_rings() {
    auto* base = region_.base();
    const auto capacity = control_->capacity;
    requests_ = Ring<Envelope>(
        init_ring(base + control_->requests_offset, capacity, sizeof(Envelope), start_));
    responses_ = Ring<Envelope>(
        init_ring(base + control_->responses_offset, capacity, sizeof(Envelope), start_));
  }
  Region region_;
  std::uint64_t start_;
  Control* control_ = nullptr;
  Ring<Envelope> requests_, responses_;
};

class ClientChannel {
 public:
  // Waits up to `timeout` for a server to create the region and accept us.
  // Throws if the server is missing, dies, or another live client holds it.
  explicit ClientChannel(const std::string& name,
                         std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + timeout;
    for (;;) {
      try {
        region_ = Region::open(name);
        if (region_.size() >= sizeof(Control)) {
          control_ = reinterpret_cast<Control*>(region_.base());
          if (control_->ready.load(std::memory_order_acquire) == 1) break;
        }
      } catch (const std::system_error&) {
      } catch (const std::runtime_error&) {
      }
      if (Clock::now() > deadline) throw std::runtime_error("no shared-memory server: " + name);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (control_->magic != kMagic || control_->version != kVersion ||
        control_->record_size != sizeof(Envelope) ||
        region_.size() < region_bytes(control_->capacity))
      throw std::runtime_error("incompatible shared-memory layout: " + name);
    server_pid_ = control_->server_pid.load(std::memory_order_acquire);

    const std::int32_t self = ::getpid();
    for (auto holder = control_->client_pid.load(std::memory_order_acquire);;) {
      if (holder != 0 && holder != self && process_alive(holder))
        throw std::runtime_error("shared-memory channel busy: " + name);
      if (control_->client_pid.compare_exchange_weak(holder, self, std::memory_order_acq_rel))
        break;
    }
    const auto request = control_->attach_request.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto* requests_header =
        reinterpret_cast<RingHeader*>(region_.base() + control_->requests_offset);
    requests_header->readable.notify(true);
    while (control_->attach_ack.load(std::memory_order_acquire) != request) {
      const auto key = control_->attached.prepare();
      if (control_->attach_ack.load(std::memory_order_acquire) == request) {
        control_->attached.cancel();
        break;
      }
      control_->attached.wait(key, true, std::chrono::milliseconds(20));
      if (!server_alive() || Clock::now() > deadline) {
        release();
        throw std::runtime_error("shared-memory server did not accept: " + name);
      }
      requests_header->readable.notify(true);
    }
    requests_ = Ring<Envelope>(requests_header);
    responses_ = Ring<Envelope>(
        reinterpret_cast<RingHeader*>(region_.base() + control_->responses_offset));
  }
  ClientChannel(const ClientChannel&) = delete;
  ClientChannel& operator=(const ClientChannel&) = delete;
  ~ClientChannel() { release(); }

  Ring<Envelope>& requests() noexcept { return requests_; }
  Ring<Envelope>& responses() noexcept { return responses_; }
  [[nodiscard]] bool server_alive() const { return process_alive(server_pid_); }

 private:
  void release() noexcept {
    if (!control_) return;
    std::int32_t self = ::getpid();
    control_->client_pid.compare_exchange_strong(self, 0, std::memory_order_acq_rel);
    control_ = nullptr;
  }
  Region region_;
  Control* control_ = nullptr;
  std::int32_t server_pid_ = 0;
  Ring<Envelope> requests_, responses_;
};

}  // namespace ome::ipc
