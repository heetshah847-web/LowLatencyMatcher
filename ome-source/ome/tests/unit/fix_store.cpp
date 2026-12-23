#include <gtest/gtest.h>

#include <fstream>
#include <random>

#include "ome/protocol/fix_store.hpp"

namespace ome::fix {
namespace {
using namespace std::chrono_literals;
namespace fs = std::filesystem;

struct TempDir {
  fs::path path = fs::temp_directory_path() /
                  ("ome_fix_store_" + std::to_string(std::random_device{}()));
  TempDir() { fs::create_directories(path); }
  ~TempDir() { fs::remove_all(path); }
};

TEST(FixStore, StartsAtOne) {
  TempDir dir;
  FileStore store(dir.path / "s" / "CLIENT.log");  // Creates missing folders.
  EXPECT_EQ(store.next_in(), 1u);
  EXPECT_EQ(store.next_out(), 1u);
  EXPECT_TRUE(store.load(1, 100).empty());
}

TEST(FixStore, ReopenRestoresSequenceNumbersAndMessages) {
  TempDir dir;
  const auto file = dir.path / "CLIENT.log";
  {
    FileStore store(file);
    store.set_next_in(5);
    store.save(1, "first\x01message");
    store.save(2, std::string("with\nnewline", 12));
    store.set_next_out(3);
    store.set_next_in(7);
  }
  FileStore store(file);
  EXPECT_EQ(store.next_in(), 7u);
  EXPECT_EQ(store.next_out(), 3u);
  auto all = store.load(1, 10);
  ASSERT_EQ(all.size(), 2u);
  EXPECT_EQ(all[0].second, "first\x01message");
  EXPECT_EQ(all[1].second, std::string("with\nnewline", 12));
  EXPECT_EQ(store.load(2, 2).size(), 1u);
}

TEST(FixStore, TornTailIsDroppedAndTheLogStaysAppendable) {
  TempDir dir;
  const auto file = dir.path / "CLIENT.log";
  {
    FileStore store(file);
    store.set_next_out(4);
    store.save(3, "kept");
  }
  const auto good_size = fs::file_size(file);
  for (std::string tail : {"O 9", "M 4 10\nabc", "M 4 2\nabX", "Z 1\n", "M 4\n\n", "garbage"}) {
    {
      std::ofstream out(file, std::ios::app | std::ios::binary);
      out << tail;
    }
    {
      FileStore store(file);
      EXPECT_EQ(store.next_out(), 4u) << tail;
      EXPECT_EQ(store.load(1, 10).size(), 1u) << tail;
      EXPECT_EQ(fs::file_size(file), good_size) << tail;
    }
  }
  {
    FileStore store(file);
    store.set_next_out(5);
  }
  EXPECT_EQ(FileStore(file).next_out(), 5u);
}

TEST(FixStore, ResetTruncates) {
  TempDir dir;
  const auto file = dir.path / "CLIENT.log";
  {
    FileStore store(file);
    store.set_next_in(9);
    store.save(1, "x");
    store.reset();
    EXPECT_EQ(store.next_in(), 1u);
    EXPECT_TRUE(store.load(1, 10).empty());
    store.set_next_out(2);
  }
  FileStore store(file);
  EXPECT_EQ(store.next_in(), 1u);
  EXPECT_EQ(store.next_out(), 2u);
  EXPECT_TRUE(store.load(1, 10).empty());
}

// A gateway restart in the middle of a session: the new process continues the
// numbering and can still resend what the old one sent.
TEST(FixStore, SessionSurvivesAGatewayRestart) {
  TempDir dir;
  const auto file = dir.path / "CLIENT.log";
  const Session::Steady t0{};
  auto wall = [] { return std::chrono::sys_days{std::chrono::year{2026} / 12 / 23} + 10h; };
  auto client = [](std::string_view type, std::uint64_t seq) {
    Message m(type);
    m.set(tag::SenderCompID, "CLIENT").set(tag::TargetCompID, "OME").set(tag::MsgSeqNum, seq);
    return m.set(tag::SendingTime, "20261223-10:00:00.000");
  };
  {
    Session s(SessionConfig{"OME", "CLIENT"}, std::make_unique<FileStore>(file), wall);
    s.on_message(client(msg::Logon, 1).set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30), t0);
    s.send(Message(msg::ExecutionReport).set(tag::ClOrdID, "a1"), t0);  // 2
    s.on_message(client(msg::Heartbeat, 2), t0);
  }
  Session s(SessionConfig{"OME", "CLIENT"}, std::make_unique<FileStore>(file), wall);
  EXPECT_FALSE(s.logged_on());
  EXPECT_EQ(s.next_in(), 3u);
  EXPECT_EQ(s.next_out(), 3u);
  auto logon = s.on_message(
      client(msg::Logon, 3).set(tag::EncryptMethod, 0).set(tag::HeartBtInt, 30), t0);
  ASSERT_EQ(logon.out.size(), 1u);
  EXPECT_EQ(parse(logon.out[0]).message.get(tag::MsgSeqNum), "3");
  auto resent =
      s.on_message(client(msg::ResendRequest, 4).set(tag::BeginSeqNo, 1).set(tag::EndSeqNo, 0),
                   t0);
  ASSERT_EQ(resent.out.size(), 3u);  // Gap fill 1, report 2, gap fill 3.
  auto report = parse(resent.out[1]).message;
  EXPECT_EQ(report.get(tag::ClOrdID), "a1");
  EXPECT_EQ(report.get(tag::PossDupFlag), "Y");
}
}  // namespace
}  // namespace ome::fix

namespace ome::fix {
namespace {
TEST(FixRecordLog, ReplaysCompleteRecordsAndTruncatesTheRest) {
  TempDir dir;
  const auto file = dir.path / "router.log";
  {
    RecordLog log(file, [](std::string_view) { return true; });
    log.append("U A a1");
    log.append("N 7");
  }
  {
    std::ofstream out(file, std::ios::app | std::ios::binary);
    out << "U A a2";  // Torn: no newline.
  }
  std::vector<std::string> seen;
  {
    RecordLog log(file, [&](std::string_view r) {
      seen.emplace_back(r);
      return true;
    });
    log.append("U A a3");
  }
  EXPECT_EQ(seen, (std::vector<std::string>{"U A a1", "N 7"}));
  seen.clear();
  // A refused record also ends the log.
  RecordLog log(file, [&](std::string_view r) {
    seen.emplace_back(r);
    return r != "N 7";
  });
  EXPECT_EQ(seen, (std::vector<std::string>{"U A a1", "N 7"}));
  EXPECT_EQ(fs::file_size(file), std::string("U A a1\n").size());
}
}  // namespace
}  // namespace ome::fix
