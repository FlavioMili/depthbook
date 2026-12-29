#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace depthbook
{

// Price in integer ticks (price / tickSize). BTCUSDT: maxPrice 1e6, tick 0.01
// -> 1e8 ticks, so 32 bits suffice; the parser rejects anything larger.
using Ticks = std::uint32_t;
// Quantity in integer units of 10^-qty_decimals (1e-8 for Binance strings).
using Qty = std::int64_t;
using UpdateId = std::uint64_t;

// Fixed-point scale of the symbol (BTCUSDT: tickSize 0.01, quantities as sent
// on the wire with 8 decimals). Compile-time so the SWAR decoder can use
// constant shifts and divisors.
inline constexpr unsigned price_decimals = 2;
inline constexpr unsigned qty_decimals = 8;

// Side-normalised key: larger is always better. bid key = ticks,
// ask key = ~ticks. One side implementation then serves both sides, and
// "best" is always the maximum key.
using Key = std::uint32_t;

[[nodiscard]] constexpr Key bid_key(Ticks t) noexcept { return t; }
[[nodiscard]] constexpr Key ask_key(Ticks t) noexcept { return ~t; }
[[nodiscard]] constexpr Ticks bid_ticks(Key k) noexcept { return k; }
[[nodiscard]] constexpr Ticks ask_ticks(Key k) noexcept { return ~k; }

// One price level (or one level update: qty == 0 means delete). No default
// member initialisers on purpose: Levels::resize() then leaves new elements
// uninitialised (the parser overwrites them), while Level{} is still zero.
struct Level
{
  Key key;
  Qty qty;
  friend constexpr bool operator==(const Level&, const Level&) = default;
};

// std::allocator that default-initialises on resize() instead of
// value-initialising, so growing a vector of Level does not memset memory
// that is about to be overwritten.
template <class T> struct default_init_allocator : std::allocator<T>
{
  default_init_allocator() = default;
  template <class U> constexpr default_init_allocator(const default_init_allocator<U>&) noexcept {}
  template <class U, class... Args> void construct(U* p, Args&&... args)
  {
    if constexpr (sizeof...(Args) == 0)
      ::new (static_cast<void*>(p)) U;
    else
      ::new (static_cast<void*>(p)) U(std::forward<Args>(args)...);
  }
};
using Levels = std::vector<Level, default_init_allocator<Level>>;

// Contract every book-side structure implements. `apply_sorted` receives the
// updates of one event for one side; Binance sends them best -> worst
// (descending key), which structures may exploit, but they must stay correct
// for any order.
template <class S>
concept BookSide = requires(S s, const S cs, Key k, Qty q, std::span<const Level> batch) {
  s.set(k, q);
  s.apply_sorted(batch);
  s.clear();
  { cs.size() } -> std::convertible_to<std::size_t>;
  { cs.empty() } -> std::convertible_to<bool>;
  { cs.best() } -> std::same_as<Level>; // qty == 0 when empty
  cs.for_each([](Level) {});            // best -> worst
  { cs.memory_bytes() } -> std::convertible_to<std::size_t>;
};

// True when `levels` is strictly descending by key (best -> worst).
[[nodiscard]] inline bool strictly_descending(std::span<const Level> levels) noexcept
{
  return std::ranges::adjacent_find(levels, std::less_equal{}, &Level::key) == levels.end();
}

} // namespace depthbook
