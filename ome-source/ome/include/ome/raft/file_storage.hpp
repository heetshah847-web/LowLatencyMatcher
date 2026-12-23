#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stdexcept>
#include <vector>

#include "ome/persist/io.hpp"
#include "ome/raft/storage.hpp"

namespace ome::raft {

// Whole-state file with crash-safe replacement. Every save writes the full
// state to "<path>.tmp", syncs it, renames it over <path> and syncs the
// directory, so a crash leaves either the old or the new state, never a mix.
//
// Layout, all little-endian: "OMERAFT1", term, voted_for, entry count, then
// per entry its term, byte length and bytes, then an FNV-1a checksum of
// everything before it.
//
// Rewriting everything makes each save O(log size). That is fine for the
// simulator and tests; a production log would append records and keep only
// term and vote in a small replaced file.
class FileStorage final : public Storage {
 public:
  explicit FileStorage(std::filesystem::path path) : path_(std::move(path)), state_(read(path_)) {}

  void save_vote(Term term, NodeId voted_for) override {
    state_.term = term;
    state_.voted_for = voted_for;
    write();
  }
  void save_log(Index first, std::span<const Entry> entries) override {
    replace_suffix(state_.log, first, entries);
    write();
  }
  [[nodiscard]] PersistentState load() const override { return state_; }
  [[nodiscard]] std::uint64_t bytes_written() const noexcept { return bytes_written_; }
  [[nodiscard]] std::uint64_t syncs() const noexcept { return syncs_; }

  static constexpr std::uint64_t kMagic = 0x3154464152454d4fULL;  // "OMERAFT1"

  static std::vector<std::byte> encode(const PersistentState& state) {
    std::vector<std::byte> out;
    put(out, kMagic);
    put(out, state.term);
    put(out, state.voted_for);
    put(out, state.log.last_index());
    for (const auto& e : state.log.entries()) {
      put(out, e.term);
      put(out, e.command.size());
      out.insert(out.end(), e.command.begin(), e.command.end());
    }
    put(out, checksum(out));
    return out;
  }
  static PersistentState decode(std::span<const std::byte> bytes) {
    if (bytes.size() < 40) throw std::runtime_error("raft state file truncated");
    const auto body = bytes.first(bytes.size() - 8);
    std::size_t at = body.size();
    if (get(bytes, at) != checksum(body)) throw std::runtime_error("raft state checksum mismatch");
    at = 0;
    if (get(body, at) != kMagic) throw std::runtime_error("raft state magic mismatch");
    PersistentState state;
    state.term = get(body, at);
    const auto vote = get(body, at);
    if (vote > kNoNode) throw std::runtime_error("raft state vote out of range");
    state.voted_for = static_cast<NodeId>(vote);
    const auto count = get(body, at);
    for (std::uint64_t i = 0; i < count; ++i) {
      Entry e;
      e.term = get(body, at);
      const auto size = get(body, at);
      if (size > body.size() - at) throw std::runtime_error("raft state entry truncated");
      e.command.assign(body.begin() + at, body.begin() + at + size);
      at += size;
      state.log.append(std::move(e));
    }
    if (at != body.size()) throw std::runtime_error("raft state trailing bytes");
    return state;
  }

 private:
  static void put(std::vector<std::byte>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(std::byte((v >> (8 * i)) & 0xff));
  }
  static std::uint64_t get(std::span<const std::byte> in, std::size_t& at) {
    if (in.size() - at < 8) throw std::runtime_error("raft state field truncated");
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= std::to_integer<std::uint64_t>(in[at + i]) << (8 * i);
    at += 8;
    return v;
  }
  static std::uint64_t checksum(std::span<const std::byte> bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (auto b : bytes) {
      hash ^= std::to_integer<unsigned char>(b);
      hash *= 1099511628211ULL;
    }
    return hash;
  }
  static PersistentState read(const std::filesystem::path& path) {
    persist_detail::File file(path, O_RDONLY, true);
    if (file.fd() == -1) return {};  // first start
    std::vector<std::byte> bytes(file.size());
    file.read_at(0, bytes);
    return decode(bytes);
  }
  void write() {
    const auto bytes = encode(state_);
    auto temp = path_;
    temp += ".tmp";
    {
      persist_detail::File file(temp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW);
      file.write_all(bytes);
      file.sync();
    }
    std::filesystem::rename(temp, path_);
    persist_detail::sync_parent(path_);
    bytes_written_ += bytes.size();
    syncs_ += 2;
  }

  std::filesystem::path path_;
  PersistentState state_;
  std::uint64_t bytes_written_{};
  std::uint64_t syncs_{};
};
}  // namespace ome::raft
