#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "ome/persist/io.hpp"

namespace ome {
namespace persist_detail {
using SnapshotHeader = std::array<std::uint64_t, 5>;

// "OMESNAP1" followed by record width, journal offset, count and FNV-1a
// checksum. All fields are little-endian. The checksum detects corruption.
inline constexpr std::uint64_t kMagic = 0x3150414e53454d4fULL;
inline std::uint64_t little(std::uint64_t value) {
  if constexpr (std::endian::native == std::endian::little) return value;
  return __builtin_bswap64(value);
}

inline std::uint64_t checksum(const SnapshotHeader& header, std::span<const std::byte> body) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (auto block : {std::as_bytes(std::span{header}.first(4)), body}) {
    for (auto byte : block) {
      hash ^= std::to_integer<unsigned char>(byte);
      hash *= 1099511628211ULL;
    }
  }
  return hash;
}
}  // namespace persist_detail

// Single writer. Flush the journal through 'offset' before publishing.
template <typename Record>
void save_snapshot(const std::filesystem::path& path, std::uint64_t offset,
                   const std::vector<Record>& records) {
  static_assert(std::is_trivially_copyable_v<Record>);
  using persist_detail::little;
  persist_detail::SnapshotHeader header{little(persist_detail::kMagic), little(sizeof(Record)),
                                        little(offset), little(records.size()), 0};
  auto body = std::as_bytes(std::span{records});
  header.back() = little(persist_detail::checksum(header, body));
  auto temp = path;
  temp += ".tmp";
  persist_detail::File file(temp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW);
  file.write_all(std::as_bytes(std::span{header}));
  file.write_all(body);
  file.sync();
  std::filesystem::rename(temp, path);
  persist_detail::sync_parent(path);
}

template <typename Record>
std::optional<std::pair<std::uint64_t, std::vector<Record>>> load_snapshot(
    const std::filesystem::path& path) {
  static_assert(std::is_trivially_copyable_v<Record>);
  using persist_detail::little;
  persist_detail::File file(path, O_RDONLY, true);
  if (file.fd() == -1) return std::nullopt;
  persist_detail::SnapshotHeader header{};
  file.read_at(0, std::as_writable_bytes(std::span{header}));
  const auto bytes = file.size() - sizeof(header);
  if (little(header[0]) != persist_detail::kMagic || little(header[1]) != sizeof(Record) ||
      bytes % sizeof(Record) || little(header[3]) != bytes / sizeof(Record)) {
    throw std::runtime_error("invalid snapshot header");
  }
  std::vector<Record> records(bytes / sizeof(Record));
  auto body = std::as_writable_bytes(std::span{records});
  file.read_at(sizeof(header), body);
  if (little(header.back()) != persist_detail::checksum(header, body)) {
    throw std::runtime_error("snapshot checksum mismatch");
  }
  return std::pair{little(header[2]), std::move(records)};
}

}  // namespace ome
