#pragma once
#include <cstdint>
#include <memory>
#include <vector>

#include "ome/simtime/momentum.hpp"
#include "ome/simtime/trace.hpp"
#include "ome/simtime/trend_market.hpp"

// A complete P40 run: a quoting market maker, noise takers and one momentum
// bot on a trending synthetic market, each behind its own links.
namespace ome::simtime {

struct MomentumScenario {
  std::uint64_t seed = 1;         // Links, regime and matcher.
  std::uint64_t market_seed = 1;  // Fair value and noise flow.
  Nanos duration = 200'000'000;
  int takers = 2;
  DelayModel market_link = DelayModel{.base = 2000, .jitter = 1000};
  DelayModel bot_entry = DelayModel{.base = 5000, .jitter = 2000};
  DelayModel bot_feed = DelayModel{.base = 5000, .jitter = 2000};
  DelayModel bot_response = DelayModel{.base = 5000, .jitter = 2000};
  DelayModel matching = DelayModel{.base = 300, .jitter = 200};
  RegimeModel regime{};
  FairValue::Config fair{};
  MomentumConfig bot{.account = 1,
                     .lookback = 1'000'000,
                     .threshold = 3,
                     .poll = 100'000,
                     .cooldown = 500'000,
                     .clip = 5,
                     .max_position = 50,
                     .slippage = 2,
                     .fees = FeeSchedule{.maker_bps = -1, .taker_bps = 2}};

  struct Result {
    std::unique_ptr<FairValue> fair;
    std::unique_ptr<LatencySim> sim;
    std::unique_ptr<QuotingAgent> maker;
    std::vector<std::unique_ptr<NoiseTaker>> noise;
    std::unique_ptr<MomentumBot> bot;
    // Final mark: the fair value at the end of the run.
    [[nodiscard]] Price mark() const { return fair->value(sim->now()); }
    [[nodiscard]] std::uint64_t fingerprint() const { return simtime::fingerprint(*sim); }
  };

  // Participant 0 is the bot, 1 the market maker, 2.. the noise takers.
  [[nodiscard]] Result run() const {
    Result r;
    auto fair_config = fair;
    fair_config.seed = market_seed;
    r.fair = std::make_unique<FairValue>(fair_config);
    const Links market{.entry = market_link, .response = market_link, .feed = market_link,
                       .subscribe = false};
    std::vector<Links> links{Links{.entry = bot_entry, .response = bot_response, .feed = bot_feed}};
    links.push_back(market);
    for (int i = 0; i < takers; ++i) links.push_back(market);
    r.sim = std::make_unique<LatencySim>(
        SimConfig{.seed = seed, .matching = matching, .per_event = 10, .regime = regime}, links);
    auto bot_config = bot;
    bot_config.stop = duration;
    r.bot = std::make_unique<MomentumBot>(bot_config);
    r.sim->attach(0, *r.bot);
    r.maker = std::make_unique<QuotingAgent>(QuotingAgent::Config{.stop = duration}, *r.fair);
    r.sim->attach(1, *r.maker);
    for (int i = 0; i < takers; ++i) {
      r.noise.push_back(std::make_unique<NoiseTaker>(
          NoiseTaker::Config{.seed = market_seed * 1000 + static_cast<std::uint64_t>(i),
                             .account = 200 + static_cast<Account>(i),
                             .stop = duration,
                             .first_id = (1ULL << 52) + (static_cast<OrderId>(i) << 40)},
          *r.fair));
      r.sim->attach(static_cast<ParticipantId>(2 + i), *r.noise.back());
    }
    r.sim->run();
    return r;
  }
};

}  // namespace ome::simtime
