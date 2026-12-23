#include <gtest/gtest.h>

#include <cstdlib>
#include <new>

#include "ome/core/matching_engine.hpp"

namespace {
thread_local bool counting = false;
thread_local std::size_t allocations = 0;
void* allocate(std::size_t bytes, std::size_t alignment = 0) {
  if (counting) ++allocations;
  if (!bytes) bytes = 1;
  void* p = nullptr;
  if (!alignment)
    p = std::malloc(bytes);
  else if (posix_memalign(&p, alignment, bytes) != 0)
    p = nullptr;
  if (!p) throw std::bad_alloc();
  return p;
}
}  // namespace
void* operator new(std::size_t n, const std::nothrow_t&) noexcept try {
  return allocate(n);
} catch (...) {
  return nullptr;
}
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept {
  return ::operator new(n, std::nothrow);
}
void* operator new(std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept try {
  return allocate(n, static_cast<std::size_t>(a));
} catch (...) {
  return nullptr;
}
void* operator new[](std::size_t n, std::align_val_t a, const std::nothrow_t&) noexcept {
  return ::operator new(n, a, std::nothrow);
}
void* operator new(std::size_t n) { return allocate(n); }
void* operator new[](std::size_t n) { return allocate(n); }
void* operator new(std::size_t n, std::align_val_t a) {
  return allocate(n, static_cast<std::size_t>(a));
}
void* operator new[](std::size_t n, std::align_val_t a) {
  return allocate(n, static_cast<std::size_t>(a));
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

namespace ome {
TEST(Allocations, HotPath) {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine(sink, 128);
  sink.events.reserve(512);
  allocations = 0;
  counting = true;
  for (unsigned round = 0; round < 1000; ++round) {
    sink.events.clear();
    for (unsigned i = 1; i <= 64; ++i)
      engine.process(
          NewOrder{i, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, Price(i * 1000), 1});
    engine.process(ModifyOrder{1, 1, 2000, 3});
    engine.process(CancelOrder{2, 1});
    engine.process(NewOrder{100, 1, Side::Sell, OrderType::Market, TimeInForce::FOK, 0, 65});
  }
  counting = false;
  EXPECT_EQ(allocations, 0u);
  EXPECT_TRUE(engine.valid());
  EXPECT_EQ(engine.size(), 0u);
  EXPECT_EQ(sink.events.size(), 260u);
}
}  // namespace ome
