#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <memory>
#include <thread>
#include <unordered_map>

#include "ome/concurrency/spsc_queue.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/core/matching_engine.hpp"
#include "ome/core/state_digest.hpp"
#include "ome/persist/journal.hpp"
#include "ome/persist/snapshot.hpp"
#include "ome/persist/state_log.hpp"
#include "ome/protocol/codec.hpp"
#include "ome/risk/risk_book.hpp"
#include "ome/sched/wait.hpp"

namespace ome::net {
constexpr std::size_t kBatch = 64;
struct Job {
  std::uint64_t seq{};
  Request request{};
  std::size_t shard{};
  std::vector<Event> events;
  std::vector<Bytes> output;
  risk::Hold hold;
  void reset(std::uint64_t n, const Request& r) {
    seq = n;
    request = r;
    events.clear();
    output.clear();
    hold = {};
  }
};
struct Sink {
  std::vector<Event>* events = nullptr;
  template <class T>
  void on(const T& e) {
    events->emplace_back(e);
  }
};

// Queue capacity bounds the whole batch. The gateway never reuses its job
// storage until every shard has finished and all accepted inputs are durable.
struct Shard {
  Sink sink;
  MatchingEngine<Sink> engine{sink};
  SpscQueue<Job*> input{kBatch}, output{kBatch};
  // How this worker idles, and the writer's waiter that it notifies after
  // each result. Both are set before the worker starts and outlive it.
  Waiter* input_wait = nullptr;
  Waiter* results_wait = nullptr;
  std::jthread worker;

  void work(const std::stop_token& stop, unsigned cpu) {
    pin_thread(cpu);
    std::stop_callback wake(stop, [this] { input_wait->notify(); });
    for (;;) {
      Job* job = nullptr;
      input_wait->wait([&] { return input.pop(job) || stop.stop_requested(); });
      if (!job) return;
      sink.events = &job->events;
      if (job->events.empty()) engine.process(job->request);
      while (!output.push(job)) spin_pause();
      results_wait->notify();
    }
  }
};

struct Batch {
  std::span<Job> jobs;
  std::exception_ptr failure;
  std::atomic<bool> done{false};
};

// Hands batches to the journal and publishing stages. Their wait policy is
// separate from the matchers': blocking (the default) keeps these
// comparatively expensive stages from stealing time from busy matchers.
struct Mailbox {
  explicit Mailbox(WaitPolicy policy) : waiter(policy) {}
  SpscQueue<Batch*> queue{2};
  Waiter waiter;
  void post(Batch* batch) {
    while (!queue.push(batch)) spin_pause();
    waiter.notify();
  }
  Batch* take() {
    Batch* batch = nullptr;
    waiter.wait([&] { return queue.pop(batch); });
    return batch;
  }
};

// The original stages used semaphores: block at once.
inline constexpr WaitPolicy kBlockingStages{WaitKind::Block, 0, {}};

class Pipeline {
  struct Owner {
    std::uint64_t session;
    Symbol symbol;
    Account account;
    Quantity qty;
  };

