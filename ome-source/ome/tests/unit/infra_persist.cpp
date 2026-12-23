#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "ome/persist/journal.hpp"
#include "ome/persist/logger.hpp"
#include "ome/persist/snapshot.hpp"

namespace ome {
namespace {
using Data = std::array<std::byte, 64>;
constexpr Data kFirst{std::byte{1}};
constexpr Data kSecond{std::byte{2}};

class PersistenceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    auto pattern = (std::filesystem::temp_directory_path() / "ome.XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    dir = pattern;
  }
  void TearDown() override {
    if (!dir.empty()) std::filesystem::remove_all(dir);
  }
  std::filesystem::path dir;
};

TEST_F(PersistenceTest, LocksAndReplaysFromRecordOffset) {
  auto path = dir / "journal.bin";
  {
    Journal<Data> journal(path, 1);
    journal.append(kFirst);
    EXPECT_THROW(static_cast<void>(Journal<Data>{path}), std::system_error);
    journal.append(kSecond);
  }
  Journal<Data> journal(path);
  EXPECT_EQ(journal.size(), 2U);
  std::vector<Data> recovered;
  journal.read(1, [&](const Data& data) { recovered.push_back(data); });
  EXPECT_EQ(recovered, (std::vector<Data>{kSecond}));
  EXPECT_THROW(journal.read(3, [](auto) {}), std::out_of_range);
  journal.read(2, [](auto) { FAIL(); });
}

TEST_F(PersistenceTest, RepairsTornTailBeforeNewAppends) {
  auto path = dir / "journal.bin";
  {
    Journal<Data> journal(path);
    journal.append(kFirst);
    journal.flush();
  }
  std::ofstream(path, std::ios::binary | std::ios::app) << "partial write";
  Journal<Data> journal(path);
  EXPECT_EQ(journal.size(), 1U);
  journal.append(kSecond);
  journal.flush();
  EXPECT_EQ(std::filesystem::file_size(path), 2 * sizeof(Data));
  std::vector<Data> recovered;
  journal.read(0, [&](const Data& data) { recovered.push_back(data); });
  EXPECT_EQ(recovered, (std::vector<Data>{kFirst, kSecond}));
}

TEST_F(PersistenceTest, SnapshotRoundTripAndReplace) {
  auto path = dir / "snapshot";
  EXPECT_FALSE(load_snapshot<Data>(path));
  save_snapshot(path, 33, std::vector<Data>{});
  auto empty = load_snapshot<Data>(path);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->second.empty());
  EXPECT_EQ(empty->first, 33U);
  const std::vector<Data> records{kSecond, kFirst, kSecond};
  save_snapshot(path, 123456789012ULL, records);
  auto snapshot = load_snapshot<Data>(path);
  ASSERT_TRUE(snapshot);
  EXPECT_EQ(snapshot->first, 123456789012ULL);
  EXPECT_EQ(snapshot->second, records);
}

TEST_F(PersistenceTest, RejectsDamagedAndTruncatedSnapshots) {
  auto path = dir / "snapshot";
  save_snapshot(path, 7, std::vector<Data>{kFirst});
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekp(-1, std::ios::end);
    file.put('x');
  }
  EXPECT_THROW(load_snapshot<Data>(path), std::runtime_error);
  std::filesystem::resize_file(path, 8);
  EXPECT_THROW(load_snapshot<Data>(path), std::runtime_error);
}

TEST_F(PersistenceTest, AsyncLoggerDrainsAndCopiesProducerText) {
  auto path = dir / "diagnostic.log";
  {
    AsyncLogger logger(path, 8);
    std::string mutable_text = "first";
    ASSERT_TRUE(logger.log(mutable_text));
    mutable_text.assign("second");
    ASSERT_TRUE(logger.log(mutable_text));
    EXPECT_EQ(logger.dropped(), 0U);
  }
  std::ifstream input(path);
  std::string line;
  ASSERT_TRUE(std::getline(input, line));
  EXPECT_TRUE(line.ends_with(" first"));
  ASSERT_TRUE(std::getline(input, line));
  EXPECT_TRUE(line.ends_with(" second"));
  EXPECT_FALSE(std::getline(input, line));
}
}  // namespace
}  // namespace ome
