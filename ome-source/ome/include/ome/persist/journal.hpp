#pragma once

#include <sys/file.h>

#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <type_traits>

#include "ome/persist/io.hpp"

namespace ome {

// One owner at a time. Records are raw wire frames, and offsets count frames.
// A crash during append can leave an incomplete tail, never replay that tail.
// The caller must validate decoded frames and stop on I/O failure.
template <typename Record>
class Journal {
  static_assert(std::is_trivially_copyable_v<Record>);

 public:
  explicit Journal(const std::filesystem::path& path, std::uint64_t sync_every = 256)
      : file_(path, O_CREAT | O_RDWR | O_APPEND), sync_every_(sync_every) {
    if (::flock(file_.fd(), LOCK_EX | LOCK_NB) != 0) persist_detail::io_error("lock journal");
    const auto bytes = file_.size();
    count_ = bytes / sizeof(Record);
    if (bytes % sizeof(Record) != 0) {
      if (::ftruncate(file_.fd(), static_cast<off_t>(count_ * sizeof(Record))) < 0) {
        persist_detail::io_error("repair journal tail");
      }
      file_.sync();
    }
    persist_detail::sync_parent(path);
  }

  void append(const Record& record) {
    file_.write_all(std::as_bytes(std::span{&record, 1}));
    ++count_;
    if (sync_every_ && count_ % sync_every_ == 0) flush();
  }
  [[nodiscard]] std::uint64_t size() const noexcept { return count_; }
  void flush() const { file_.sync(); }

  template <class Fn>
  void read(std::uint64_t offset, Fn&& consume) const {
    if (offset > count_) throw std::out_of_range("journal offset past end");
    Record record{};
    const auto end = count_;
    for (; offset < end; ++offset) {
      file_.read_at(offset * sizeof(Record), std::as_writable_bytes(std::span{&record, 1}));
      consume(record);
    }
  }

 private:
  persist_detail::File file_;
  std::uint64_t sync_every_;
  std::uint64_t count_;
};

}  // namespace ome
