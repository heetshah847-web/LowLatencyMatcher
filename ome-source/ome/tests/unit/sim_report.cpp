#include <gtest/gtest.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <vector>

#include "ome/sim/report.hpp"

namespace ome::sim {
namespace {

MakerScenario small() {
  MakerScenario s;
  s.periods = {{Regime::Balanced, 200}, {Regime::Selling, 300}};
  s.flow.take_percent = 40;
  s.flow.bias_percent = 90;
  s.quote.limit = 30;
  s.quote.skew = 30;
  s.fees = {-1, 3};
  return s;
}

TEST(Report, FormatsMoneyInTicks) {
  EXPECT_EQ(format_money(0), "0.00");
  EXPECT_EQ(format_money(5), "0.05");
  EXPECT_EQ(format_money(-5), "-0.05");
  EXPECT_EQ(format_money(1250), "12.50");
  EXPECT_EQ(format_money(-123456), "-1234.56");
  EXPECT_EQ(format_money(std::numeric_limits<Money>::min()), "-92233720368547758.08");
}

// A pinned run: any change to the flow, the strategy, matching or valuation
// shows up here. Regenerate deliberately when one of them changes.
TEST(Report, GoldenTable) {
  const auto table = format_table(rows(simulate(small())));
  EXPECT_EQ(table,
            "period     requests  fills  bought    sold    inv     inv range     spread      fees  "
            "       pnl     cum pnl   1-sided\n"
            "balanced       1160    251     928     913     15      [-30,30]    5028.50    -18.41  "
            "   2991.91     2991.91        20\n"
            "selling        1542    175     543     528     30       [-2,30]    2396.00    -10.71  "
            "    102.21     3094.12        24\n"
            "total          2702    426    1471    1441     30      [-30,30]    7424.50    -29.12  "
            "   3094.12     3094.12        44\n");
}

// The replay of a recorded run prints the same table as the run itself.
TEST(Report, ReplayPrintsTheLiveTable) {
  const auto s = small();
  std::vector<Request> stream;
  const auto live = simulate(s, [&](const Request& r) { stream.push_back(r); });
  std::vector<std::uint64_t> at;
  std::vector<std::string> labels;
  for (const auto& c : live.checkpoints) {
    at.push_back(c.requests);
    labels.emplace_back(name(c.period.regime));
  }
  AccountReplay account(s.flow.symbol, s.bot, s.fees, s.quote.start);
  std::size_t i = 0;
  auto result = replay(account, 1 << 16, at, [&]() -> std::optional<Request> {
    if (i == stream.size()) return std::nullopt;
    return stream[i++];
  });
  result.points.pop_back();  // The end of stream, after the withdrawal.
  EXPECT_EQ(format_table(rows(result, labels)), format_table(rows(live)));
  EXPECT_EQ(rows(result).front().label, "to 1160");
}

TEST(Report, EmptyTableHasOnlyAHeader) {
  const auto table = format_table({});
  EXPECT_EQ(std::count(table.begin(), table.end(), '\n'), 1);
}

}  // namespace
}  // namespace ome::sim
