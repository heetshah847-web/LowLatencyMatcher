#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <source_location>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "ome/concurrency/spsc_queue.hpp"

namespace ome {

// Single-producer diagnostic log. Backpressure drops new messages instead of
// blocking the producer. Callers must stop producing before destruction.
class AsyncLogger {
  struct Record {
    std::array<char, 256> text;
    std::size_t length;
    std::source_location source;
    std::chrono::system_clock::time_point time;
  };

 public:
  explicit AsyncLogger(const std::filesystem::path& path, std::size_t capacity = 1024)
      : out_(path, std::ios::app), queue_(capacity) {
    if (!out_) throw std::runtime_error("cannot open log file");
    worker_ = std::jthread([this](const std::stop_token& stop) { consume(stop); });
  }

  bool log(std::string_view text,
           std::source_location source = std::source_location::current()) {
    Record item{};
    item.length = std::min(text.size(), item.text.size());
    std::copy_n(text.begin(), item.length, item.text.begin());
    item.source = source;
    item.time = std::chrono::system_clock::now();
    if (queue_.push(item)) return true;
    dropped_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  [[nodiscard]] std::uint64_t dropped() const {
    return dropped_.load(std::memory_order_relaxed);
  }

 private:
  void consume(const std::stop_token& stop) {
    for (;;) {
      // Read the stop flag first, so the last drain observes all prior pushes.
      const bool stopping = stop.stop_requested();
      Record item{};
      while (queue_.pop(item)) {
        try {
          auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
                            item.time.time_since_epoch())
                            .count();
          out_ << std::format("{} {}:{} {}\n", micros, item.source.file_name(),
                              item.source.line(),
                              std::string_view(item.text.data(), item.length));
          if (!out_) dropped_.fetch_add(1, std::memory_order_relaxed);
        } catch (const std::exception&) {
          dropped_.fetch_add(1, std::memory_order_relaxed);
        }
      }
      out_.flush();
      if (stopping) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  std::ofstream out_;
  SpscQueue<Record> queue_;
  std::atomic<std::uint64_t> dropped_{};
  // Declared last so it drains and joins before the stream and queue die.
  std::jthread worker_;
};

}  // namespace ome
