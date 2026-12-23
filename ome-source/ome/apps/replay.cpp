#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

#include "bench/flow.hpp"
#include "ome/core/matching_engine.hpp"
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

void replay(const char* path, const char* output, bool journal) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("cannot open input stream");
  std::ofstream out;
  if (output) {
    if (std::filesystem::exists(output) && std::filesystem::equivalent(path, output))
      throw std::invalid_argument("input and output are the same file");
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(output, std::ios::binary);
  }
  RecordingSink sink;
  const auto capacity = journal ? 65536U * kMaxSymbol : 65536U;
  MatchingEngine<RecordingSink> engine(sink, capacity);
  std::uint64_t requests = 0, events = 0, fills = 0, rejects = 0;
  std::array<char, 64> buffer{};
  while (in.read(buffer.data(), buffer.size())) {
    const auto frame = decode(std::bit_cast<Bytes>(buffer));
    if (!frame) throw std::runtime_error("invalid frame " + std::to_string(requests + 1));
    const auto request = request_of(*frame);
    if (!request || (journal && frame->seq != requests + 1))
      throw std::runtime_error("invalid request at frame " + std::to_string(requests + 1));
    sink.events.clear();
    engine.process(*request);
    if (journal && std::holds_alternative<Rejected>(sink.events.front()))
      throw std::runtime_error("inconsistent journal at frame " +
                               std::to_string(requests + 1));
    ++requests;
    for (auto& e : sink.events) {
      ++events;
      fills += std::holds_alternative<Fill>(e);
      rejects += std::holds_alternative<Rejected>(e);
      if (output) write_frame(out, frame_of(frame->seq, e));
    }
  }
  if (!in.eof() || in.gcount() != 0)
    throw std::runtime_error("truncated or unreadable stream");
  if (output) out.close();
  if (!engine.valid()) throw std::runtime_error("book invariant failed");
  std::cout << "requests=" << requests << " events=" << events << " fills=" << fills
            << " rejects=" << rejects << " resting=" << engine.snapshot().size() << '\n';
}
}  // namespace
}  // namespace ome

int main(int argc, char** argv) try {
  if (argc >= 2 && std::string_view(argv[1]) == "--generate") {
    if (argc == 4 || argc == 5) {
      ome::generate(argv[2], ome::number(argv[3]), argc == 5 ? ome::number(argv[4]) : 42);
      return 0;
    }
  } else if (argc >= 2 && std::string_view(argv[1]) == "--journal") {
    if (argc == 3 || argc == 4) {
      ome::replay(argv[2], argc == 4 ? argv[3] : nullptr, true);
      return 0;
    }
  } else if (argc == 2 || argc == 3) {
    ome::replay(argv[1], argc == 3 ? argv[2] : nullptr, false);
    return 0;
  }
  std::cerr << "usage: ome_replay --generate FILE COUNT [SEED]\n       ome_replay [--journal] "
               "FILE [EVENTS]\n";
  return 2;
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
