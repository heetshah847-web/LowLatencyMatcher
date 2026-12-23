#pragma once

#include <algorithm>
#include <cstddef>
#include <memory>
#include <memory_resource>
#include <new>
#include <utility>

#include "ome/memory/arena.hpp"
#include "ome/memory/counting_resource.hpp"
#include "ome/memory/object_pool.hpp"

// P20 allocator lab: one interface over five ways to obtain order objects.
//
//   T* create(args...)   constructs a T, or returns nullptr when exhausted
//   void destroy(T*)     destroys a live T from this store
//   stats()              objects created, live, peak live and failed creates
//   reserved_bytes()     bytes this store currently holds for objects
//
// Capacity is in objects. Bounded stores reserve capacity * sizeof(T) bytes
// up front; unbounded ones ignore it and grow on demand. None of them is
// thread-safe. The engine itself keeps using ObjectPool directly.
namespace ome::alloc {

struct StoreStats {
  std::size_t creates{};
  std::size_t destroys{};
  std::size_t failures{};
  std::size_t live{};
  std::size_t peak_live{};
};

namespace detail {
class Counters {
 public:
  void created() noexcept {
    ++stats_.creates;
    stats_.peak_live = std::max(stats_.peak_live, ++stats_.live);
  }
  void destroyed() noexcept {
    ++stats_.destroys;
    --stats_.live;
  }
  void failed() noexcept { ++stats_.failures; }
  [[nodiscard]] const StoreStats& stats() const noexcept { return stats_; }

 private:
  StoreStats stats_;
};
}  // namespace detail

// Global operator new and delete for every object. Unbounded.
template <class T>
class NewDeleteStore {
 public:
  static constexpr const char* kName = "new/delete";
  static constexpr bool kBounded = false;
  explicit NewDeleteStore(std::size_t /*capacity*/) {}

  template <class... Args>
  [[nodiscard]] T* create(Args&&... args) {
    T* p = new (std::nothrow) T(std::forward<Args>(args)...);
    if (!p) {
      counters_.failed();
      return nullptr;
    }
    counters_.created();
    return p;
  }
  void destroy(T* p) noexcept {
    delete p;
    counters_.destroyed();
  }
  [[nodiscard]] const StoreStats& stats() const noexcept { return counters_.stats(); }
  // Requested bytes only; malloc adds its own header and rounding.
  [[nodiscard]] std::size_t reserved_bytes() const noexcept {
    return counters_.stats().live * sizeof(T);
  }

 private:
  detail::Counters counters_;
};

// The engine's fixed free-list pool: one allocation up front, LIFO reuse.
template <class T>
class PoolStore {
 public:
  static constexpr const char* kName = "object pool";
  static constexpr bool kBounded = true;
  explicit PoolStore(std::size_t capacity) : pool_(capacity) {}

  template <class... Args>
  [[nodiscard]] T* create(Args&&... args) {
    T* p = pool_.acquire(std::forward<Args>(args)...);
    if (!p) {
      counters_.failed();
      return nullptr;
    }
    counters_.created();
    return p;
  }
  void destroy(T* p) noexcept {
    pool_.release(p);
    counters_.destroyed();
  }
  [[nodiscard]] const StoreStats& stats() const noexcept { return counters_.stats(); }
  [[nodiscard]] std::size_t reserved_bytes() const noexcept {
    return pool_.capacity() * std::max(sizeof(T), sizeof(void*));
  }

 private:
  ObjectPool<T> pool_;
  detail::Counters counters_;
};

// Bump arena with the same byte budget as the pool. destroy() runs the
// destructor but cannot reclaim the bytes, so churn exhausts it.
template <class T>
class ArenaStore {
 public:
  static constexpr const char* kName = "bounded arena";
  static constexpr bool kBounded = true;
  explicit ArenaStore(std::size_t capacity) : arena_(capacity * sizeof(T)) {}

  template <class... Args>
  [[nodiscard]] T* create(Args&&... args) {
    void* raw = arena_.try_allocate(sizeof(T), alignof(T));
    if (!raw) {
      counters_.failed();
      return nullptr;
    }
    T* p = std::construct_at(static_cast<T*>(raw), std::forward<Args>(args)...);
    counters_.created();
    return p;
  }
  void destroy(T* p) noexcept {
    std::destroy_at(p);
    arena_.release(sizeof(T));
    counters_.destroyed();
  }
  // Valid only when no object is live.
  void reset() noexcept { arena_.reset(); }
  [[nodiscard]] const StoreStats& stats() const noexcept { return counters_.stats(); }
  [[nodiscard]] std::size_t reserved_bytes() const noexcept { return arena_.capacity(); }
  [[nodiscard]] const BoundedArena& arena() const noexcept { return arena_; }

