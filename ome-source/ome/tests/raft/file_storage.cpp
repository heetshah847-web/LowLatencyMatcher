#include <gtest/gtest.h>

#include <stdlib.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "ome/raft/checker.hpp"
#include "ome/raft/file_storage.hpp"
#include "ome/raft/sim.hpp"

namespace ome::raft {
namespace {

class RaftFile : public ::testing::Test {
 protected:
  void SetUp() override {
    auto pattern = (std::filesystem::temp_directory_path() / "ome-raft.XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    dir = pattern;
  }
  void TearDown() override {
    if (!dir.empty()) std::filesystem::remove_all(dir);
  }
  static std::vector<char> slurp(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
  }
  static void spit(const std::filesystem::path& p, const std::vector<char>& bytes) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  }
  std::filesystem::path dir;
};

std::vector<Entry> entries() {
  return {Entry{1, {}}, Entry{1, {std::byte{1}, std::byte{2}}}, Entry{3, {std::byte{9}}}};
}

TEST_F(RaftFile, MissingFileIsAnEmptyFirstStart) {
  FileStorage s(dir / "n.raft");
  EXPECT_EQ(s.load(), PersistentState{});
  EXPECT_FALSE(std::filesystem::exists(dir / "n.raft"));
}

TEST_F(RaftFile, StateSurvivesReopen) {
  {
    FileStorage s(dir / "n.raft");
    s.save_vote(4, 2);
    auto e = entries();
    s.save_log(1, e);
    std::vector<Entry> repair{Entry{4, {std::byte{7}}}};
    s.save_log(3, repair);
    EXPECT_EQ(s.syncs(), 6u);
  }
  FileStorage again(dir / "n.raft");
  auto state = again.load();
  EXPECT_EQ(state.term, 4u);
  EXPECT_EQ(state.voted_for, 2u);
  ASSERT_EQ(state.log.last_index(), 3u);
  EXPECT_EQ(state.log.at(2), entries()[1]);
  EXPECT_EQ(state.log.at(3).term, 4u);
  EXPECT_FALSE(std::filesystem::exists(dir / "n.raft.tmp"));
}

TEST_F(RaftFile, EncodingRoundTripsAndNoVoteIsKept) {
  PersistentState state;
  state.term = 1ULL << 40;
  for (auto& e : entries()) state.log.append(e);
  EXPECT_EQ(FileStorage::decode(FileStorage::encode(state)), state);
}

TEST_F(RaftFile, CorruptionAndTruncationAreDetected) {
  {
    FileStorage s(dir / "n.raft");
    s.save_vote(2, 1);
    auto e = entries();
    s.save_log(1, e);
  }
  const auto good = slurp(dir / "n.raft");
  for (std::size_t i = 0; i < good.size(); i += 7) {
    auto bad = good;
    bad[i] ^= 0x20;
    spit(dir / "n.raft", bad);
    EXPECT_THROW(FileStorage(dir / "n.raft"), std::runtime_error) << "flipped byte " << i;
  }
  for (std::size_t len : {0ul, 8ul, good.size() - 1}) {
    spit(dir / "n.raft", std::vector<char>(good.begin(), good.begin() + len));
    EXPECT_THROW(FileStorage(dir / "n.raft"), std::runtime_error) << "length " << len;
  }
}

TEST_F(RaftFile, TornTempFileFromACrashIsIgnored) {
  {
    FileStorage s(dir / "n.raft");
    s.save_vote(5, 0);
  }
  // A crash between writing the temp file and renaming it leaves garbage
  // beside an intact old state.
  spit(dir / "n.raft.tmp", {'O', 'M', 'E', 'R'});
  FileStorage s(dir / "n.raft");
  EXPECT_EQ(s.load().term, 5u);
  s.save_vote(6, 1);  // and the next save replaces the garbage
  EXPECT_EQ(FileStorage(dir / "n.raft").load().voted_for, 1u);
}

TEST_F(RaftFile, ClusterRestartsFromDiskAndKeepsCommittedEntries) {
  auto factory = [this](NodeId id) {
    return std::make_unique<FileStorage>(dir / ("node" + std::to_string(id) + ".raft"));
  };
  std::vector<Entry> committed;
  std::vector<PersistentState> saved;
  {
    Cluster c(3, 61, {}, {1, 3, 50, 0}, factory);
    SafetyChecker checker(3);
    attach(c, checker);
    for (std::uint64_t t = 0; t < 600; ++t) {
      if (t % 4 == 0) (void)c.propose({std::byte(t)});
      if (t == 200) c.crash(1);
      if (t == 350) c.restart(1);
      c.step();
    }
    ASSERT_TRUE(checker.ok()) << checker.violation();
    ASSERT_GT(checker.committed(), 50u);
    for (Index i = 1; i <= checker.committed(); ++i) committed.push_back(checker.committed_entry(i));
    for (NodeId i = 0; i < 3; ++i) saved.push_back(c.node(i).persistent());
  }  // every process stops
  Cluster c(3, 62, {}, {}, factory);
  for (NodeId i = 0; i < 3; ++i) EXPECT_EQ(c.node(i).persistent(), saved[i]);
  SafetyChecker checker(3);
  attach(c, checker);
  ASSERT_TRUE(c.run_until([&] { return c.leader().has_value(); }, 500));
  ASSERT_TRUE(c.propose({std::byte{0xAB}}));
  ASSERT_TRUE(c.run_until([&] { return checker.committed() > committed.size(); }, 500));
  for (Index i = 1; i <= committed.size(); ++i)
    EXPECT_EQ(checker.committed_entry(i), committed[i - 1]) << "index " << i;
  EXPECT_TRUE(checker.ok()) << checker.violation();
}
}  // namespace
}  // namespace ome::raft