 public:
  // `checksum_every` > 0 also records the state checksum (P45) in
  // `path`.state after the first batch that ends at or past each multiple of
  // that many journal records. A clean checkpoint always records one.
  Pipeline(unsigned count, const std::filesystem::path& path,
           const std::array<Allocation, kMaxSymbol>& allocation = {}, WaitPolicy wait = {},
           WaitPolicy stages = kBlockingStages, const RiskLimits& limits = {},
           std::uint64_t checksum_every = 0)
      : results_wait_(wait),
        done_wait_(stages),
        journal_(path),
        snapshot_(path.string() + ".snapshot"),
        states_(path.string() + ".state", allocation),
        checksum_every_(checksum_every),
        to_journal_(stages),
        to_publish_(stages) {
    risk_.set_limits(limits);
    if (count == 0 || count > kMaxSymbol) throw std::invalid_argument("invalid shard count");
    for (unsigned i = 0; i < count; ++i) {
      input_waits_.push_back(std::make_unique<Waiter>(wait));
      shards_.push_back(std::make_unique<Shard>());
      shards_.back()->input_wait = input_waits_.back().get();
      shards_.back()->results_wait = &results_wait_;
      for (Symbol s = 1; s <= kMaxSymbol; ++s)
        if (!shards_.back()->engine.set_allocation(s, allocation[s - 1]))
          throw std::invalid_argument("invalid allocation policy");
    }
    restore();
    schedule_checksum();
    for (unsigned i = 0; i < count; ++i) {
      auto* shard = shards_[i].get();
      shard->worker =
          std::jthread([shard, i](const std::stop_token& stop) { shard->work(stop, i); });
    }
    publisher_ = std::jthread([this](const std::stop_token& stop) {
      std::stop_callback wake(stop, [this] { to_publish_.post(nullptr); });
      while (auto* batch = to_publish_.take()) {
        try {
          for (auto& job : batch->jobs) {
            for (const auto& event : job.events)
              job.output.push_back(encode(frame_of(job.seq, event)));
            job.output.push_back(encode({job.seq, Heartbeat{}}));
          }
        } catch (...) {
          batch->failure = std::current_exception();
        }
        // The gateway may free the batch as soon as it sees `done`.
        batch->done.store(true, std::memory_order_release);
        done_wait_.notify();
      }
    });
    writer_ = std::jthread([this](const std::stop_token& stop) {
      std::stop_callback wake(stop, [this] { to_journal_.post(nullptr); });
      while (auto* batch = to_journal_.take()) {
        for (auto& job : batch->jobs) {
          Job* result = nullptr;
          auto& output = shards_[job.shard]->output;
          results_wait_.wait([&] { return output.pop(result); });
          if (result != &job) std::terminate();
        }
        try {
          for (auto& job : batch->jobs) {
            if (!std::holds_alternative<Rejected>(job.events.at(0)))
              journal_.append(encode(frame_of(journal_.size() + 1, job.request)));
          }
          journal_.flush();
        } catch (...) {
          batch->failure = std::current_exception();
        }
        to_publish_.post(batch);
      }
    });
  }

