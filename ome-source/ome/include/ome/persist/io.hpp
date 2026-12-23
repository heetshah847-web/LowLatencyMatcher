#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <system_error>

namespace ome::persist_detail {

[[noreturn]] inline void io_error(const char* operation) {
  throw std::system_error(errno, std::generic_category(), operation);
}

// Fixed-size binary files. read_at does not disturb the append position.
class File {
 public:
  explicit File(const std::filesystem::path& path, int flags, bool optional = false)
      : fd_(::open(path.c_str(), flags | O_CLOEXEC, 0600)) {
    if (fd_ == -1 && !(optional && errno == ENOENT)) io_error("open");
  }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() {
    if (fd_ != -1) ::close(fd_);
  }
  [[nodiscard]] int fd() const noexcept { return fd_; }
  [[nodiscard]] std::uint64_t size() const {
    struct stat st{};
    if (::fstat(fd_, &st) != 0) io_error("fstat");
    return st.st_size;
  }
  void sync() const {
    while (::fsync(fd_) != 0) {
      if (errno != EINTR) io_error("fsync");
    }
  }
  void write_all(std::span<const std::byte> bytes) {
    while (!bytes.empty()) {
      auto n = ::write(fd_, bytes.data(), bytes.size());
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) io_error("write");
      if (n == 0) throw std::runtime_error("write made no progress");
      bytes = bytes.subspan(n);
    }
  }
  void read_at(std::uint64_t offset, std::span<std::byte> bytes) const {
    while (!bytes.empty()) {
      auto n = ::pread(fd_, bytes.data(), bytes.size(), static_cast<off_t>(offset));
      if (n < 0 && errno == EINTR) continue;
      if (n < 0) io_error("pread");
      if (n == 0) throw std::runtime_error("truncated file");
      bytes = bytes.subspan(n);
      offset += n;
    }
  }

 private:
  int fd_;
};

inline void sync_parent(const std::filesystem::path& path) {
  File(path.has_parent_path() ? path.parent_path() : ".", O_RDONLY | O_DIRECTORY).sync();
}

}  // namespace ome::persist_detail
