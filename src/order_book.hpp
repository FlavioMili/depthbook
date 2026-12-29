#pragma once

#include <cstddef>
#include <span>

#include "types.hpp"

namespace depthbook
{

struct TopOfBook
{
  Ticks bid_price = 0; // 0 / 0 when the side is empty
  Qty bid_qty = 0;
  Ticks ask_price = 0;
  Qty ask_qty = 0;
  friend constexpr bool operator==(const TopOfBook&, const TopOfBook&) = default;
};

// Two sides of one structure. Updates arrive side-normalised (ask keys are
// complemented by the parser), so both sides run the same code.
template <BookSide Side> class OrderBook
{
public:
  explicit OrderBook(std::size_t capacity_hint = 8192) : bids_(capacity_hint), asks_(capacity_hint)
  {
  }

  // Apply one event. Callers observe the book only after this returns, so no
  // intermediate state is ever published.
  void apply(std::span<const Level> bids, std::span<const Level> asks)
  {
    bids_.apply_sorted(bids);
    asks_.apply_sorted(asks);
  }

  void load_snapshot(std::span<const Level> bids, std::span<const Level> asks)
  {
    load_side(bids_, bids);
    load_side(asks_, asks);
  }

  void clear() noexcept
  {
    bids_.clear();
    asks_.clear();
  }

  [[nodiscard]] TopOfBook top() const noexcept
  {
    const Level b = bids_.best();
    const Level a = asks_.best();
    return {.bid_price = b.qty != 0 ? bid_ticks(b.key) : 0,
            .bid_qty = b.qty,
            .ask_price = a.qty != 0 ? ask_ticks(a.key) : 0,
            .ask_qty = a.qty};
  }

  [[nodiscard]] const Side& bids() const noexcept { return bids_; }
  [[nodiscard]] const Side& asks() const noexcept { return asks_; }
  [[nodiscard]] std::size_t memory_bytes() const noexcept
  {
    return bids_.memory_bytes() + asks_.memory_bytes();
  }

private:
  // Structures with a bulk loader use it for a sorted snapshot (O(n) instead
  // of n inserts); everything else replays the snapshot as one big update.
  static void load_side(Side& side, std::span<const Level> levels)
  {
    side.clear();
    if constexpr (requires { side.assign_sorted(levels); })
    {
      if (strictly_descending(levels))
      {
        side.assign_sorted(levels);
        return;
      }
    }
    side.apply_sorted(levels);
  }

  Side bids_;
  Side asks_;
};

} // namespace depthbook
