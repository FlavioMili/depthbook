#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "depth_parser.hpp"
#include "fixed_point.hpp"
#include "types.hpp"

// Deterministic Binance-like depth stream generator for tests and benchmarks.
// Parameters are fitted to a BTCUSDT @depth@100ms capture (2026-11-30):
//   - rank of an updated level from the best is ~log-uniform over the book
//     (measured p25/p50/p75/p90 = 20/54/187/1821 at 5000 levels; log-uniform
//     gives 8/70/590/2100);
//   - op mix ~1/3 insert, 1/3 modify, 1/3 delete;
//   - ~23 levels per event (geometric), each side sorted best -> worst;
//   - ~26 ticks between adjacent levels.

namespace depthbook::synthetic
{

struct Config
{
  std::size_t levels_per_side = 5000;
  std::size_t events = 10000;
  double mean_levels_per_event = 23.0;
  std::uint32_t mean_gap_ticks = 26;
  Ticks mid_ticks = 5'968'100; // 59681.00 at tick 0.01
  std::uint64_t seed = 42;
  bool make_json = false;
};

struct Stream
{
  DepthMessage snapshot;
  std::vector<DepthMessage> events;
  std::string snapshot_json;
  std::vector<std::string> events_json;
};

namespace detail
{

// Binance always prints 8 decimals.
inline void append_level_json(std::string& s, Ticks t, Qty q)
{
  s += std::format(R"(["{}000000","{}"])", format_fixed(t, 2),
                   format_fixed(static_cast<std::uint64_t>(q), 8));
}

inline std::string to_json(const DepthMessage& m, bool update)
{
  std::string s;
  s.reserve(64 + 40 * (m.bids.size() + m.asks.size()));
  if (update)
  {
    s += R"({"e":"depthUpdate","E":1796039069314,"s":"BTCUSDT","U":)";
    s += std::to_string(m.first_id);
    s += R"(,"u":)";
    s += std::to_string(m.last_id);
    s += R"(,"b":[)";
  }
  else
  {
    s += R"({"lastUpdateId":)";
    s += std::to_string(m.last_id);
    s += R"(,"bids":[)";
  }
  for (std::size_t i = 0; i < m.bids.size(); ++i)
  {
    if (i)
      s += ',';
    append_level_json(s, bid_ticks(m.bids[i].key), m.bids[i].qty);
  }
  s += update ? R"(],"a":[)" : R"(],"asks":[)";
  for (std::size_t i = 0; i < m.asks.size(); ++i)
  {
    if (i)
      s += ',';
    append_level_json(s, ask_ticks(m.asks[i].key), m.asks[i].qty);
  }
  s += "]}";
  return s;
}

} // namespace detail

// Reference side used only for generation: ascending keys (best at back).
class Generator
{
public:
  explicit Generator(const Config& cfg) : cfg_(cfg), rng_(cfg.seed) {}

  Stream run()
  {
    Stream out;
    build_snapshot(out.snapshot);
    UpdateId id = out.snapshot.last_id;
    out.events.reserve(cfg_.events);
    std::geometric_distribution<int> count(1.0 / cfg_.mean_levels_per_event);
    for (std::size_t e = 0; e < cfg_.events; ++e)
    {
      DepthMessage ev;
      const auto n = static_cast<std::size_t>(count(rng_)) + 1;
      for (std::size_t i = 0; i < n; ++i)
      {
        const bool bid = (rng_() & 1) != 0;
        step(bid ? bids_ : asks_, bid ? ev.bids : ev.asks, bid);
      }
      dedupe_and_sort(ev.bids);
      dedupe_and_sort(ev.asks);
      const std::size_t changes = ev.bids.size() + ev.asks.size();
      ev.first_id = id + 1;
      ev.last_id = id + std::max<std::size_t>(changes, 1);
      id = ev.last_id;
      out.events.push_back(std::move(ev));
    }
    if (cfg_.make_json)
    {
      out.snapshot_json = detail::to_json(out.snapshot, false);
      out.events_json.reserve(out.events.size());
      for (const auto& ev : out.events)
        out.events_json.push_back(detail::to_json(ev, true));
    }
    return out;
  }

private:
  Qty random_qty() { return static_cast<Qty>(1000 + rng_() % 500'000'000); } // 0.00001..5 BTC

