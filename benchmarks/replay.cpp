// depthbook_replay: end-to-end replay with per-event latency distributions.
//
// For every structure, repeatedly: load the snapshot (untimed), then for each
// event time [parse ->] sequence check -> apply -> top-of-book compare with
// rdtsc. Reports p50/p90/p99/p99.9/max per event, throughput, structure
// footprint (malloc'd bytes) and heap allocations during the timed passes.
//
//   depthbook_replay [--capture BASE | --synthetic LEVELS] [--events N] [--passes P]
//                [--mode full|apply] [--only SUBSTR] [--csv FILE] [--capacity N]
//
// Pin it for stable numbers: taskset -c 2 ./build/depthbook_replay ...

#include <linux/perf_event.h>
#include <malloc.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <x86intrin.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ios>
#include <ratio>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "alloc_counter.hpp"
#include "bench_common.hpp"
#include "book/block_side.hpp"
#include "book/ladder_side.hpp"
#include "book/map_side.hpp"
#include "depth_parser.hpp"
#include "order_book.hpp"
#include "synthetic.hpp"
#include "types.hpp"

using namespace depthbook;

namespace
{

struct Options
{
  std::string capture = DEPTHBOOK_CAPTURE_DIR_DEFAULT;
  std::size_t synthetic_levels = 0;
  std::size_t events = 20000;
  int passes = 20;
  bool full = true; // parse included
  std::string only;
  std::string csv;
  std::size_t capacity = 16384; // per-side capacity hint (reservations)
};

inline std::uint64_t tsc() noexcept
{
  _mm_lfence();
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
}

double tsc_ghz()
{
  const auto t0 = std::chrono::steady_clock::now();
  const std::uint64_t c0 = tsc();
  while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200))
  {
  }
  const std::uint64_t c1 = tsc();
  const double ns =
      std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
  return static_cast<double>(c1 - c0) / ns;
}

// Core clock cycles (user space only) of this thread. Time per level depends
// on the laptop's current clock (2.7-5 GHz under power/thermal limits);
// cycles per level does not.
class CycleCounter
{
public:
  CycleCounter()
  {
    perf_event_attr attr{};
    attr.type = PERF_TYPE_HARDWARE;
    attr.size = sizeof(attr);
    attr.config = PERF_COUNT_HW_CPU_CYCLES;
    attr.exclude_kernel = 1;
    attr.exclude_hv = 1;
    fd_ = static_cast<int>(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0));
  }
  ~CycleCounter()
  {
    if (fd_ >= 0)
      close(fd_);
  }
  CycleCounter(const CycleCounter&) = delete;
  CycleCounter& operator=(const CycleCounter&) = delete;
  [[nodiscard]] bool ok() const noexcept { return fd_ >= 0; }
  [[nodiscard]] std::uint64_t read() const noexcept
  {
    std::uint64_t v = 0;
    if (fd_ < 0 || ::read(fd_, &v, sizeof(v)) != sizeof(v))
      return 0;
    return v;
  }

private:
  int fd_ = -1;
};

// glibc serves large blocks (>= 128 KiB) with mmap; those are in hblkhd.
std::size_t heap_in_use()
{
  const auto mi = mallinfo2();
  return mi.uordblks + mi.hblkhd;
}

struct Workload
{
  std::string snapshot_json;
  std::vector<std::string> events_json; // only events that apply after the snapshot
  DepthMessage snapshot;
  std::vector<DepthMessage> events;
  std::size_t level_updates = 0;
};

Workload make_workload(const Options& o)
{
  Workload w;
  if (o.synthetic_levels != 0)
  {
    auto s = synthetic::generate({.levels_per_side = o.synthetic_levels,
                                  .events = o.events,
                                  .seed = 1234,
                                  .make_json = true});
    w.snapshot_json = std::move(s.snapshot_json);
    w.events_json = std::move(s.events_json);
  }
  else
  {
    auto c = bench::load_capture(o.capture);
    if (!c.ok())
    {
      std::fprintf(stderr, "no capture at %s (use --synthetic N)\n", o.capture.c_str());
      std::exit(2);
    }
    w.snapshot_json = std::move(c.snapshot);
    // Keep only events after the snapshot (u > lastUpdateId), as the sync
    // state machine would.
    DepthMessage snap;
    (void)parse_depth(w.snapshot_json, snap);
    DepthMessage ev;
    for (auto& e : c.events)
    {
      if (parse_depth(e, ev) != ParseStatus::ok || ev.last_id <= snap.last_id)
        continue;
      w.events_json.push_back(std::move(e));
      if (w.events_json.size() == o.events)
        break;
    }
  }
  if (parse_depth(w.snapshot_json, w.snapshot) != ParseStatus::ok)
    std::exit(3);
  for (const auto& e : w.events_json)
  {
    DepthMessage m;
    if (parse_depth(e, m) != ParseStatus::ok)
      std::exit(4);
    w.level_updates += m.bids.size() + m.asks.size();
    w.events.push_back(std::move(m));
  }
  return w;
}

