// P30: the cost of speaking FIX instead of the fixed 64-byte binary protocol.
// Same NewOrder through both codecs, plus an ExecutionReport and the full
// gateway translation (parse, route, report, serialize) with a stub engine.
#include <benchmark/benchmark.h>

#include "ome/protocol/codec.hpp"
#include "ome/protocol/fix_orders.hpp"
#include "ome/protocol/fix_session.hpp"

namespace {
using namespace ome;

const NewOrder kOrder{123456789, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 1000, 5, 7};

fix::Message fix_order(std::uint64_t seq, std::string_view clordid = "ord-123456789") {
  fix::Message m(fix::msg::NewOrderSingle);
  m.set(fix::tag::SenderCompID, "CLIENT").set(fix::tag::TargetCompID, "OME");
  m.set(fix::tag::MsgSeqNum, seq).set(fix::tag::SendingTime, "20261223-10:00:00.000");
  m.set(fix::tag::ClOrdID, clordid).set(fix::tag::Symbol, 1).set(fix::tag::Side, '1');
  m.set(fix::tag::OrderQty, 5).set(fix::tag::OrdType, '2').set(fix::tag::Price, 1000);
  return m.set(fix::tag::TimeInForce, '1').set(fix::tag::Account, 7);
}

void BM_BinaryEncodeNewOrder(benchmark::State& state) {
  std::uint64_t seq = 0;
  for (auto _ : state) {
    auto bytes = encode(Frame{++seq, kOrder});
    benchmark::DoNotOptimize(bytes);
  }
  state.counters["bytes"] = sizeof(Bytes);
}
BENCHMARK(BM_BinaryEncodeNewOrder);

void BM_BinaryDecodeNewOrder(benchmark::State& state) {
  const auto bytes = encode(Frame{1, kOrder});
  for (auto _ : state) {
    auto frame = decode(bytes);
    benchmark::DoNotOptimize(frame);
  }
}
BENCHMARK(BM_BinaryDecodeNewOrder);

void BM_FixSerializeNewOrder(benchmark::State& state) {
  auto m = fix_order(1);
  std::size_t size = 0;
  for (auto _ : state) {
    auto wire = fix::serialize(m);
    size = wire.size();
    benchmark::DoNotOptimize(wire);
  }
  state.counters["bytes"] = static_cast<double>(size);
}
BENCHMARK(BM_FixSerializeNewOrder);

// Building the message from engine types too: what a FIX client library does.
void BM_FixBuildAndSerializeNewOrder(benchmark::State& state) {
  std::uint64_t seq = 0;
  for (auto _ : state) {
    auto wire = fix::serialize(fix_order(++seq));
    benchmark::DoNotOptimize(wire);
  }
}
BENCHMARK(BM_FixBuildAndSerializeNewOrder);

void BM_FixParseNewOrder(benchmark::State& state) {
  const auto wire = fix::serialize(fix_order(1));
  for (auto _ : state) {
    auto parsed = fix::parse(wire);
    benchmark::DoNotOptimize(parsed);
  }
}
BENCHMARK(BM_FixParseNewOrder);

void BM_FixParseExecutionReport(benchmark::State& state) {
  fix::Message m(fix::msg::ExecutionReport);
  m.set(fix::tag::SenderCompID, "OME").set(fix::tag::TargetCompID, "CLIENT");
  m.set(fix::tag::MsgSeqNum, 42).set(fix::tag::SendingTime, "20261223-10:00:00.000");
  m.set(fix::tag::OrderID, 1099511627776ULL).set(fix::tag::ClOrdID, "ord-123456789");
  m.set(fix::tag::ExecID, "E1766484000000-17").set(fix::tag::ExecType, 'F');
  m.set(fix::tag::OrdStatus, '1').set(fix::tag::Symbol, 1).set(fix::tag::Side, '1');
  m.set(fix::tag::OrderQty, 10).set(fix::tag::Price, 1000).set(fix::tag::LeavesQty, 6);
  m.set(fix::tag::CumQty, 4).set(fix::tag::AvgPx, 1000).set(fix::tag::Account, 7);
  m.set(fix::tag::LastQty, 4).set(fix::tag::LastPx, 1000);
  const auto wire = fix::serialize(m);
  for (auto _ : state) {
    auto parsed = fix::parse(wire);
    benchmark::DoNotOptimize(parsed);
  }
  state.counters["bytes"] = static_cast<double>(wire.size());
}
BENCHMARK(BM_FixParseExecutionReport);

// Gateway work per order, minus the network and the engine: parse, session
// sequencing, translation, one Accepted report built, numbered and serialized.
void BM_FixGatewayNewOrder(benchmark::State& state) {
  fix::Session session(fix::SessionConfig{"OME", "CLIENT"});
  const fix::Session::Steady now{};
  fix::Message logon(fix::msg::Logon);
  logon.set(fix::tag::SenderCompID, "CLIENT").set(fix::tag::TargetCompID, "OME");
  logon.set(fix::tag::MsgSeqNum, 1).set(fix::tag::EncryptMethod, 0);
  logon.set(fix::tag::HeartBtInt, 30);
  session.on_message(logon, now);
  fix::OrderRouter router([](const Request& r) {
    return std::vector<Event>{Accepted{std::get<NewOrder>(r).id, 1}};
  });
  std::uint64_t seq = 2;
  std::vector<std::string> wires;
  for (int i = 0; i < 1 << 16; ++i)
    wires.push_back(fix::serialize(fix_order(seq + i, "c" + std::to_string(i))));
  std::size_t i = 0;
  for (auto _ : state) {
    if (i == wires.size()) {
      state.PauseTiming();
      // Fresh session numbers and ClOrdIDs for the next lap.
      for (auto& w : wires) {
        auto m = fix::parse(w).message;
        m.set(fix::tag::MsgSeqNum, seq + wires.size());
        m.set(fix::tag::ClOrdID, "x" + std::to_string(seq));
        ++seq;
        w = fix::serialize(m);
      }
      i = 0;
      state.ResumeTiming();
    }
    auto parsed = fix::parse(wires[i++]);
    auto result = session.on_message(parsed.message, now);
    for (const auto& app : result.app)
      for (auto& out : router.on_message("CLIENT", app)) {
        auto wire = session.send(std::move(out.message), now);
        benchmark::DoNotOptimize(wire);
      }
  }
}
BENCHMARK(BM_FixGatewayNewOrder);
}  // namespace
