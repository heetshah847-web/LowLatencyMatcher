#pragma once
// File-backed FIX session store: sequence numbers and sent application
// messages survive a gateway restart. One append-only log per session:
//   I <next_in>\n
//   O <next_out>\n
//   M <seq> <length>\n<wire bytes>\n
// Opening replays the log (last value wins) and truncates a torn final record
// left by an interrupted write. reset() truncates the file. Each record is
// flushed to the kernel, so it survives a process crash but not a power loss.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <system_error>

#include "ome/protocol/fix_session.hpp"

namespace ome::fix {
class FileStore : public Store {
 public:
  explicit FileStore(std::filesystem::path path) : path_(std::move(path)) {
    if (path_.has_parent_path()) std::filesystem::create_directories(path_.parent_path());
    const auto good = replay();
    if (std::filesystem::exists(path_) && std::filesystem::file_size(path_) != good)
      std::filesystem::resize_file(path_, good);
    file_ = std::fopen(path_.c_str(), "ab");
    if (!file_) throw std::system_error(errno, std::generic_category(), "open FIX store");
  }
  ~FileStore() override {
    if (file_) std::fclose(file_);
  }
  FileStore(const FileStore&) = delete;
  FileStore& operator=(const FileStore&) = delete;

  [[nodiscard]] std::uint64_t next_in() const override { return in_; }
  [[nodiscard]] std::uint64_t next_out() const override { return out_; }
  void set_next_in(std::uint64_t seq) override {
    in_ = seq;
    write("I " + std::to_string(seq) + "\n");
  }
  void set_next_out(std::uint64_t seq) override {
    out_ = seq;
    write("O " + std::to_string(seq) + "\n");
  }
  void save(std::uint64_t seq, const std::string& wire) override {
    sent_[seq] = wire;
    write("M " + std::to_string(seq) + " " + std::to_string(wire.size()) + "\n" + wire + "\n");
  }
  [[nodiscard]] std::vector<std::pair<std::uint64_t, std::string>> load(
      std::uint64_t first, std::uint64_t last) const override {
    std::vector<std::pair<std::uint64_t, std::string>> out;
    for (auto it = sent_.lower_bound(first); it != sent_.end() && it->first <= last; ++it)
      out.emplace_back(*it);
    return out;
  }
  void reset() override {
    in_ = out_ = 1;
    sent_.clear();
    std::fclose(file_);
    file_ = std::fopen(path_.c_str(), "wb");
    if (!file_) throw std::system_error(errno, std::generic_category(), "truncate FIX store");
  }
  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

 private:
  void write(const std::string& record) {
    if (std::fwrite(record.data(), 1, record.size(), file_) != record.size() ||
        std::fflush(file_) != 0)
      throw std::system_error(errno, std::generic_category(), "write FIX store");
  }
  // Returns the length of the valid prefix of the log.
  std::uintmax_t replay() {
    std::ifstream in(path_, std::ios::binary);
    if (!in) return 0;
    std::uintmax_t good = 0;
    for (std::string line; std::getline(in, line);) {
      if (in.eof()) break;  // No newline: a torn record.
      char kind = 0;
      unsigned long long a = 0, b = 0;
      int n = 0;
      if (line.size() > 2 && line[1] == ' ' &&
          (n = std::sscanf(line.c_str(), "%c %llu %llu", &kind, &a, &b)) >= 2) {
        if (kind == 'I') {
          in_ = a;
        } else if (kind == 'O') {
          out_ = a;
        } else if (kind == 'M' && n == 3 && b <= kMaxBodyLength + 64) {
          std::string wire(b, '\0');
          if (!in.read(wire.data(), static_cast<std::streamsize>(b)) || in.get() != '\n') break;
          sent_[a] = std::move(wire);
        } else {
          break;
        }
        good = static_cast<std::uintmax_t>(in.tellg());
        continue;
      }
      break;
    }
    return good;
  }

  std::filesystem::path path_;
  std::FILE* file_ = nullptr;
  std::uint64_t in_ = 1, out_ = 1;
  std::map<std::uint64_t, std::string> sent_;
};

// Append-only log of one-line records, such as OrderRouter state. Opening
// passes each complete record to `replay`; the first line without a newline,
// or one that `replay` refuses, ends the log and is truncated away.
class RecordLog {
 public:
  RecordLog(std::filesystem::path path, const std::function<bool(std::string_view)>& replay)
      : path_(std::move(path)) {
    if (path_.has_parent_path()) std::filesystem::create_directories(path_.parent_path());
    std::uintmax_t good = 0;
    {
      std::ifstream in(path_, std::ios::binary);
      for (std::string line; in && std::getline(in, line);) {
        if (in.eof() || !replay(line)) break;
        good = static_cast<std::uintmax_t>(in.tellg());
      }
    }
    if (std::filesystem::exists(path_) && std::filesystem::file_size(path_) != good)
      std::filesystem::resize_file(path_, good);
    file_ = std::fopen(path_.c_str(), "ab");
    if (!file_) throw std::system_error(errno, std::generic_category(), "open record log");
  }
  ~RecordLog() {
    if (file_) std::fclose(file_);
  }
  RecordLog(const RecordLog&) = delete;
  RecordLog& operator=(const RecordLog&) = delete;
  void append(const std::string& record) {
    if (std::fwrite(record.data(), 1, record.size(), file_) != record.size() ||
        std::fputc('\n', file_) == EOF || std::fflush(file_) != 0)
      throw std::system_error(errno, std::generic_category(), "write record log");
  }

 private:
  std::filesystem::path path_;
  std::FILE* file_ = nullptr;
};
}  // namespace ome::fix