struct Result
{
  std::string name;
  double p50, p90, p99, p999, max, mean;
  double events_per_s, levels_per_s; // from the untimed-per-event throughput passes
  double bytes_per_level;
  double cycles_per_level; // core cycles, from the throughput passes
  std::size_t footprint, allocs;
};

// Cost of the timing bracket itself (two lfence+rdtsc), to read the
// per-event figures net of it.
double timer_floor_ns(double ghz)
{
  std::vector<std::uint64_t> d(100000);
  for (auto& x : d)
  {
    const std::uint64_t a = tsc();
    x = tsc() - a;
  }
  std::ranges::sort(d);
  return static_cast<double>(d[d.size() / 2]) / ghz;
}

template <class Side> Result run(const Workload& w, const Options& o, double ghz)
{
  DepthMessage msg;
  for (const auto& e : w.events_json) // grow msg to its high-water mark before heap0
    (void)parse_depth(e, msg);
  std::vector<std::uint32_t> samples;
  samples.reserve(w.events.size() * static_cast<std::size_t>(o.passes));
  // Footprint = heap growth caused by the book alone (constructor reserves +
  // the loaded snapshot), measured after the first load. Everything else
  // (parser buffers, latency samples) is allocated before heap0.
  const std::size_t heap0 = heap_in_use();
  auto* book = new OrderBook<Side>(o.capacity);
  TopOfBook last{};
  std::uint64_t sink = 0;
  std::size_t allocs = 0;
  std::size_t footprint = 0;
  std::uint64_t total_cycles = 0;

  // One event: [parse ->] sequence check -> apply. Identical in the latency
  // and throughput loops.
  auto step = [&](OrderBook<Side>& b, std::size_t i, UpdateId& local)
  {
    const DepthMessage* ev = &w.events[i];
    if (o.full)
    {
      if (parse_depth(w.events_json[i], msg) != ParseStatus::ok)
        std::abort();
      ev = &msg;
    }
    if (ev->last_id > local)
    {
      if (ev->first_id > local + 1)
        std::abort(); // gap: cannot happen on a clean capture
      b.apply(ev->bids, ev->asks);
      local = ev->last_id;
    }
  };

  for (int pass = -1; pass < o.passes; ++pass) // pass -1 is warm-up
  {
    book->load_snapshot(w.snapshot.bids, w.snapshot.asks);
    UpdateId local = w.snapshot.last_id;
    if (pass == 0)
      footprint = heap_in_use() - heap0;
    const std::size_t a0 = test::allocation_count();
    for (std::size_t i = 0; i < w.events.size(); ++i)
    {
      const std::uint64_t t0 = tsc();
      step(*book, i, local);
      const TopOfBook top = book->top();
      if (top != last)
      {
        last = top;
        ++sink;
      }
      const std::uint64_t dt = tsc() - t0;
      if (pass >= 0)
      {
        samples.push_back(static_cast<std::uint32_t>(std::min<std::uint64_t>(dt, UINT32_MAX)));
        total_cycles += dt;
      }
    }
    if (pass >= 0)
      allocs += test::allocation_count() - a0;
  }
  // Throughput: same work, one clock read per pass, so events can overlap
  // in the pipeline as they would in a tight loop.
  double tp_ns = 0;
  std::uint64_t tp_cycles = 0;
  const CycleCounter counter;
  for (int pass = 0; pass < o.passes; ++pass)
  {
    book->load_snapshot(w.snapshot.bids, w.snapshot.asks);
    UpdateId local = w.snapshot.last_id;
    const std::uint64_t c0 = counter.read();
    const std::uint64_t t0 = tsc();
    for (std::size_t i = 0; i < w.events.size(); ++i)
    {
      step(*book, i, local);
      const TopOfBook top = book->top();
      sink += top != last ? 1U : 0U;
      last = top;
    }
    tp_ns += static_cast<double>(tsc() - t0) / ghz;
    tp_cycles += counter.read() - c0;
  }
  const std::size_t live_levels = w.snapshot.bids.size() + w.snapshot.asks.size();
  if (sink == 0)
    std::fprintf(stderr, "(no top-of-book change?)\n");
  delete book;

  std::ranges::sort(samples);
  auto pct = [&](double p)
  {
    const auto idx = static_cast<std::size_t>(p * static_cast<double>(samples.size() - 1));
    return static_cast<double>(samples[idx]) / ghz;
  };
  const double total_ns = static_cast<double>(total_cycles) / ghz;
  const double n = static_cast<double>(samples.size());
  const double tp_events = static_cast<double>(w.events.size()) * o.passes;
  return {bench::side_name<Side>,
          pct(0.50),
          pct(0.90),
          pct(0.99),
          pct(0.999),
          static_cast<double>(samples.back()) / ghz,
          total_ns / n,
          tp_events / tp_ns * 1e9,
          static_cast<double>(w.level_updates) * o.passes / tp_ns * 1e9,
          static_cast<double>(footprint) / static_cast<double>(live_levels),
          counter.ok()
              ? static_cast<double>(tp_cycles) / (static_cast<double>(w.level_updates) * o.passes)
              : 0.0,
          footprint,
          allocs};
}

