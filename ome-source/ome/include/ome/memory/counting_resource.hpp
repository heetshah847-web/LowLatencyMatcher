#pragma once

#include <algorithm>
#include <cstddef>
#include <memory_resource>

namespace ome {

// Pass-through memory resource that counts what reaches its upstream.
// Put it under a PMR pool or arena to see how often that resource asks the
// system for memory and how many bytes it holds at its peak.
class CountingResource final : public std::pmr::memory_resource {
 public:
  explicit CountingResource(
      std::pmr::memory_resource* upstream = std::pmr::new_delete_resource()) noexcept
      : upstream_(upstream) {}
  CountingResource(const CountingResource&) = delete;
  CountingResource& operator=(const CountingResource&) = delete;

  [[nodiscard]] std::size_t allocations() const noexcept { return allocations_; }
  [[nodiscard]] std::size_t deallocations() const noexcept { return deallocations_; }
  [[nodiscard]] std::size_t bytes_live() const noexcept { return live_; }
  [[nodiscard]] std::size_t bytes_high_water() const noexcept { return peak_; }
  [[nodiscard]] std::pmr::memory_resource* upstream() const noexcept { return upstream_; }

 private:
  void* do_allocate(std::size_t bytes, std::size_t align) override {
    void* p = upstream_->allocate(bytes, align);
    ++allocations_;
    live_ += bytes;
    peak_ = std::max(peak_, live_);
    return p;
  }
  void do_deallocate(void* p, std::size_t bytes, std::size_t align) override {
    upstream_->deallocate(p, bytes, align);
    ++deallocations_;
    live_ -= bytes;
  }
  [[nodiscard]] bool do_is_equal(const memory_resource& other) const noexcept override {
    return this == &other;
  }

  std::pmr::memory_resource* upstream_;
  std::size_t allocations_{};
  std::size_t deallocations_{};
  std::size_t live_{};
  std::size_t peak_{};
};

}  // namespace ome