  void execute(std::span<Job> jobs, std::uint64_t session) {
    if (jobs.size() > kBatch) throw std::length_error("batch exceeds queue capacity");
    while (!jobs.empty()) {
      std::size_t n = 0;
      for (auto& job : jobs) {
        job.shard = route(job.request);
        // A cross-shard ID may be freed by a preceding fill, cancellation or
        // replacement. Commit that prefix before deciding whether to accept.
        if (auto* add = std::get_if<NewOrder>(&job.request)) {
          auto it = owners_.find(add->id);
          const bool duplicate =
              it != owners_.end() && it->second.symbol % shards_.size() != job.shard;
          if (n && (duplicate || crosses(jobs.first(n), *add, job.shard))) break;
          if (duplicate && add->symbol > 0 && add->symbol <= kMaxSymbol && add->qty &&
              valid_iceberg(*add) &&
              (add->type == OrderType::Market || (add->price > 0 && add->price <= kMaxPrice)))
            job.events.emplace_back(Rejected{add->id, add->symbol, Reason::Duplicate});
        }
        // Pre-trade risk runs here, on the one gateway thread, so a batch
        // split across shards cannot exceed an account's limits.
        if (job.events.empty()) {
          if (auto why = risk_.check(job.request, job.hold)) {
            std::visit(
                [&](const auto& r) {
                  if constexpr (requires { r.id; })
                    job.events.emplace_back(Rejected{r.id, r.symbol, *why});
                },
                job.request);
          }
        }
        ++n;
      }
      Batch batch{jobs.first(n), {}};
      std::uint32_t touched = 0;
      for (auto& job : batch.jobs) {
        while (!shards_[job.shard]->input.push(&job)) spin_pause();
        touched |= 1U << job.shard;
      }
      for (std::size_t i = 0; i < shards_.size(); ++i)
        if (touched & (1U << i)) shards_[i]->input_wait->notify();
      to_journal_.post(&batch);
      done_wait_.wait([&] { return batch.done.load(std::memory_order_acquire); });
      if (batch.failure) std::rethrow_exception(batch.failure);
      for (const auto& job : batch.jobs) track(job, session);
      jobs = jobs.subspan(n);
    }
    if (checksum_every_ && journal_.size() >= next_checksum_) {
      states_.append({journal_.size(), checksum()});
      schedule_checksum();
    }
  }
  void disconnect(std::uint64_t session) {
    std::vector<CancelOrder> cancels;
    for (auto& [id, owner] : owners_)
      if (owner.session == session) cancels.push_back({id, owner.symbol, owner.account});
    std::array<Job, kBatch> jobs;
    for (std::size_t i = 0; i < cancels.size(); i += kBatch) {
      auto count = std::min(kBatch, cancels.size() - i);
      for (std::size_t j = 0; j < count; ++j) jobs[j].reset(0, cancels[i + j]);
      execute(std::span(jobs).first(count), session);
    }
  }
  // Symbols in a call phase come first as SetPhase records, so their crossed
  // resting orders are restored into an auction, not a continuous book.
  void checkpoint() {
    std::vector<Bytes> records;
    for (Symbol s = 1; s <= kMaxSymbol; ++s)
      if (shards_[route(s)]->engine.phase(s) == Phase::Auction)
        records.push_back(encode({records.size() + 1, SetPhase{s, Phase::Auction, 0}}));
    for (auto& shard : shards_)
      for (auto order : shard->engine.snapshot())
        records.push_back(encode({records.size() + 1, order}));
    for (const auto& position : risk_.positions())
      records.push_back(encode({records.size() + 1, position}));
    save_snapshot(snapshot_, journal_.size(), records);
    states_.append({journal_.size(), checksum()});
  }
  // Canonical state of every shard together; independent of the shard count.
  // Call only between batches, like checkpoint().
  [[nodiscard]] std::uint64_t checksum() const {
    std::vector<RestingOrder> resting;
    for (const auto& shard : shards_) {
      const auto orders = shard->engine.snapshot();
      resting.insert(resting.end(), orders.begin(), orders.end());
    }
    SymbolStates symbols{};
    for (Symbol s = 1; s <= kMaxSymbol; ++s) {
      const auto& engine = shards_[route(s)]->engine;
      symbols[s - 1] = {engine.phase(s), engine.allocation(s)};
    }
    return ome::checksum(canonical(resting, symbols));
  }
  [[nodiscard]] std::uint64_t journal_size() const { return journal_.size(); }

