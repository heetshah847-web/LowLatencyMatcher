#include <gtest/gtest.h>

#include <cstddef>
#include <stdexcept>
#include <vector>

#include "ome/raft/log.hpp"
#include "ome/raft/storage.hpp"

namespace ome::raft {
namespace {
Entry entry(Term term, unsigned char byte = 0) { return {term, {std::byte{byte}}}; }

Log log_of(std::initializer_list<Term> terms) {
  Log log;
  for (auto t : terms) log.append(entry(t));
  return log;
}

TEST(RaftLog, SentinelAndBounds) {
  Log log;
  EXPECT_EQ(log.last_index(), 0u);
  EXPECT_EQ(log.last_term(), 0u);
  EXPECT_TRUE(log.matches(0, 0));
  EXPECT_FALSE(log.matches(1, 0));
  EXPECT_THROW((void)log.at(1), std::out_of_range);
  log = log_of({1, 1, 2});
  EXPECT_EQ(log.last_index(), 3u);
  EXPECT_EQ(log.last_term(), 2u);
  EXPECT_TRUE(log.matches(2, 1));
  EXPECT_FALSE(log.matches(3, 1));
  EXPECT_FALSE(log.matches(4, 2));
  EXPECT_THROW((void)log.at(0), std::out_of_range);
}

TEST(RaftLog, UpToDateComparesLastTermThenLength) {
  auto log = log_of({1, 2, 2});
  EXPECT_TRUE(log.up_to_date(3, 2));   // identical
  EXPECT_TRUE(log.up_to_date(4, 2));   // longer, same term
  EXPECT_FALSE(log.up_to_date(2, 2));  // shorter, same term
  EXPECT_TRUE(log.up_to_date(1, 3));   // shorter but newer term wins
  EXPECT_FALSE(log.up_to_date(9, 1));  // longer but older term loses
  EXPECT_TRUE(Log{}.up_to_date(0, 0));
}

TEST(RaftLog, TruncateSliceAndTermStart) {
  auto log = log_of({1, 1, 2, 2, 2, 3});
  EXPECT_EQ(log.first_of_term(5), 3u);
  EXPECT_EQ(log.first_of_term(2), 1u);
  EXPECT_EQ(log.first_of_term(6), 6u);
  auto part = log.slice(2, 4);
  ASSERT_EQ(part.size(), 3u);
  EXPECT_EQ(part[0].term, 1u);
  EXPECT_EQ(part[2].term, 2u);
  EXPECT_TRUE(log.slice(7, 6).empty());
  EXPECT_THROW((void)log.slice(3, 7), std::out_of_range);
  log.truncate_after(9);
  EXPECT_EQ(log.last_index(), 6u);
  log.truncate_after(2);
  EXPECT_EQ(log, log_of({1, 1}));
}

TEST(RaftStorage, MemoryStorageReplacesSuffix) {
  MemoryStorage storage;
  EXPECT_EQ(storage.load(), PersistentState{});
  storage.save_vote(3, 1);
  std::vector<Entry> first{entry(1, 1), entry(1, 2), entry(2, 3)};
  storage.save_log(1, first);
  std::vector<Entry> repair{entry(3, 9)};
  storage.save_log(3, repair);
  auto state = storage.load();
  EXPECT_EQ(state.term, 3u);
  EXPECT_EQ(state.voted_for, 1u);
  ASSERT_EQ(state.log.last_index(), 3u);
  EXPECT_EQ(state.log.at(2), entry(1, 2));
  EXPECT_EQ(state.log.at(3), entry(3, 9));
  storage.save_log(2, {});
  EXPECT_EQ(storage.load().log.last_index(), 1u);
  EXPECT_EQ(storage.writes(), 4u);
}
}  // namespace
}  // namespace ome::raft
