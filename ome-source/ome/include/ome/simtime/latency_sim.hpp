#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/simtime/delay.hpp"
#include "ome/simtime/event_queue.hpp"

// P42 latency simulator: one matching engine behind simulated links.
//
//   participant --entry--> [input queue] matcher --response--> owner
//                                               \--feed-------> every subscriber
//
// Every link is a Channel. The matcher is a single server: a request starts
// when it has arrived and the previous one is done, takes a sampled service
// time, and publishes all its events when it finishes. Nothing reads the wall
// clock, so a seed and an input reproduce the same timeline and fills.
namespace ome::simtime {

using ParticipantId = std::uint32_t;

// The links of one participant.
struct Links {
  DelayModel entry{};     // Participant to matcher.
  DelayModel response{};  // Matcher to participant: its own acks, rejects and fills.
  DelayModel feed{};      // Matcher to participant: public market data.
  bool subscribe = true;
};

struct SimConfig {
  std::uint64_t seed = 1;
  DelayModel matching{};  // Service time of one request (fifo is ignored).
  Nanos per_event = 0;    // Extra service time per event a request emits.
  RegimeModel regime{};   // Shared by every link and the matcher when enabled.
  std::size_t capacity = 65536;
};

enum class Route : std::uint8_t { Private, Public };

// One event reaching one participant.
struct Delivery {
  std::uint64_t request{};  // Index of the request that produced it.
  Nanos published{};        // When the matcher finished that request.
  Nanos at{};               // When the participant receives it.
  ParticipantId participant{};
  Route route{};
  Event event;
  bool operator==(const Delivery&) const = default;
};

// The timeline of one request. `request` indexes requests() in send order.
struct RequestRecord {
  ParticipantId participant{};
  Request request;
  Nanos sent{}, arrived{}, started{}, done{};
  std::uint32_t events{};
  bool published{};  // The matcher has finished it and sent its events.
  bool operator==(const RequestRecord&) const = default;
};

class LatencySim;

// What a participant may do while handling a callback. It sees only time and
// what has been delivered to it, never the engine or other queues.
class Context {
 public:
  [[nodiscard]] Nanos now() const { return now_; }
  [[nodiscard]] ParticipantId self() const { return self_; }
  // Hands a request to this participant's entry link now.
  void send(const Request& r);
  // Calls on_wake(tag) at time `at`, which must not be in the past.
  void wake_at(Nanos at, std::uint64_t tag);

 private:
  friend class LatencySim;
  Context(LatencySim& sim, ParticipantId self, Nanos now) : sim_(sim), self_(self), now_(now) {}
  LatencySim& sim_;
  ParticipantId self_;
  Nanos now_;
};

// A simulated trader. Callbacks must not throw.
class Agent {
 public:
  virtual ~Agent() = default;
  // Called at time 0 with tag 0 after attach(), and for every wake_at().
  virtual void on_wake(Context&, std::uint64_t /*tag*/) {}
  virtual void on_delivery(Context&, const Delivery&) {}
};

class LatencySim {
  struct Sink {
    std::vector<Event>* out;
    template <class T>
    void on(const T& e) {
      out->emplace_back(e);
    }
  };
  struct SendItem {
    Request request;
  };
  struct ArriveItem {
    std::uint64_t request;
  };
  struct DoneItem {
    std::uint64_t request;
    std::vector<Event> events;
  };
  struct DeliverItem {
    std::uint64_t delivery;
  };
  struct WakeItem {
    std::uint64_t tag;
  };
  using Item = std::variant<SendItem, ArriveItem, DoneItem, DeliverItem, WakeItem>;
  struct Participant {
    Links links;
    Channel entry, response, feed;
    Agent* agent = nullptr;
  };

