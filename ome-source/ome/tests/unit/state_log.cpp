#include "ome/persist/state_log.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace ome {
namespace {
TEST(StateLog, AllocationSpecRoundTrips) {
  Allocations policies{};
  EXPECT_EQ(allocation_spec(policies), "-");
  policies[1] = {Allocation::Kind::ProRata, 0};
  policies[2] = {Allocation::Kind::Split, 40};
  policies[15] = {Allocation::Kind::Split, 0};
  EXPECT_EQ(allocation_spec(policies), "2:prorata,3:split40,16:split0");
  EXPECT_EQ(parse_allocation_spec(allocation_spec(policies)), policies);
  EXPECT_EQ(parse_allocation_spec("-"), Allocations{});
  EXPECT_EQ(parse_allocation_spec(""), Allocations{});
  EXPECT_EQ(parse_allocation_spec("4:fifo"), Allocations{});
}

TEST(StateLog, AllocationSpecRejectsMalformedItems) {
  for (const char* bad : {"2", "0:prorata", "17:prorata", "x:fifo", "2:split", "2:split101",
                          "2:splitx", "2:lifo", "2:prorata,", ",2:prorata", "2 :fifo"})
    EXPECT_THROW((void)parse_allocation_spec(bad), std::invalid_argument) << bad;
}

TEST(StateLog, LinesAreFixedWidthLowercaseHex) {
  EXPECT_EQ(state_line({7, 0xabcULL}), "7 0000000000000abc");
  EXPECT_EQ(state_line({1000, 0xFEDCBA9876543210ULL}), "1000 fedcba9876543210");
  Allocations policies{};
  policies[0] = {Allocation::Kind::ProRata, 0};
  EXPECT_EQ(state_header(policies), "ome-state 1 allocation=1:prorata");
}

TEST(StateLog, ParsesHeaderAndRecords) {
  const auto log = parse_state_log(
      "ome-state 1 allocation=3:split25\n"
      "10 00000000000000ff\n"
      "20 fedcba9876543210");  // A killed writer may leave no final newline.
  EXPECT_EQ(log.allocation[2], (Allocation{Allocation::Kind::Split, 25}));
  ASSERT_EQ(log.records.size(), 2U);
  EXPECT_EQ(log.records[0], (StateRecord{10, 0xff}));
  EXPECT_EQ(log.records[1], (StateRecord{20, 0xfedcba9876543210ULL}));
  EXPECT_TRUE(parse_state_log("ome-state 1 allocation=-\n").records.empty());
}

TEST(StateLog, RejectsMalformedLogs) {
  for (const char* bad : {
           "",
           "ome-state 2 allocation=-\n",
           "ome-state 1 allocation=2:lifo\n",
           "ome-state 1 allocation=-\n10\n",
           "ome-state 1 allocation=-\n10 abc\n",
           "ome-state 1 allocation=-\n10 00000000000000fg\n",
           "ome-state 1 allocation=-\nx 00000000000000ff\n",
           "ome-state 1 allocation=-\n10 00000000000000ff \n",
           "ome-state 1 allocation=-\n10 00000000000000ff\n10 00000000000000ff\n",
           "ome-state 1 allocation=-\n20 00000000000000ff\n10 00000000000000ff\n",
       })
    EXPECT_THROW((void)parse_state_log(bad), std::runtime_error) << bad;
}
class StateLogFile : public ::testing::Test {
 protected:
  void SetUp() override {
    auto pattern = (std::filesystem::temp_directory_path() / "statelog.XXXXXX").string();
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    dir = pattern;
    path = dir / "orders.bin.state";
  }
  void TearDown() override { std::filesystem::remove_all(dir); }
  std::string text() const {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }
  void put(const std::string& content) const {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << content;
  }
  std::filesystem::path dir, path;
};

TEST_F(StateLogFile, WritesHeaderThenOnlyIncreasingCheckpoints) {
  Allocations policies{};
  policies[1] = {Allocation::Kind::ProRata, 0};
  {
    StateLogWriter writer(path, policies);
    EXPECT_TRUE(writer.append({5, 0x55}));
    EXPECT_FALSE(writer.append({5, 0x66}));  // Same sequence: nothing new.
    EXPECT_FALSE(writer.append({4, 0x44}));
    EXPECT_TRUE(writer.append({9, 0x99}));
  }
  EXPECT_EQ(text(),
            "ome-state 1 allocation=2:prorata\n"
            "5 0000000000000055\n"
            "9 0000000000000099\n");
  StateLogWriter reopened(path, policies);  // Continues the same log.
  ASSERT_EQ(reopened.log().records.size(), 2U);
  EXPECT_FALSE(reopened.append({9, 0x99}));
  EXPECT_TRUE(reopened.append({12, 0x12}));
  EXPECT_EQ(read_state_log(path).records.back(), (StateRecord{12, 0x12}));
}

TEST_F(StateLogFile, CutsATornLastLineLikeTheJournalTail) {
  put("ome-state 1 allocation=-\n5 0000000000000055\n9 00000000");
  StateLogWriter writer(path, {});
  ASSERT_EQ(writer.log().records.size(), 1U);
  EXPECT_TRUE(writer.append({9, 0x99}));
  EXPECT_EQ(text(), "ome-state 1 allocation=-\n5 0000000000000055\n9 0000000000000099\n");
}

TEST_F(StateLogFile, ATornHeaderStartsAFreshLog) {
  put("ome-sta");
  StateLogWriter writer(path, {});
  EXPECT_TRUE(writer.log().records.empty());
  EXPECT_EQ(text(), "ome-state 1 allocation=-\n");
}

TEST_F(StateLogFile, RefusesDifferentAllocationPolicies) {
  { StateLogWriter writer(path, {}); }
  Allocations changed{};
  changed[2] = {Allocation::Kind::Split, 40};
  try {
    StateLogWriter writer(path, changed);
    FAIL() << "a changed policy was accepted";
  } catch (const std::runtime_error& e) {
    EXPECT_STREQ(e.what(),
                 "state log: allocation - was configured when it was written, not 3:split40");
  }
  EXPECT_EQ(text(), "ome-state 1 allocation=-\n");  // Untouched.
}

TEST_F(StateLogFile, RefusesAMalformedCompleteLine) {
  put("ome-state 1 allocation=-\nnot a record\n");
  EXPECT_THROW(StateLogWriter(path, {}), std::runtime_error);
}
}  // namespace
}  // namespace ome
