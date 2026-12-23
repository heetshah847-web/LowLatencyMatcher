#pragma once

#include <cstddef>
#include <memory>
#include <type_traits>
#include <utility>

namespace ome {

// A single-owner fixed arena. Release only live objects from this pool.
// An idle slot stores the link itself, so even small objects cost at most
// one pointer of storage plus any alignment and destructor bookkeeping.
template <typename T>
class ObjectPool {
  union Slot {
    T value;
    Slot* next;
    Slot() noexcept : next(nullptr) {}
    ~Slot() {}
  };

 public:
  explicit ObjectPool(std::size_t capacity)
      : slots_(std::make_unique<Slot[]>(capacity)), capacity_(capacity) {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      live_ = std::make_unique<bool[]>(capacity);
    }
    for (auto i = capacity; i > 0; --i) {
      slots_[i - 1].next = free_;
      free_ = &slots_[i - 1];
    }
  }
  ObjectPool(const ObjectPool&) = delete;
  ObjectPool& operator=(const ObjectPool&) = delete;

  ~ObjectPool() {
    if constexpr (!std::is_trivially_destructible_v<T>) {
      for (std::size_t i = 0; i < capacity_; ++i) {
        if (live_[i]) std::destroy_at(&slots_[i].value);
      }
    }
  }

  template <typename... Args>
  [[nodiscard]] T* acquire(Args&&... args) {
    if (!free_) return nullptr;
    Slot* slot = free_;
    free_ = slot->next;
    try {
      auto* object = std::construct_at(&slot->value, std::forward<Args>(args)...);
      if constexpr (!std::is_trivially_destructible_v<T>) {
        live_[slot - slots_.get()] = true;
      }
      ++size_;
      return object;
    } catch (...) {
      slot->next = free_;
      free_ = slot;
      throw;
    }
  }

  void release(T* object) noexcept {
    // A union and its member are pointer-interconvertible.
    auto* slot = reinterpret_cast<Slot*>(object);
    std::destroy_at(object);
    if constexpr (!std::is_trivially_destructible_v<T>) {
      live_[slot - slots_.get()] = false;
    }
    slot->next = free_;
    free_ = slot;
    --size_;
  }

  // Stable slot number in [0, capacity) for a live object, usable to index
  // side arrays that should not enlarge T itself.
  [[nodiscard]] std::size_t index_of(const T* object) const noexcept {
    return static_cast<std::size_t>(reinterpret_cast<const Slot*>(object) - slots_.get());
  }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

 private:
  std::unique_ptr<Slot[]> slots_;
  std::unique_ptr<bool[]> live_;
  Slot* free_{};
  std::size_t capacity_;
  std::size_t size_{};
};

}  // namespace ome