 public:
  LatencySim(SimConfig config, const std::vector<Links>& links)
      : config_(std::move(config)),
        regime_(config_.regime, Rng::stream(config_.seed, kRegimeStream)),
        matching_(service_model(config_.matching), Rng::stream(config_.seed, kMatchStream),
                  regime_ptr()),
        engine_(std::make_unique<MatchingEngine<Sink>>(sink_, config_.capacity)) {
    if (!config_.matching.valid() || config_.per_event < 0 || !config_.regime.valid())
      throw std::invalid_argument("invalid simulator configuration");
    participants_.reserve(links.size());
    for (ParticipantId p = 0; p < links.size(); ++p) {
      const auto& l = links[p];
      if (!l.entry.valid() || !l.response.valid() || !l.feed.valid())
        throw std::invalid_argument("invalid link configuration");
      const std::uint64_t base = 16 + 3ULL * p;
      participants_.push_back(Participant{
          l, Channel(l.entry, Rng::stream(config_.seed, base), regime_ptr()),
          Channel(l.response, Rng::stream(config_.seed, base + 1), regime_ptr()),
          Channel(l.feed, Rng::stream(config_.seed, base + 2), regime_ptr())});
    }
  }
  LatencySim(const LatencySim&) = delete;
  LatencySim& operator=(const LatencySim&) = delete;

  [[nodiscard]] std::size_t participants() const { return participants_.size(); }
  [[nodiscard]] Nanos now() const { return now_; }

  // Scripted traffic: participant `p` hands `r` to its entry link at `at`.
  void send(ParticipantId p, Nanos at, const Request& r) {
    check(p);
    if (at < now_) throw std::invalid_argument("cannot send in the past");
    queue_.push(at, Stage::Send, p, SendItem{r});
  }
  // The agent receives its deliveries and is woken at time 0 with tag 0.
  void attach(ParticipantId p, Agent& agent) {
    check(p);
    participants_[p].agent = &agent;
    queue_.push(now_, Stage::Wake, p, WakeItem{0});
  }

  // Processes everything due at or before `until`. Returns the time reached.
  Nanos run(Nanos until = std::numeric_limits<Nanos>::max()) {
    while (!queue_.empty() && queue_.top().time <= until) step();
    return now_;
  }
  // Processes the next scheduled item. Returns false when nothing is left.
  bool step() {
    if (queue_.empty()) return false;
    auto item = queue_.pop();
    now_ = item.key.time;
    std::visit([&](auto& v) { handle(item.key.participant, v); }, item.value);
    return true;
  }

  [[nodiscard]] const std::vector<RequestRecord>& requests() const { return requests_; }
  [[nodiscard]] const std::vector<Delivery>& deliveries() const { return deliveries_; }
  [[nodiscard]] std::size_t max_queue_depth() const { return max_depth_; }
  // Read-only view for checks after a run. Agents never see it.
  [[nodiscard]] const MatchingEngine<Sink>& engine() const { return *engine_; }
  [[nodiscard]] const Regime& regime() const { return regime_; }

 private:
  friend class Context;
  static constexpr std::uint64_t kRegimeStream = 1, kMatchStream = 2;

  static DelayModel service_model(DelayModel m) {
    m.fifo = false;
    return m;
  }
  Regime* regime_ptr() { return config_.regime.enabled() ? &regime_ : nullptr; }
  void check(ParticipantId p) const {
    if (p >= participants_.size()) throw std::out_of_range("unknown participant");
  }