 private:
  std::size_t route(const Request& request) const {
    return route(std::visit([](const auto& r) { return r.symbol; }, request));
  }
  std::size_t route(Symbol symbol) const { return symbol % shards_.size(); }
  static bool crosses(std::span<Job> jobs, const NewOrder& add, std::size_t shard) {
    for (const auto& previous : jobs) {
      const auto* p = std::get_if<NewOrder>(&previous.request);
      if (p && p->id == add.id && previous.shard != shard) return true;
    }
    return false;
  }
  void track(const Job& job, std::uint64_t session) {
    risk_.settle(job.request, job.hold, job.events);
    for (const auto& event : job.events) {
      if (auto* e = std::get_if<Accepted>(&event)) {
        const auto& order = std::get<NewOrder>(job.request);
        owners_[e->id] = {session, e->symbol, order.account, order.qty};
      } else if (auto* e = std::get_if<Modified>(&event))
        owners_.at(e->id).qty = e->qty;
      else if (auto* e = std::get_if<Cancelled>(&event))
        owners_.erase(e->id);
      else if (auto* e = std::get_if<Fill>(&event)) {
        for (auto id : {e->maker, e->taker}) {
          auto& qty = owners_.at(id).qty;
          qty -= e->qty;
          if (!qty) owners_.erase(id);
        }
      }
    }
  }
  void schedule_checksum() {
    if (checksum_every_) next_checksum_ = (journal_.size() / checksum_every_ + 1) * checksum_every_;
  }
  // Every recorded checkpoint at or after the snapshot is recomputed while
  // recovery passes it, so a restore or replay that reaches a different state
  // stops startup at the first checkpoint that disagrees.
  void verify(std::uint64_t seq, std::span<const StateRecord>& pending) const {
    while (!pending.empty() && pending.front().seq < seq) pending = pending.subspan(1);
    if (pending.empty() || pending.front().seq != seq) return;
    if (checksum() != pending.front().checksum)
      throw std::runtime_error("state checksum mismatch after recovery at journal record " +
                               std::to_string(seq));
    pending = pending.subspan(1);
  }
  void restore() {
    std::span<const StateRecord> pending = states_.log().records;
    if (!pending.empty() && pending.back().seq > journal_.size())
      throw std::runtime_error("state log is ahead of the journal");
    Job job;
    std::uint64_t offset = 0;
    std::uint64_t expected_seq = 0;
    // Snapshots hold RestingOrder records, which keep an iceberg's visible and
    // hidden quantities, after a SetPhase record for each symbol in a call
    // phase, and Position records carry each account's net units. Snapshots
    // written before icebergs hold NewOrder records, which replay as ordinary
    // requests.
    auto apply = [&](const Bytes& bytes, bool snapshot) {
      auto frame = decode(bytes);
      if (!frame || frame->seq != ++expected_seq)
        throw std::runtime_error("invalid recovery record");
      const auto* resting = std::get_if<RestingOrder>(&frame->message);
      if (resting && snapshot) {
        const auto& order = resting->order;
        if (owners_.contains(order.id)) throw std::runtime_error("duplicate recovery id");
        if (!shards_[route(order.symbol)]->engine.restore(*resting))
          throw std::runtime_error("inconsistent recovery record");
        owners_[order.id] = {0, order.symbol, order.account, order.qty};
        if (!risk_.restore(order)) throw std::runtime_error("inconsistent recovery record");
        return;
      }
      if (const auto* position = std::get_if<Position>(&frame->message); position && snapshot) {
        risk_.restore(*position);
        return;
      }
      const auto* phase = std::get_if<SetPhase>(&frame->message);
      if (!request_of(*frame) ||
          (snapshot && !std::holds_alternative<NewOrder>(frame->message) &&
           !(phase && phase->phase == Phase::Auction)))
        throw std::runtime_error("invalid recovery record");
      job.reset(frame->seq, *request_of(*frame));
      if (auto* add = std::get_if<NewOrder>(&job.request); add && owners_.contains(add->id))
        throw std::runtime_error("duplicate recovery id");
      risk_.admit(job.request, job.hold);
      auto& shard = *shards_[route(job.request)];
      shard.sink.events = &job.events;
      shard.engine.process(job.request);
      if (std::holds_alternative<Rejected>(job.events.at(0)))
        throw std::runtime_error("inconsistent recovery record");
      track(job, 0);
    };
    if (auto snapshot = load_snapshot<Bytes>(snapshot_)) {
      offset = snapshot->first;
      if (offset > journal_.size()) throw std::runtime_error("snapshot newer than journal");
      for (auto& record : snapshot->second) apply(record, true);
    }
    expected_seq = offset;
    verify(offset, pending);
    journal_.read(offset, [&](const Bytes& bytes) {
      apply(bytes, false);
      verify(expected_seq, pending);
    });
  }
  // Waiters are declared first so they outlive the threads that use them.
  Waiter results_wait_, done_wait_;
  std::vector<std::unique_ptr<Waiter>> input_waits_;
  std::vector<std::unique_ptr<Shard>> shards_;
  std::unordered_map<OrderId, Owner> owners_;
  risk::RiskBook risk_;
  Journal<Bytes> journal_;
  std::filesystem::path snapshot_;
  StateLogWriter states_;
  std::uint64_t checksum_every_, next_checksum_ = 0;
  Mailbox to_journal_, to_publish_;
  std::jthread publisher_, writer_;
};
}  // namespace ome::net
