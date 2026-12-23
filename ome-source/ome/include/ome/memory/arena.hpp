#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <new>

namespace ome {

// Bounded bump arena over one buffer that is allocated up front.
//
// Allocation moves a cursor forward. Freeing an object returns nothing: the
// bytes stay used until reset(). That fits objects that die together, such as
// scratch data for one request. It does not fit orders, which die one by one
// in any order. Under churn, used() keeps rising even when the live count is
// flat. A bounded arena then fails visibly, where an unbounded one would just
// grow (see docs/experiments/P20-custom-allocators.md).
//
// try_allocate() returns nullptr when the buffer is full. The memory_resource
// interface throws std::bad_alloc instead, as PMR requires.
class BoundedArena final : public std::pmr::memory_resource {
 public:
  explicit BoundedArena(std::size_t bytes)
      : buffer_(std::make_unique<std::byte[]>(bytes)), capacity_(bytes) {}
  BoundedArena(const BoundedArena&) = delete;
  BoundedArena& operator=(const BoundedArena&) = delete;

  [[nodiscard]] void* try_allocate(std::size_t bytes, std::size_t align) noexcept {
    assert(align && (align & (align - 1)) == 0);
    const auto base = reinterpret_cast<std::uintptr_t>(buffer_.get());
    const auto start = (base + used_ + align - 1) & ~(static_cast<std::uintptr_t>(align) - 1);
    const auto offset = static_cast<std::size_t>(start - base);
    if (offset > capacity_ || bytes > capacity_ - offset) {
      ++failures_;
      return nullptr;
    }
    used_ = offset + bytes;
    high_water_ = std::max(high_water_, used_);
    ++allocations_;
    return buffer_.get() + offset;
  }

  // Record that an object died. Its bytes become dead space until reset().
  void release(std::size_t bytes) noexcept { dead_ += bytes; }

  // Forget every allocation. The caller must have destroyed all objects.
  void reset() noexcept {
    used_ = 0;
    dead_ = 0;
    ++resets_;
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }
  [[nodiscard]] std::size_t used() const noexcept { return used_; }
  // Bytes released by callers that the cursor has already passed.
  [[nodiscard]] std::size_t dead() const noexcept { return dead_; }
  [[nodiscard]] std::size_t high_water() const noexcept { return high_water_; }
  [[nodiscard]] std::size_t allocations() const noexcept { return allocations_; }
  [[nodiscard]] std::size_t failures() const noexcept { return failures_; }
  [[nodiscard]] std::size_t resets() const noexcept { return resets_; }

 private:
  void* do_allocate(std::size_t bytes, std::size_t align) override {
    if (auto* p = try_allocate(bytes, align)) return p;
    throw std::bad_alloc();
  }
  void do_deallocate(void*, std::size_t bytes, std::size_t) noexcept override { release(bytes); }
  [[nodiscard]] bool do_is_equal(const memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::unique_ptr<std::byte[]> buffer_;
  std::size_t capacity_;
  std::size_t used_{};
  std::size_t dead_{};
  std::size_t high_water_{};
  std::size_t allocations_{};
  std::size_t failures_{};
  std::size_t resets_{};
};

}  // namespace ome