  void build_snapshot(DepthMessage& snap)
  {
    std::uniform_int_distribution<std::uint32_t> gap(1, 2 * cfg_.mean_gap_ticks - 1);
    Ticks b = cfg_.mid_ticks;
    Ticks a = cfg_.mid_ticks + 1;
    for (std::size_t i = 0; i < cfg_.levels_per_side; ++i)
    {
      snap.bids.push_back({bid_key(b), random_qty()});
      snap.asks.push_back({ask_key(a), random_qty()});
      b -= gap(rng_);
      a += gap(rng_);
    }
    for (std::size_t i = snap.bids.size(); i-- > 0;)
    {
      bids_.push_back(snap.bids[i].key);
      asks_.push_back(snap.asks[i].key);
    }
    snap.last_id = 1'000'000;
  }

  // One level change on one side, drawn from the fitted distributions.
  void step(std::vector<Key>& ref, Levels& out, bool bid)
  {
    const std::size_t n = ref.size();
    if (n < 2)
    {
      insert_top(ref, out, bid);
      return;
    }
    const double u = std::uniform_real_distribution<double>(0.0, 1.0)(rng_);
    const auto r = std::min<std::size_t>(
        n - 1, static_cast<std::size_t>(std::exp(u * std::log(static_cast<double>(n + 1)))) - 1);
    const std::size_t idx = n - 1 - r;
    switch (rng_() % 3)
    {
    case 0: // delete (keep the book from draining below half its size)
      if (n > cfg_.levels_per_side / 2)
      {
        out.push_back({ref[idx], 0});
        ref.erase(ref.begin() + static_cast<std::ptrdiff_t>(idx));
        return;
      }
      [[fallthrough]];
    case 1: // modify
      out.push_back({ref[idx], random_qty()});
      return;
    default: // insert into the gap just worse than rank r, or a new best
      if (r == 0 && (rng_() % 8) == 0)
      {
        insert_top(ref, out, bid);
        return;
      }
      if (idx == 0 || ref[idx] - ref[idx - 1] < 2)
      {
        out.push_back({ref[idx], random_qty()});
        return;
      }
      const Key k = ref[idx - 1] + 1 + static_cast<Key>(rng_() % (ref[idx] - ref[idx - 1] - 1));
      out.push_back({k, random_qty()});
      ref.insert(ref.begin() + static_cast<std::ptrdiff_t>(idx), k);
      return;
    }
  }

  // New best price, never crossing the other side.
  void insert_top(std::vector<Key>& ref, Levels& out, bool bid)
  {
    const Ticks bb = bids_.empty() ? cfg_.mid_ticks - 1000 : bid_ticks(bids_.back());
    const Ticks ba = asks_.empty() ? cfg_.mid_ticks + 1000 : ask_ticks(asks_.back());
    if (ba - bb < 2)
      return;
    const Ticks t = bid ? bb + 1 : ba - 1;
    const Key k = bid ? bid_key(t) : ask_key(t);
    out.push_back({k, random_qty()});
    ref.push_back(k);
  }

  // Binance sends each price once per event, best -> worst.
  static void dedupe_and_sort(Levels& v)
  {
    std::ranges::stable_sort(v, [](const Level& a, const Level& b) { return a.key > b.key; });
    // keep the LAST change per key (it is the absolute final quantity)
    std::size_t w = 0;
    for (std::size_t i = 0; i < v.size(); ++i)
    {
      if (i + 1 < v.size() && v[i + 1].key == v[i].key)
        continue;
      v[w++] = v[i];
    }
    v.resize(w);
  }

  Config cfg_;
  std::mt19937_64 rng_;
  std::vector<Key> bids_; // ascending keys, best at back
  std::vector<Key> asks_;
};

[[nodiscard]] inline Stream generate(const Config& cfg) { return Generator(cfg).run(); }

} // namespace depthbook::synthetic
