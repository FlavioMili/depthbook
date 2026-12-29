# depthbook

A fast L2 order book for the Binance spot depth stream (`<symbol>@depth@100ms`), in portable C++23.

- Every price level in order on both sides, O(1) best bid/ask, any book depth
- Exact fixed-point prices and quantities with no floating point
- No heap allocation in steady state
- Hand-written parser for Binance's JSON, with simdjson as the general fallback
- Live client: TLS WebSocket, REST snapshot sync, gap recovery, reconnect

About 2 000 lines in `src/`, checked against `std::map` on random, synthetic and real streams.

## Results

20-minute BTCUSDT capture: 11 977 events, 1.72 M level updates, 5 000 levels per side at the start.
One pinned Zen 5 core (Ryzen AI 7 350, on battery), GCC 16, portable x86-64 build.

**Full pipeline** (parse, sequence check, apply, read top of book):

| structure | p50 / event | p99 / event | per level | cycles / level |
|---|---|---|---|---|
| `std::map` | 7.05 µs | 25.4 µs | 56.1 ns | 269 |
| `std::flat_map` | 5.69 µs | 23.2 µs | 46.3 ns | 221 |
| sorted blocks | 3.59 µs | 12.0 µs | 28.0 ns | 132 |
| **ladder 2^16 + blocks** | **1.23 µs** | **4.62 µs** | **10.0 ns** | **48** |

**Book update only**, ns per level, by levels per side:

| structure | capture | 100 | 1k | 5k | 20k | 100k | heap, 5k / 100k |
|---|---|---|---|---|---|---|---|
| `std::map` | 51.7 | 20.3 | 39.2 | 58.1 | 81.2 | 116.9 | 0.6 / 12.2 MiB |
| `std::flat_map` | 42.0 | 21.3 | 32.0 | 50.8 | 131.3 | 635.7 | 0.2 / 3.0 MiB |
| sorted blocks | 23.0 | 12.3 | 18.5 | 24.0 | 29.5 | 32.8 | 0.8 / 3.1 MiB |
| ladder 2^14 + blocks | 9.0 | 7.4 | 8.3 | 13.9 | 23.3 | 24.7 | 1.0 / 3.4 MiB |
| **ladder 2^16 + blocks** | **6.6** | **8.5** | **8.2** | **10.2** | **18.5** | **21.0** | **1.8 / 4.2 MiB** |

The ladder trades memory for speed: it costs 1 MiB per book however few levels are live.
`LadderSide<14>` needs a quarter of that and is as fast on small books.

**Parser:** 727 ns per captured event (6.0 GiB/s), against 3 413 ns for simdjson On-Demand producing
the same output.

Latencies are for a warm replay. In the live client an event arrives every 100 ms on cold caches, so
expect several times more; `--busy-poll --pin-cpu N` helps. Raw output is in
[`benchmarks/results/`](benchmarks/results/).

## Build and test

Needs a C++23 compiler with `<flat_map>` (tested: GCC 16, Clang 23 with libstdc++), CMake ≥ 3.24,
Ninja, Boost ≥ 1.83 and OpenSSL, on little-endian x86-64 Linux. Other dependencies are fetched at
pinned tags.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

| option | default | |
|---|---|---|
| `DEPTHBOOK_BUILD_LIVE` | `ON` | live client (Boost, OpenSSL) |
| `DEPTHBOOK_BUILD_BENCHMARKS` | `ON` | replay harness and microbenchmarks |
| `DEPTHBOOK_NATIVE` | `OFF` | `-march=native` |
| `DEPTHBOOK_ENABLE_ASAN`, `DEPTHBOOK_ENABLE_UBSAN` | `OFF` | sanitizers; set `DEPTHBOOK_FUZZ_ROUNDS=300` to fuzz the parser harder |
| `DEPTHBOOK_WERROR` | `OFF` | warnings as errors |

## Live client

```bash
./build/depthbook_live                           # prints "<bid px> <bid qty> - <ask px> <ask qty>"
./build/depthbook_live --busy-poll --pin-cpu 2   # spin instead of sleeping between events
./build/depthbook_live --drop-every 50           # drop frames on purpose to show gap recovery
```

The price scale is a compile-time constant, 2 decimals (`price_decimals` in
[`src/types.hpp`](src/types.hpp)). That fits BTCUSDT and other symbols with a 0.01 tick; for a finer
tick, change it and rebuild. Prices that do not fit are rejected, never rounded.

## Benchmarks

```bash
# Record a capture. Tests and benchmarks use it when present.
./build/depthbook_live --record data/captures/btcusdt --duration 1200 --quiet

tools/run_benchmarks.sh 2                                       # everything, pinned to CPU 2
taskset -c 2 ./build/depthbook_replay --mode apply              # book update only
taskset -c 2 ./build/depthbook_replay --synthetic 100000        # no capture needed
```

No market data is included; the synthetic generator is fitted to a real capture.

## How it works

**Keys.** Prices are 32-bit ticks, stored as `~ticks` for asks. A larger key is then always better,
and one implementation serves both sides.

**Ladder** ([`ladder_side.hpp`](src/book/ladder_side.hpp)). The 2^16 ticks around the best price are a
ring of quantities indexed by `key & (W - 1)`. A bitmap records which slots are live.

- The bitmap is the *only* record of occupancy, so an update stores a quantity but never loads one.
  The 8 KiB bitmap stays in L1; the 512 KiB of quantities does not.
- Insert, modify and delete are each about a third of real updates, in random order. The update does
  not branch on which one it is.
- The best price is settled once per event, by scanning the bitmap down from an upper bound.
- The window is aligned to 64 ticks, so each bitmap word covers one contiguous run of prices and scans
  have no wrap-around cases.

**Tail** ([`block_side.hpp`](src/book/block_side.hpp)). In the capture used to design the book, 10% of
updates landed more than 1 800 levels deep, where a sorted vector spends its time in `memmove`. Levels
below the window live in sorted 64-level blocks, so an insert moves at most 64. Binance sends each
event best to worst, so an event is one sweep that resumes each search where the last one stopped.

**Parser** ([`depth_parser.cpp`](src/depth_parser.cpp)). The fast path accepts only Binance's exact
compact shape and decodes 8 digits at a time. Anything else goes to simdjson. A fuzz test checks that
whenever simdjson accepts a message, the fast path returned the same result.

**Sync** ([`book_sync.hpp`](src/book_sync.hpp)). Binance's documented snapshot procedure as a state
machine without I/O, so gaps and stale snapshots are tested offline.

### Tried and dropped

- **Prefetching the ladder slots:** no measurable effect once updates stopped loading quantities.
- **2 MiB pages for the ladder:** no gain.
- **A third tier** of compressed 64-tick chunks between ladder and tail: 5–10% faster on an earlier
  version, for 780 more lines.
- **GCC LTO:** 1.09× slower on an earlier version.

## Credits

Digit parsing follows Daniel Lemire's SWAR techniques. Built on
[simdjson](https://github.com/simdjson/simdjson), Boost.Beast, OpenSSL,
[Catch2](https://github.com/catchorg/Catch2) and
[Google Benchmark](https://github.com/google/benchmark). Developed with substantial help from AI
coding assistants (Claude, Gemini), with every change checked by the tests and benchmarks above.

Not affiliated with Binance. MIT licensed.
