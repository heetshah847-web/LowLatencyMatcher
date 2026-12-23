// ome_replica (P44): a replica engine fed by log shipping. It tails a primary
// server's journal file, the single sequence of accepted commands, and applies
// each frame to its own engine. Allocation policies come from the primary's
// state log header, and every checksum the primary recorded (P45) is
// recomputed when the replica reaches that sequence, so divergence stops the
// replica at a known command. The replica snapshots itself into DIR and
// restarts from that snapshot plus the journal suffix.
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <thread>

#include "ome/persist/state_log.hpp"
#include "ome/replica/replica.hpp"

namespace ome {
namespace {
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true, std::memory_order_relaxed); }

// The primary appends to its state log while it runs: ignore a torn last line.
StateLog load_primary_log(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open primary state log " + path.string());
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  text.resize(text.rfind('\n') + 1);  // npos + 1 == 0: nothing complete yet.
  return parse_state_log(text);
}
std::filesystem::path prepared(const std::filesystem::path& dir) {
  std::filesystem::create_directories(dir);
  return dir;
}
std::string hex(std::uint64_t value) {
  const auto line = state_line({0, value});
  return line.substr(line.find(' ') + 1);
}

struct Options {
  std::filesystem::path journal, dir;
  bool once = false;               // Catch up to the current end, then exit.
  std::uint64_t snapshot_every = 10000;
};

class Follower {
 public:
  explicit Follower(const Options& opt)
      : opt_(opt),
        primary_log_(opt.journal.string() + ".state"),
        primary_(load_primary_log(primary_log_)),
        replica_(primary_.allocation),
        own_(prepared(opt.dir) / "replica.state", primary_.allocation) {
    if (replica_.load(snapshot_path()))
      std::cerr << "loaded snapshot at command " << replica_.applied() << '\n';
    last_snapshot_ = replica_.applied();
    // Skips checkpoints the snapshot is past, and checks one taken exactly
    // at the snapshot: a restored book must equal the primary's there too.
    verify();
  }
  // Applies every complete frame now in the journal. Returns how many.
  std::uint64_t poll() {
    std::ifstream in(opt_.journal, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open journal " + opt_.journal.string());
    const auto frames = std::filesystem::file_size(opt_.journal) / sizeof(Bytes);
    if (frames < replica_.applied()) throw std::runtime_error("journal shrank below replica");
    refresh_primary_log();
    in.seekg(static_cast<std::streamoff>(replica_.applied() * sizeof(Bytes)));
    std::uint64_t count = 0;
    Bytes frame{};
    while (replica_.applied() < frames &&
           in.read(reinterpret_cast<char*>(frame.data()), frame.size())) {
      if (replica_.apply(frame) != replica::Replica::Result::Applied)
        throw replica::Divergence("journal frame out of sequence after command " +
                                  std::to_string(replica_.applied()));
      ++count;
      verify();
      if (replica_.applied() - last_snapshot_ >= opt_.snapshot_every) snapshot();
    }
    return count;
  }
  void snapshot() {
    replica_.save(snapshot_path());
    last_snapshot_ = replica_.applied();
  }
  void report() const {
    std::cout << "applied=" << replica_.applied() << " verified=" << verified_
              << " checksum=" << hex(replica_.checksum()) << '\n'
              << std::flush;
  }

 private:
  std::filesystem::path snapshot_path() const { return opt_.dir / "replica.snapshot"; }
  // The primary appends checkpoints while it runs; re-read the log when it
  // grows. A torn last line is left for the next poll.
  void refresh_primary_log() {
    const auto size = std::filesystem::file_size(primary_log_);
    if (size == primary_log_size_) return;
    auto log = load_primary_log(primary_log_);
    if (log.allocation != primary_.allocation)
      throw std::runtime_error("primary changed its allocation policies");
    primary_ = std::move(log);
    primary_log_size_ = size;
  }
  void verify() {
    const auto& records = primary_.records;
    while (next_ < records.size() && records[next_].seq < replica_.applied()) ++next_;
    if (next_ == records.size() || records[next_].seq != replica_.applied()) return;
    const auto mine = replica_.checksum();
    if (mine != records[next_].checksum)
      throw replica::Divergence("replica state differs from the primary at command " +
                                std::to_string(replica_.applied()) + ": primary " +
                                state_line(records[next_]) + ", replica " +
                                state_line({replica_.applied(), mine}));
    own_.append({replica_.applied(), mine});
    ++verified_;
    ++next_;
  }
  Options opt_;
  std::filesystem::path primary_log_;
  StateLog primary_;
  std::uintmax_t primary_log_size_ = 0;
  replica::Replica replica_;
  StateLogWriter own_;
  std::size_t next_ = 0;
  std::uint64_t verified_ = 0, last_snapshot_ = 0;
};
}  // namespace
}  // namespace ome

int main(int argc, char** argv) try {
  ome::Options opt;
  int positional = 0;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--once") {
      opt.once = true;
    } else if (arg == "--snapshot-every" && i + 1 < argc) {
      opt.snapshot_every = std::stoull(argv[++i]);
      if (!opt.snapshot_every) throw std::invalid_argument("snapshot interval must be positive");
    } else if (positional == 0) {
      opt.journal = argv[i];
      ++positional;
    } else if (positional == 1) {
      opt.dir = argv[i];
      ++positional;
    } else {
      positional = 99;
    }
  }
  if (positional != 2) {
    std::cerr << "usage: ome_replica JOURNAL DIR [--once] [--snapshot-every N]\n";
    return 2;
  }
  std::signal(SIGINT, ome::request_stop);
  std::signal(SIGTERM, ome::request_stop);
  ome::Follower follower(opt);
  if (!opt.once) std::cout << "FOLLOWING\n" << std::flush;
  do {
    if (!follower.poll() && !opt.once)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  } while (!opt.once && !ome::stop.load(std::memory_order_relaxed));
  follower.snapshot();
  follower.report();
  return 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
