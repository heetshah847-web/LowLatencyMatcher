#pragma once

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <string>
#include <system_error>
#include <utility>

namespace ome::ipc {

// A named POSIX shared-memory object mapped into this process. Every process
// maps it at its own address, so nothing stored inside may be a pointer:
// structures locate each other by byte offset from the start of the region.
class Region {
 public:
  Region() = default;
  // Creates a fresh object of `size` bytes, replacing any old one by that
  // name. Processes still mapping the old object keep it until they unmap.
  static Region create(const std::string& name, std::size_t size) {
    ::shm_unlink(name.c_str());
    const int fd = ::shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "shm_open " + name);
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
      const int error = errno;
      ::close(fd);
      ::shm_unlink(name.c_str());
      throw std::system_error(error, std::generic_category(), "ftruncate " + name);
    }
    return Region(name, fd, size, true);
  }
  // Maps an existing object; throws if it does not exist yet.
  static Region open(const std::string& name) {
    const int fd = ::shm_open(name.c_str(), O_RDWR | O_CLOEXEC, 0);
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "shm_open " + name);
    struct stat info {};
    if (::fstat(fd, &info) != 0 || info.st_size <= 0) {
      ::close(fd);
      throw std::runtime_error("shared memory not initialised: " + name);
    }
    return Region(name, fd, static_cast<std::size_t>(info.st_size), false);
  }

  Region(Region&& other) noexcept { swap(other); }
  Region& operator=(Region&& other) noexcept {
    Region old(std::move(other));
    swap(old);
    return *this;
  }
  Region(const Region&) = delete;
  Region& operator=(const Region&) = delete;
  ~Region() {
    if (base_) ::munmap(base_, size_);
    if (owner_) ::shm_unlink(name_.c_str());
  }

  [[nodiscard]] std::byte* base() const noexcept { return static_cast<std::byte*>(base_); }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] const std::string& name() const noexcept { return name_; }
  // The creator unlinks the name when it goes away unless released.
  void release_name() noexcept { owner_ = false; }

 private:
  Region(std::string name, int fd, std::size_t size, bool owner)
      : name_(std::move(name)), size_(size), owner_(owner) {
    base_ = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    const int error = errno;
    ::close(fd);
    if (base_ == MAP_FAILED) {
      base_ = nullptr;
      if (owner_) ::shm_unlink(name_.c_str());
      throw std::system_error(error, std::generic_category(), "mmap " + name_);
    }
  }
  void swap(Region& other) noexcept {
    std::swap(name_, other.name_);
    std::swap(base_, other.base_);
    std::swap(size_, other.size_);
    std::swap(owner_, other.owner_);
  }
  std::string name_;
  void* base_ = nullptr;
  std::size_t size_ = 0;
  bool owner_ = false;
};

}  // namespace ome::ipc
