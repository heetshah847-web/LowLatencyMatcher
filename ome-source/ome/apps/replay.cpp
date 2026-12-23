#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

#include "bench/flow.hpp"
#include "ome/core/matching_engine.hpp"
#include "ome/core/state_digest.hpp"
#include "ome/persist/state_log.hpp"
#include "ome/protocol/codec.hpp"

namespace ome {
namespace {

std::uint64_t number(std::string_view arg) {
  std::uint64_t n{};
  const auto* end = arg.data() + arg.size();
  auto result = std::from_chars(arg.data(), arg.data() + arg.size(), n);
  if (result.ec != std::errc{} || result.ptr != end)
    throw std::invalid_argument("invalid number");
  return n;
}

void write_frame(std::ofstream& out, const Frame& frame) {
  const auto bytes = std::bit_cast<std::array<char, 64>>(encode(frame));
  out.write(bytes.data(), bytes.size());
}

void generate(const char* path, std::uint64_t count, std::uint64_t seed) {
  std::ofstream out;
  out.exceptions(std::ios::badbit | std::ios::failbit);
  out.open(path, std::ios::binary);
  bench::Flow generator(seed, 4);
  for (std::uint64_t i = 0; i < count; ++i)
    write_frame(out, frame_of(i + 1, generator.next()));
  out.close();
}

struct Options {
  const char* input = nullptr;
  const char* output = nullptr;  // Event frames.
  bool journal = false;          // Contiguous sequences, no rejects.
  std::uint64_t every = 0;       // Print a state checkpoint every N requests.
  Allocations allocation{};
  const StateLog* verify = nullptr;  // Check each recorded checkpoint.
  std::uint64_t dump = 0;            // Print the canonical state after N requests.
};

void replay(const Options& opt) {
  std::ifstream in(opt.input, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open input stream");
  std::ofstream out;
  if (opt.output) {
    if (std::filesystem::exists(opt.output) && std::filesystem::equivalent(opt.input, opt.output))
      throw std::invalid_argument("input and output are the same file");
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(opt.output, std::ios::binary);
  }
  RecordingSink sink;
  // A journal (or a state dump of one) may hold 16 shards' worth of orders.
  const auto capacity = opt.journal || opt.dump ? 65536U * kMaxSymbol : 65536U;
  MatchingEngine<RecordingSink> engine(sink, capacity);
  for (Symbol s = 1; s <= kMaxSymbol; ++s)
    if (!engine.set_allocation(s, opt.allocation[s - 1]))
      throw std::invalid_argument("invalid allocation policy");
  if (opt.every) std::cout << state_header(opt.allocation) << '\n';
  auto checkpoint = [&](std::uint64_t seq) {
    std::cout << state_line({seq, checksum(engine)}) << '\n';
  };
  std::span<const StateRecord> pending;
  if (opt.verify) pending = opt.verify->records;
  std::uint64_t verified = 0;
  auto check = [&](std::uint64_t seq) {
    if (pending.empty() || pending.front().seq != seq) return;
    const auto actual = checksum(engine);
    if (actual != pending.front().checksum)
      throw std::runtime_error("state checksum mismatch at journal record " +
                               std::to_string(seq) + ": log has " + state_line(pending.front()) +
                               ", replay has " + state_line({seq, actual}) +
                               "\nrun --state " + std::to_string(seq) +
                               " on a good copy and on this journal and diff the output");
    pending = pending.subspan(1);
    ++verified;
  };
  check(0);
  std::uint64_t requests = 0, events = 0, fills = 0, rejects = 0;
  std::array<char, 64> buffer{};
  while (in.read(buffer.data(), buffer.size())) {
    const auto frame = decode(std::bit_cast<Bytes>(buffer));
    if (!frame) throw std::runtime_error("invalid frame " + std::to_string(requests + 1));
    const auto request = request_of(*frame);
    if (!request || (opt.journal && frame->seq != requests + 1))
      throw std::runtime_error("invalid request at frame " + std::to_string(requests + 1));
    sink.events.clear();
    engine.process(*request);
    if (opt.journal && std::holds_alternative<Rejected>(sink.events.front()))
      throw std::runtime_error("inconsistent journal at frame " +
                               std::to_string(requests + 1));
    ++requests;
    for (auto& e : sink.events) {
      ++events;
      fills += std::holds_alternative<Fill>(e);
      rejects += std::holds_alternative<Rejected>(e);
      if (opt.output) write_frame(out, frame_of(frame->seq, e));
    }
    if (opt.every && requests % opt.every == 0) checkpoint(requests);
    check(requests);
    if (opt.dump && requests == opt.dump) break;
  }
  if (opt.dump) {
    if (requests != opt.dump) throw std::runtime_error("stream ends before that request");
    std::cout << describe(canonical(engine));
    std::cerr << state_line({requests, checksum(engine)}) << '\n';
    return;
  }
  if (!in.eof() || in.gcount() != 0)
    throw std::runtime_error("truncated or unreadable stream");
  if (!pending.empty())
    throw std::runtime_error("checkpoint " + std::to_string(pending.front().seq) +
                             " is past the end of the journal");
  if (opt.output) out.close();
  if (!engine.valid()) throw std::runtime_error("book invariant failed");
  // The final state always gets a line, so two runs compare end to end.
  if (opt.every && requests % opt.every) checkpoint(requests);
  (opt.every ? std::cerr : std::cout)
      << "requests=" << requests << " events=" << events << " fills=" << fills
      << " rejects=" << rejects << " resting=" << engine.size() << '\n';
  if (opt.verify) std::cout << "verified " << verified << " state checkpoints\n";
}
}  // namespace
}  // namespace ome

int main(int argc, char** argv) try {
  const std::string_view mode = argc >= 2 ? argv[1] : "";
  ome::Options opt;
  if (mode == "--generate") {
    if (argc == 4 || argc == 5) {
      ome::generate(argv[2], ome::number(argv[3]), argc == 5 ? ome::number(argv[4]) : 42);
      return 0;
    }
  } else if (mode == "--checksum") {
    if (argc == 4 || argc == 5) {
      opt.every = ome::number(argv[2]);
      if (!opt.every) throw std::invalid_argument("checkpoint interval must be positive");
      opt.input = argv[3];
      if (argc == 5) opt.allocation = ome::parse_allocation_spec(argv[4]);
      ome::replay(opt);
      return 0;
    }
  } else if (mode == "--verify") {
    if (argc == 4) {
      const auto log = ome::read_state_log(argv[2]);
      opt.journal = true;
      opt.verify = &log;
      opt.allocation = log.allocation;
      opt.input = argv[3];
      ome::replay(opt);
      return 0;
    }
  } else if (mode == "--state") {
    if (argc == 4 || argc == 5) {
      opt.dump = ome::number(argv[2]);
      if (!opt.dump) throw std::invalid_argument("request count must be positive");
      opt.input = argv[3];
      if (argc == 5) opt.allocation = ome::parse_allocation_spec(argv[4]);
      ome::replay(opt);
      return 0;
    }
  } else if (mode == "--journal") {
    if (argc == 3 || argc == 4) {
      opt.journal = true;
      opt.input = argv[2];
      opt.output = argc == 4 ? argv[3] : nullptr;
      ome::replay(opt);
      return 0;
    }
  } else if (argc == 2 || argc == 3) {
    opt.input = argv[1];
    opt.output = argc == 3 ? argv[2] : nullptr;
    ome::replay(opt);
    return 0;
  }
  std::cerr << "usage: ome_replay --generate FILE COUNT [SEED]\n"
               "       ome_replay [--journal] FILE [EVENTS]\n"
               "       ome_replay --checksum EVERY FILE [ALLOCATION]\n"
               "       ome_replay --state COUNT FILE [ALLOCATION]\n"
               "       ome_replay --verify STATE_LOG JOURNAL\n";
  return 2;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
