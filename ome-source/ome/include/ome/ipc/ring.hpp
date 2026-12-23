#pragma once

#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <stdexcept>
#include <type_traits>

#include "ome/sched/wait.hpp"

namespace ome::ipc {

// Shared state of one single-producer, single-consumer ring of fixed-size
// records. It lives in shared memory and holds no pointers: the records start
// at `records_offset` bytes from this header, wherever each process maps it.
// Indices count records forever (64-bit) and are reduced modulo capacity.
struct alignas(64) RingHeader {
  std::uint64_t capacity;        // power of two
  std::uint64_t record_size;     // bytes per record
  std::uint64_t records_offset;  // from the start of this header
  alignas(64) std::atomic<std::uint64_t> write;
  EventCount readable;  // the consumer sleeps here while the ring is empty
  alignas(64) std::atomic<std::uint64_t> read;
  EventCount writable;  // the producer sleeps here while the ring is full
};
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::is_standard_layout_v<RingHeader>);

// Bytes needed for a header and `capacity` records of `record_size` bytes.
constexpr std::size_t ring_bytes(std::size_t capacity, std::size_t record_size) {
  return sizeof(RingHeader) + capacity * record_size;
}

// Constructs a ring header at `where` (which must be 64-byte aligned and
// followed by ring_bytes() of storage). `start` lets tests begin near the
// 64-bit wrap of the indices.
inline RingHeader* init_ring(std::byte* where, std::size_t capacity, std::size_t record_size,
                             std::uint64_t start = 0) {
  if (!std::has_single_bit(capacity)) throw std::invalid_argument("ring capacity: power of two");
  if (reinterpret_cast<std::uintptr_t>(where) % alignof(RingHeader))
    throw std::invalid_argument("ring header misaligned");
  auto* header = ::new (where) RingHeader{};
  header->capacity = capacity;
  header->record_size = record_size;
  header->records_offset = sizeof(RingHeader);
  header->write.store(start, std::memory_order_relaxed);
  header->read.store(start, std::memory_order_relaxed);
  return header;
}

// One process's view of a ring. Each side keeps a private copy of the
// opposite index so it touches the shared cache line only when it must.
// T must be trivially copyable: records are copied as bytes.
template <class T>
class Ring {
  static_assert(std::is_trivially_copyable_v<T>);

 public:
  Ring() = default;
  explicit Ring(RingHeader* header)
      : header_(header),
        records_(reinterpret_cast<std::byte*>(header) + header->records_offset),
        mask_(header->capacity - 1) {
    if (header->record_size != sizeof(T)) throw std::invalid_argument("ring record size");
    cached_read_ = header->read.load(std::memory_order_acquire);
    cached_write_ = header->write.load(std::memory_order_acquire);
  }

  bool try_push(const T& item) noexcept {
    const auto w = header_->write.load(std::memory_order_relaxed);
    if (w - cached_read_ > mask_) {
      cached_read_ = header_->read.load(std::memory_order_acquire);
      if (w - cached_read_ > mask_) return false;
    }
    std::memcpy(records_ + (w & mask_) * sizeof(T), &item, sizeof(T));
    header_->write.store(w + 1, std::memory_order_release);
    header_->readable.notify(true);
    return true;
  }

  bool try_pop(T& out) noexcept {
    const auto r = header_->read.load(std::memory_order_relaxed);
    if (r == cached_write_) {
      cached_write_ = header_->write.load(std::memory_order_acquire);
      if (r == cached_write_) return false;
    }
    std::memcpy(&out, records_ + (r & mask_) * sizeof(T), sizeof(T));
    header_->read.store(r + 1, std::memory_order_release);
    header_->writable.notify(true);
    return true;
  }

  // Blocking forms. `alive` is polled between waits (at most every `slice`)
  // and stops the wait when it returns false; the result says whether the
  // record moved.
  template <class Alive>
  bool push(const T& item, const WaitPolicy& policy, Alive&& alive,
            std::chrono::nanoseconds slice = std::chrono::milliseconds(50)) {
    bool done = false;
    wait_until(
        policy, header_->writable, [&] { return (done = try_push(item)) || !alive(); }, true,
        slice);
    return done;
  }
  template <class Alive>
  bool pop(T& out, const WaitPolicy& policy, Alive&& alive,
           std::chrono::nanoseconds slice = std::chrono::milliseconds(50)) {
    bool done = false;
    wait_until(
        policy, header_->readable, [&] { return (done = try_pop(out)) || !alive(); }, true,
        slice);
    return done;
  }

  [[nodiscard]] std::uint64_t capacity() const noexcept { return mask_ + 1; }
  [[nodiscard]] RingHeader* header() const noexcept { return header_; }

 private:
  RingHeader* header_ = nullptr;
  std::byte* records_ = nullptr;
  std::uint64_t mask_ = 0;
  std::uint64_t cached_read_ = 0;   // producer's copy
  std::uint64_t cached_write_ = 0;  // consumer's copy
};

}  // namespace ome::ipc