template <class... Sides>
void run_all(std::tuple<Sides...>*, const Workload& w, const Options& o, double ghz,
             std::vector<Result>& out)
{
  auto one = [&]<class S>()
  {
    if (!o.only.empty() &&
        std::string_view(bench::side_name<S>).find(o.only) == std::string_view::npos)
      return;
    out.push_back(run<S>(w, o, ghz));
    const Result& r = out.back();
    std::printf(
        "%-20s %8.0f %8.0f %8.0f %8.0f %9.0f %8.0f %7.2f %7.1f %10.2f %10.1f %9.1f %6.1f %7zu\n",
        r.name.c_str(), r.p50, r.p90, r.p99, r.p999, r.max, r.mean, 1e9 / r.levels_per_s,
        r.cycles_per_level, r.events_per_s / 1e6, r.levels_per_s / 1e6,
        static_cast<double>(r.footprint) / 1024.0, r.bytes_per_level, r.allocs);
    std::fflush(stdout);
  };
  (one.template operator()<Sides>(), ...);
}

using Compared = std::tuple<StdMapSide, FlatMapSide, BlockSide<64>, LadderSide<14>, LadderSide<16>>;

} // namespace

int main(int argc, char** argv)
{
  Options o;
  for (int i = 1; i < argc; ++i)
  {
    const std::string_view a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--capture")
      o.capture = next();
    else if (a == "--synthetic")
      o.synthetic_levels = std::stoul(next());
    else if (a == "--events")
      o.events = std::stoul(next());
    else if (a == "--passes")
      o.passes = std::stoi(next());
    else if (a == "--mode")
      o.full = next() != "apply";
    else if (a == "--only")
      o.only = next();
    else if (a == "--csv")
      o.csv = next();
    else if (a == "--capacity")
      o.capacity = std::stoul(next());
    else
    {
      std::fprintf(stderr, "unknown argument %s\n", argv[i]);
      return 1;
    }
  }
  const Workload w = make_workload(o);
  const double ghz = tsc_ghz();
  std::printf("workload: %s, %zu events, %zu level updates (%.1f/event), snapshot %zu+%zu levels, "
              "%d passes, mode=%s, TSC %.3f GHz\n",
              o.synthetic_levels ? "synthetic" : "capture", w.events.size(), w.level_updates,
              static_cast<double>(w.level_updates) / static_cast<double>(w.events.size()),
              w.snapshot.bids.size(), w.snapshot.asks.size(), o.passes,
              o.full ? "full(parse+apply+top)" : "apply+top", ghz);
  std::printf(
      "latency: per event, warm (same events replayed each pass), incl. a %.1f ns timer "
      "bracket\nthroughput (ns/lvl, Mev/s, Mlvl/s): separate passes timed per pass, no per-event "
      "timer\nheap: book-only malloc'd bytes after loading the snapshot (B/lvl per live level)\n",
      timer_floor_ns(ghz));
  std::printf("%-20s %8s %8s %8s %8s %9s %8s %7s %7s %10s %10s %9s %6s %7s\n", "structure",
              "p50 ns", "p90", "p99", "p99.9", "max", "mean", "ns/lvl", "cyc/lvl", "Mev/s",
              "Mlvl/s", "heap KiB", "B/lvl", "allocs");
  std::vector<Result> results;
  run_all(static_cast<Compared*>(nullptr), w, o, ghz, results);
  if (!o.csv.empty())
  {
    std::ofstream f(o.csv, std::ios::app);
    for (const Result& r : results)
      f << (o.synthetic_levels ? "synthetic-" + std::to_string(o.synthetic_levels) : "capture")
        << ',' << (o.full ? "full" : "apply") << ',' << r.name << ',' << r.p50 << ',' << r.p90
        << ',' << r.p99 << ',' << r.p999 << ',' << r.max << ',' << r.mean << ',' << r.events_per_s
        << ',' << r.levels_per_s << ',' << r.cycles_per_level << ',' << r.footprint << ','
        << r.bytes_per_level << ',' << r.allocs << '\n';
  }
  return 0;
}