  void handle(ParticipantId p, SendItem& s) {
    const auto index = requests_.size();
    requests_.push_back(RequestRecord{p, s.request, now_, 0, 0, 0, 0, false});
    const auto arrive = participants_[p].entry.deliver(now_);
    requests_[index].arrived = arrive;
    queue_.push(arrive, Stage::Arrive, p, ArriveItem{index});
  }
  void handle(ParticipantId, ArriveItem& a) {
    waiting_.push_back(a.request);
    max_depth_ = std::max(max_depth_, waiting_.size());
    if (!busy_) start_next();
  }
  void start_next() {
    if (waiting_.empty()) return;
    const auto index = waiting_.front();
    waiting_.pop_front();
    auto& record = requests_[index];
    record.started = now_;
    std::vector<Event> events;
    sink_.out = &events;
    engine_->process(record.request);
    sink_.out = nullptr;
    record.events = static_cast<std::uint32_t>(events.size());
    const auto done = matching_.deliver(now_) +
                      config_.per_event * static_cast<Nanos>(events.size());
    record.done = done;
    busy_ = true;
    queue_.push(done, Stage::Done, record.participant, DoneItem{index, std::move(events)});
  }
  void handle(ParticipantId submitter, DoneItem& d) {
    requests_[d.request].published = true;
    for (auto& e : d.events) publish(d.request, submitter, e);
    busy_ = false;
    start_next();
  }
  void publish(std::uint64_t request, ParticipantId submitter, const Event& e) {
    std::visit(
        [&](const auto& v) {
          using T = std::decay_t<decltype(v)>;
          if constexpr (std::is_same_v<T, Accepted>) {
            owners_[v.id] = submitter;
            reply(request, submitter, e);
          } else if constexpr (std::is_same_v<T, Rejected> || std::is_same_v<T, Modified>) {
            reply(request, submitter, e);
          } else if constexpr (std::is_same_v<T, Cancelled>) {
            reply(request, owner(v.id, submitter), e);
          } else if constexpr (std::is_same_v<T, Fill>) {
            const auto maker = owner(v.maker, submitter), taker = owner(v.taker, submitter);
            reply(request, maker, e);
            if (taker != maker) reply(request, taker, e);
            broadcast(request, e);
          } else {
            broadcast(request, e);
          }
        },
        e);
  }
  ParticipantId owner(OrderId id, ParticipantId fallback) const {
    const auto it = owners_.find(id);
    return it == owners_.end() ? fallback : it->second;
  }
  void reply(std::uint64_t request, ParticipantId p, const Event& e) {
    deliver(request, p, Route::Private, participants_[p].response.deliver(now_), e);
  }
  void broadcast(std::uint64_t request, const Event& e) {
    for (ParticipantId p = 0; p < participants_.size(); ++p)
      if (participants_[p].links.subscribe)
        deliver(request, p, Route::Public, participants_[p].feed.deliver(now_), e);
  }
  void deliver(std::uint64_t request, ParticipantId p, Route route, Nanos at, const Event& e) {
    const auto index = deliveries_.size();
    deliveries_.push_back(Delivery{request, now_, at, p, route, e});
    queue_.push(at, Stage::Deliver, p, DeliverItem{index});
  }
  void handle(ParticipantId p, DeliverItem& d) {
    if (auto* agent = participants_[p].agent) {
      Context ctx(*this, p, now_);
      agent->on_delivery(ctx, deliveries_[d.delivery]);
    }
  }
  void handle(ParticipantId p, WakeItem& w) {
    if (auto* agent = participants_[p].agent) {
      Context ctx(*this, p, now_);
      agent->on_wake(ctx, w.tag);
    }
  }

  SimConfig config_;
  Regime regime_;
  Channel matching_;
  std::vector<Participant> participants_;
  Sink sink_{nullptr};
  std::unique_ptr<MatchingEngine<Sink>> engine_;
  EventQueue<Item> queue_;
  std::deque<std::uint64_t> waiting_;
  std::vector<RequestRecord> requests_;
  std::vector<Delivery> deliveries_;
  std::unordered_map<OrderId, ParticipantId> owners_;
  std::size_t max_depth_ = 0;
  bool busy_ = false;
  Nanos now_ = 0;
};

inline void Context::send(const Request& r) {
  sim_.queue_.push(now_, Stage::Send, self_, LatencySim::SendItem{r});
}
inline void Context::wake_at(Nanos at, std::uint64_t tag) {
  if (at < now_) throw std::invalid_argument("cannot wake in the past");
  sim_.queue_.push(at, Stage::Wake, self_, LatencySim::WakeItem{tag});
}

}  // namespace ome::simtime
