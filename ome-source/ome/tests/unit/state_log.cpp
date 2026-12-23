#include "ome/persist/state_log.hpp"

#include <gtest/gtest.h>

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
}  // namespace
}  // namespace ome
