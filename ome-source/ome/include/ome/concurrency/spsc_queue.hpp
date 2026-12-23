#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <utility>

namespace ome {

// Where the producer and consumer cursors live relative to each other. The
// algorithm is identical for every layout; only the alignment of each cursor
// (its index plus its cached copy of the other side's index) changes. See P22.
namespace spsc_layout {
// Both cursors, the mask and the slot pointer share one 64-byte line.
struct Packed {
  static constexpr std::size_t align = alignof(std::size_t);
};
// Each cursor owns a 64-byte line (the default).
struct Line64 {
  static constexpr std::size_t align = 64;
};
// Each cursor owns a 128-byte pair of lines, out of reach of an adjacent-line
// prefetcher.
struct Line128 {
  static constexpr std::size_t align = 128;
};
}  // namespace spsc_layout

// Exactly one producer, exactly one consumer. Join both before destruction.
// A release of write_ publishes the constructed element. A release of read_
// publishes destruction, permitting that slot to be reused on the next lap.
template <typename T, typename Layout = spsc_layout::Line64>
class SpscQueue {
  union Slot {
    T value;
    Slot() noexcept {}
    ~Slot() {}
  };
  // A literal rather than hardware_destructive_interference_size keeps the
  // layout stable across translation units compiled with different CPU flags.
  struct alignas(Layout::align) Cursor {
    std::atomic<std::size_t> index{0};
    std::size_t cached_opposite{};
  };

 public:
  explicit SpscQueue(std::size_t capacity) : mask_(capacity - 1) {
    if (!std::has_single_bit(capacity)) {
      throw std::invalid_argument("SPSC capacity must be a power of two");
    }
    slots_ = std::make_unique<Slot[]>(capacity);
  }
  SpscQueue(const SpscQueue&) = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;
  ~SpscQueue() {
    const auto stop = write_.index.load(std::memory_order_relaxed);
    for (auto i = read_.index.load(std::memory_order_relaxed); i != stop; ++i) {
      std::destroy_at(&slots_[i & mask_].value);
    }
  }

  bool push(const T& item) { return emplace(item); }
  bool push(T&& item) { return emplace(std::move(item)); }

  template <typename... Args>
  bool emplace(Args&&... args) {
    auto i = write_.index.load(std::memory_order_relaxed);
    if (i - write_.cached_opposite > mask_) {
      write_.cached_opposite = read_.index.load(std::memory_order_acquire);
      if (i - write_.cached_opposite > mask_) return false;
    }
    std::construct_at(&slots_[i & mask_].value, std::forward<Args>(args)...);
    write_.index.store(i + 1, std::memory_order_release);
    return true;
  }

  bool pop(T& out) {
    auto i = read_.index.load(std::memory_order_relaxed);
    if (i == read_.cached_opposite) {
      read_.cached_opposite = write_.index.load(std::memory_order_acquire);
      if (i == read_.cached_opposite) return false;
    }
    T* item = &slots_[i & mask_].value;
    out = std::move(*item);
    std::destroy_at(item);
    read_.index.store(i + 1, std::memory_order_release);
    return true;
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return mask_ + 1; }

 private:
  std::size_t mask_;
  std::unique_ptr<Slot[]> slots_;
  Cursor write_;
  Cursor read_;
};

}  // namespace ome
