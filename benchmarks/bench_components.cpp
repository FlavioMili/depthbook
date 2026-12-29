// Component microbenchmarks (Google Benchmark). Pin to one performance core:
//   taskset -c 2 ./build/depthbook_bench --benchmark_repetitions=5
//   --benchmark_report_aggregates_only
#include <benchmark/benchmark.h>

#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bench_common.hpp"
#include "book/block_side.hpp"
#include "book/ladder_side.hpp"
#include "book/map_side.hpp"
#include "depth_parser.hpp"
#include "fixed_point.hpp"
#include "order_book.hpp"
#include "synthetic.hpp"
#include "types.hpp"

using namespace depthbook;

namespace
{

// ---------------------------------------------------------------- inputs
const std::vector<std::string>& decimal_inputs()
{
  static const std::vector<std::string> v = []
  {
    std::vector<std::string> out;
    std::mt19937_64 rng(5);
    for (int i = 0; i < 4096; ++i)
      out.push_back(format_fixed(rng() % 10'000'000'000'000ULL, 8) + std::string(40, '"'));
    return out;
  }();
  return v;
}

const std::vector<std::string>& event_inputs()
{
  static const std::vector<std::string> v = []
  {
    auto cap = bench::load_capture(DEPTHBOOK_CAPTURE_DIR "/btcusdt");
    if (cap.ok())
      return cap.events;
    return synthetic::generate(
               {.levels_per_side = 5000, .events = 4000, .seed = 1, .make_json = true})
        .events_json;
  }();
  return v;
}

const synthetic::Stream& stream_for(std::size_t levels)
{
  static std::vector<std::pair<std::size_t, synthetic::Stream>> cache;
  for (const auto& [n, s] : cache)
    if (n == levels)
      return s;
  const std::size_t events = levels >= 100000 ? 5000 : 20000;
  cache.emplace_back(
      levels, synthetic::generate({.levels_per_side = levels, .events = events, .seed = 77}));
  return cache.back().second;
}

// ---------------------------------------------------------------- decimals
// Inputs carry 40 bytes of padding so the SWAR loads stay in bounds.
void BM_Decimal_SWAR(benchmark::State& state)
{
  const auto& in = decimal_inputs();
  std::size_t i = 0;
  std::uint32_t width = 1;
  for (auto _ : state)
  {
    benchmark::DoNotOptimize(detail::parse_fixed_swar<8>(in[i].data(), width));
    i = (i + 1) & 4095;
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Decimal_SWAR);

void BM_Decimal_General(benchmark::State& state)
{
  const auto& in = decimal_inputs();
  std::size_t i = 0;
  for (auto _ : state)
  {
    benchmark::DoNotOptimize(
        parse_decimal<8>(std::string_view(in[i]).substr(0, in[i].size() - 40)));
    i = (i + 1) & 4095;
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_Decimal_General);

// ---------------------------------------------------------------- parsers
template <ParseStatus (*Parse)(std::string_view, DepthMessage&)>
void BM_Parse(benchmark::State& state)
{
  const auto& in = event_inputs();
  DepthMessage m;
  std::size_t i = 0;
  std::size_t bytes = 0;
  for (auto _ : state)
  {
    benchmark::DoNotOptimize(Parse(in[i], m));
    bytes += in[i].size();
    if (++i == in.size())
      i = 0;
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(static_cast<std::int64_t>(bytes));
}
BENCHMARK(BM_Parse<parse_depth>)->Name("BM_Parse_Fast");
BENCHMARK(BM_Parse<parse_depth_simdjson>)->Name("BM_Parse_Simdjson");

// ---------------------------------------------------------------- books
// One iteration = one event applied (+ top of book read). The snapshot is
// reloaded, untimed, whenever the stream wraps.
template <class Side> void BM_Apply(benchmark::State& state)
{
  const auto levels = static_cast<std::size_t>(state.range(0));
  const auto& s = stream_for(levels);
  OrderBook<Side> book(levels * 2);
  book.load_snapshot(s.snapshot.bids, s.snapshot.asks);
  std::size_t i = 0;
  std::size_t updates = 0;
  for (auto _ : state)
  {
    const auto& ev = s.events[i];
    book.apply(ev.bids, ev.asks);
    benchmark::DoNotOptimize(book.top());
    updates += ev.bids.size() + ev.asks.size();
    if (++i == s.events.size())
    {
      state.PauseTiming();
      book.load_snapshot(s.snapshot.bids, s.snapshot.asks);
      i = 0;
      state.ResumeTiming();
    }
  }
  state.SetItemsProcessed(state.iterations());
  state.counters["levels/s"] =
      benchmark::Counter(static_cast<double>(updates), benchmark::Counter::kIsRate);
  state.counters["KiB"] = static_cast<double>(book.memory_bytes()) / 1024.0;
}

template <class Side> void BM_Snapshot(benchmark::State& state)
{
  const auto levels = static_cast<std::size_t>(state.range(0));
  const auto& s = stream_for(levels);
  OrderBook<Side> book(levels * 2);
  for (auto _ : state)
  {
    book.load_snapshot(s.snapshot.bids, s.snapshot.asks);
    benchmark::DoNotOptimize(book.top());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(2 * levels));
}

template <class Side> void BM_Iterate(benchmark::State& state)
{
  const auto levels = static_cast<std::size_t>(state.range(0));
  const auto& s = stream_for(levels);
  OrderBook<Side> book(levels * 2);
  book.load_snapshot(s.snapshot.bids, s.snapshot.asks);
  for (auto _ : state)
  {
    Qty sum = 0;
    book.bids().for_each([&](Level l) { sum += l.qty; });
    benchmark::DoNotOptimize(sum);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(levels));
}

#define DEPTHBOOK_SIDE_BENCH(Fn, Side, Label)                                                      \
  BENCHMARK(Fn<Side>)->Name(#Fn "/" Label)->Arg(100)->Arg(1000)->Arg(5000)->Arg(20000)->Arg(100000)

#define DEPTHBOOK_ALL(Fn)                                                                          \
  DEPTHBOOK_SIDE_BENCH(Fn, StdMapSide, "map");                                                     \
  DEPTHBOOK_SIDE_BENCH(Fn, FlatMapSide, "flat_map");                                               \
  DEPTHBOOK_SIDE_BENCH(Fn, BlockSide<64>, "blocks64");                                             \
  DEPTHBOOK_SIDE_BENCH(Fn, LadderSide<14>, "ladder14");                                            \
  DEPTHBOOK_SIDE_BENCH(Fn, LadderSide<16>, "ladder16")

DEPTHBOOK_ALL(BM_Apply);
DEPTHBOOK_ALL(BM_Snapshot);
DEPTHBOOK_ALL(BM_Iterate);

} // namespace
