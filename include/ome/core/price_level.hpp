#pragma once

#include <cstddef>

#include "ome/core/order.hpp"

namespace ome {

// FIFO queue of orders at one price, built as an intrusive doubly linked
// list: push_back, pop_front and remove are all O(1) and never allocate.
// The level does not own its orders.
class PriceLevel {
 public:
  explicit PriceLevel(Price price) noexcept : price_(price) {}

  PriceLevel(const PriceLevel&) = delete;
  PriceLevel& operator=(const PriceLevel&) = delete;

  void push_back(Order* order) noexcept {
    order->prev = tail_;
    order->next = nullptr;
    if (tail_ != nullptr) {
      tail_->next = order;
    } else {
      head_ = order;
    }
    tail_ = order;
    ++size_;
    total_ += order->remaining;
  }

  void remove(Order* order) noexcept {
    if (order->prev != nullptr) {
      order->prev->next = order->next;
    } else {
      head_ = order->next;
    }
    if (order->next != nullptr) {
      order->next->prev = order->prev;
    } else {
      tail_ = order->prev;
    }
    order->prev = nullptr;
    order->next = nullptr;
    --size_;
    total_ -= order->remaining;
  }

  Order* pop_front() noexcept {
    Order* order = head_;
    if (order != nullptr) remove(order);
    return order;
  }

  // Partial fill of an order in this level.
  void reduce(Order* order, Quantity qty) noexcept {
    order->remaining -= qty;
    total_ -= qty;
  }

  [[nodiscard]] Order* front() const noexcept { return head_; }
  [[nodiscard]] Order* back() const noexcept { return tail_; }
  [[nodiscard]] bool empty() const noexcept { return head_ == nullptr; }
  [[nodiscard]] Price price() const noexcept { return price_; }
  [[nodiscard]] Quantity total_quantity() const noexcept { return total_; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }

 private:
  Price price_;
  Order* head_ = nullptr;
  Order* tail_ = nullptr;
  std::size_t size_ = 0;
  Quantity total_{};
};

}  // namespace ome