 private:
  BoundedArena arena_;
  detail::Counters counters_;
};

// std::pmr::unsynchronized_pool_resource over counted global new. Unbounded:
// it requests geometrically larger chunks as the live count rises and reuses
// freed blocks from per-size free lists.
template <class T>
class PmrPoolStore {
 public:
  static constexpr const char* kName = "pmr pool";
  static constexpr bool kBounded = false;
  explicit PmrPoolStore(std::size_t /*capacity*/) : pool_(options(), &upstream_) {}

  template <class... Args>
  [[nodiscard]] T* create(Args&&... args) {
    T* p;
    try {
      p = alloc().template new_object<T>(std::forward<Args>(args)...);
    } catch (const std::bad_alloc&) {
      counters_.failed();
      return nullptr;
    }
    counters_.created();
    return p;
  }
  void destroy(T* p) noexcept {
    alloc().delete_object(p);
    counters_.destroyed();
  }
  [[nodiscard]] const StoreStats& stats() const noexcept { return counters_.stats(); }
  [[nodiscard]] std::size_t reserved_bytes() const noexcept { return upstream_.bytes_live(); }
  [[nodiscard]] const CountingResource& upstream() const noexcept { return upstream_; }

 private:
  static std::pmr::pool_options options() noexcept {
    std::pmr::pool_options o;
    o.largest_required_pool_block = sizeof(T);
    return o;
  }
  std::pmr::polymorphic_allocator<T> alloc() noexcept { return {&pool_}; }

  CountingResource upstream_;
  std::pmr::unsynchronized_pool_resource pool_;
  detail::Counters counters_;
};

// std::pmr::monotonic_buffer_resource over a fixed buffer with the null
// resource upstream: the standard library's own bounded arena.
template <class T>
class PmrMonotonicStore {
 public:
  static constexpr const char* kName = "pmr monotonic";
  static constexpr bool kBounded = true;
  explicit PmrMonotonicStore(std::size_t capacity)
      : bytes_(capacity * sizeof(T)),
        buffer_(std::make_unique<std::byte[]>(bytes_)),
        arena_(buffer_.get(), bytes_, std::pmr::null_memory_resource()) {}

  template <class... Args>
  [[nodiscard]] T* create(Args&&... args) {
    T* p;
    try {
      p = alloc().template new_object<T>(std::forward<Args>(args)...);
    } catch (const std::bad_alloc&) {
      counters_.failed();
      return nullptr;
    }
    counters_.created();
    return p;
  }
  void destroy(T* p) noexcept {
    alloc().delete_object(p);
    counters_.destroyed();
  }
  // Valid only when no object is live.
  void reset() noexcept { arena_.release(); }
  [[nodiscard]] const StoreStats& stats() const noexcept { return counters_.stats(); }
  [[nodiscard]] std::size_t reserved_bytes() const noexcept { return bytes_; }

 private:
  std::pmr::polymorphic_allocator<T> alloc() noexcept { return {&arena_}; }

  std::size_t bytes_;
  std::unique_ptr<std::byte[]> buffer_;
  std::pmr::monotonic_buffer_resource arena_;
  detail::Counters counters_;
};

// PMR composition: a pool resource that draws its chunks from a monotonic
// resource over a fixed buffer. Freed blocks are reused, and the total is
// bounded, but the pool's geometric chunk growth and bookkeeping mean it
// holds fewer than `capacity` objects in the same number of bytes.
template <class T>
class PmrFixedPoolStore {
 public:
  static constexpr const char* kName = "pmr pool/fixed";
  static constexpr bool kBounded = true;
  explicit PmrFixedPoolStore(std::size_t capacity)
      : bytes_(capacity * sizeof(T)),
        buffer_(std::make_unique<std::byte[]>(bytes_)),
        arena_(buffer_.get(), bytes_, std::pmr::null_memory_resource()),
        pool_(options(), &arena_) {}

  template <class... Args>
  [[nodiscard]] T* create(Args&&... args) {
    T* p;
    try {
      p = alloc().template new_object<T>(std::forward<Args>(args)...);
    } catch (const std::bad_alloc&) {
      counters_.failed();
      return nullptr;
    }
    counters_.created();
    return p;
  }
  void destroy(T* p) noexcept {
    alloc().delete_object(p);
    counters_.destroyed();
  }
  [[nodiscard]] const StoreStats& stats() const noexcept { return counters_.stats(); }
  [[nodiscard]] std::size_t reserved_bytes() const noexcept { return bytes_; }

 private:
  static std::pmr::pool_options options() noexcept {
    std::pmr::pool_options o;
    o.largest_required_pool_block = sizeof(T);
    return o;
  }
  std::pmr::polymorphic_allocator<T> alloc() noexcept { return {&pool_}; }

  std::size_t bytes_;
  std::unique_ptr<std::byte[]> buffer_;
  std::pmr::monotonic_buffer_resource arena_;
  std::pmr::unsynchronized_pool_resource pool_;
  detail::Counters counters_;
};

}  // namespace ome::alloc
