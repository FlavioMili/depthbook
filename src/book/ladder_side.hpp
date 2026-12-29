#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include "book/block_side.hpp"
#include "types.hpp"

namespace depthbook
{

// Dense tick ladder over the touch + BlockSide for the tail.
//
// A window of W consecutive keys [lo, hi] is stored as a ring of quantities
// indexed by key & (W - 1): the price is implicit, so a level costs 8 B and an
// update is O(1). Levels worse than the window live in a BlockSide whose best
// end touches the window bottom, so moving the window moves levels with O(1)
// push/pop at that end, and the book can be arbitrarily deep while the ladder
// stays small enough for L2 (W = 2^16: 512 KiB per side).
//
// An occupancy bitmap (one bit per slot) is the only record of which slots are
// live; the quantity of a dead slot is garbage. Updates therefore never load a
// quantity, they only store it: the bitmap (8 KiB) stays in L1 while the
// quantities mostly do not. The window is aligned to 64 keys, so each bitmap
// word covers one aligned run of keys and scans need no wrap-around cases.
//
// Window placement: hi is put about W/4 above the best (headroom for improving
// prices). It shifts up when a better key arrives above hi, and shifts down
// when the best falls more than W/2 below hi or the window empties.
template <unsigned LogW = 16> class LadderSide
{
  static_assert(LogW >= 8 && LogW <= 24);
  static constexpr Key W = Key{1} << LogW;
  static constexpr Key mask = W - 1;
  static constexpr Key key_max = std::numeric_limits<Key>::max();

public:
  explicit LadderSide(std::size_t overflow_capacity = 8192)
      : qty_(W, 0), live_(W / 64, 0), overflow_(overflow_capacity)
  {
  }

  void set(Key k, Qty q)
  {
    const Level l{k, q};
    apply_sorted({&l, 1});
  }

  void apply_sorted(std::span<const Level> batch)
  {
    for (std::size_t i = 0; i < batch.size(); ++i)
    {
      if (in_window(batch[i].key)) [[likely]]
        store(batch[i]);
      else
        i = apply_outside(batch, i); // out of line: keeps the hot loop compact
    }
    settle();
  }

  // Bulk load into an empty side from a strictly descending list (a REST
  // snapshot): the window is anchored at the best level and filled directly;
  // the rest (a suffix worse than the window) goes to the overflow's bulk
  // loader. O(n) instead of n window shifts.
  void assign_sorted(std::span<const Level> levels)
  {
    auto it = std::ranges::find_if(levels, [](const Level& l) { return l.qty != 0; });
    if (it == levels.end())
      return;
    anchor(it->key);
    for (; it != levels.end() && in_window(it->key); ++it)
      store(*it);
    overflow_.assign_sorted({it, levels.end()});
    settle();
  }

  void clear() noexcept
  {
    std::ranges::fill(live_, 0);
    count_ = 0;
    best_ = 0;
    positioned_ = false;
    overflow_.clear();
  }

  [[nodiscard]] std::size_t size() const noexcept { return count_ + overflow_.size(); }
  [[nodiscard]] bool empty() const noexcept { return size() == 0; }
  // An empty window implies an empty overflow (see settle()).
  [[nodiscard]] Level best() const noexcept
  {
    return count_ != 0 ? Level{best_, qty_[best_ & mask]} : Level{};
  }

  template <class F> void for_each(F&& fn) const
  {
    std::size_t left = count_;
    for (Key base = best_ & ~Key{63}; left != 0; base -= 64)
      for (std::uint64_t m = live_[(base & mask) / 64]; m != 0; --left)
      {
        const Key bit = 63 - static_cast<Key>(std::countl_zero(m));
        m ^= 1ULL << bit;
        fn(Level{base + bit, qty_[(base + bit) & mask]});
      }
    overflow_.for_each(fn);
  }

  [[nodiscard]] std::size_t memory_bytes() const noexcept
  {
    return sizeof(*this) + qty_.capacity() * sizeof(Qty) +
           live_.capacity() * sizeof(std::uint64_t) + overflow_.memory_bytes();
  }

private:
  [[nodiscard]] Key lo() const noexcept { return hi_ - (W - 1); }

  // Unsigned wraparound: since hi_ >= W - 1 whenever positioned_, this holds
  // iff lo() <= k <= hi_ (one compare instead of two).
  [[nodiscard]] bool in_window(Key k) const noexcept { return positioned_ && hi_ - k < W; }

  // Place the window with W/4 of headroom above k, its top at the end of a
  // 64-key run.
  void anchor(Key k) noexcept
  {
    hi_ = std::max(k > key_max - W / 4 ? key_max : k + W / 4, W - 1) | 63;
    positioned_ = true;
  }

  // Insert, modify or delete a level inside the window. Branch-free on which of
  // the three it is: in real data they are ~1/3 each in random order, so
  // branching would cost about one misprediction per level. best_ only becomes
  // an upper bound here; settle() makes it exact.
  void store(Level l) noexcept
  {
    const Key p = l.key & mask;
    const unsigned bit = p % 64;
    const std::uint64_t old = live_[p / 64];
    const std::uint64_t present = l.qty != 0 ? 1 : 0;
    qty_[p] = l.qty;
    live_[p / 64] = (old & ~(1ULL << bit)) | (present << bit);
    count_ += present - ((old >> bit) & 1);
    best_ = std::max(best_, l.key);
  }

  // batch[i] is outside the window. A run of levels below it goes to the
  // overflow in one call, so BlockSide keeps its monotone finger sweep; a new
  // level above it moves the window. Returns the index of the last level
  // consumed.
  [[gnu::noinline]] std::size_t apply_outside(std::span<const Level> batch, std::size_t i)
  {
    const Level& l = batch[i];
    if (positioned_ && l.key < lo())
    {
      std::size_t j = i + 1;
      while (j < batch.size() && batch[j].key < lo())
        ++j;
      overflow_.apply_sorted(batch.subspan(i, j - i));
      return j - 1;
    }
    if (l.qty != 0) // a delete above the window, or in an empty book, is a no-op
    {
      if (positioned_)
        shift_up(l.key);
      else
        anchor(l.key);
      store(l);
    }
    return i;
  }

  // Largest live key <= k. Requires one to exist in the window.
  [[nodiscard]] Key live_at_or_below(Key k) const noexcept
  {
    std::uint64_t m = live_[(k & mask) / 64] & (~0ULL >> (63 - k % 64));
    while (m == 0)
    {
      k = (k & ~Key{63}) - 1;
      m = live_[(k & mask) / 64];
    }
    return (k | 63) - static_cast<Key>(std::countl_zero(m));
  }

  // End of a batch: make best_ exact again and re-anchor the window if the best
  // left its upper half. Afterwards the window is empty only if the side is.
  void settle()
  {
    if (count_ != 0) [[likely]]
    {
      best_ = live_at_or_below(best_);
      if (best_ >= hi_ - W / 2) [[likely]]
        return;
    }
    else if (overflow_.empty())
    {
      best_ = 0;
      positioned_ = false;
      return;
    }
    else
      best_ = overflow_.best().key;
    shift_down();
  }

  // Move the window up so that k fits. Levels that fall off the bottom are all
  // better than every overflow level, so they are handed over worst-first: each
  // lands at the overflow's best end.
  void shift_up(Key k)
  {
    const Key old_lo = lo();
    const Key old_hi = hi_;
    anchor(k);
    const Key runs = std::min(lo() - old_lo, old_hi - old_lo + 1) / 64;
    for (Key r = 0; r < runs; ++r)
    {
      const Key base = old_lo + r * 64;
      std::uint64_t& word = live_[(base & mask) / 64];
      for (; word != 0; word &= word - 1, --count_)
      {
        const Key key = base + static_cast<Key>(std::countr_zero(word));
        overflow_.set(key, qty_[key & mask]);
      }
    }
    if (count_ == 0)
      best_ = 0;
  }

  // Re-anchor the window above best_ and pull overflow levels that now fit
  // back into it. Slots above the best are dead by definition.
  void shift_down()
  {
    anchor(best_);
    for (Level l = overflow_.best(); l.qty != 0 && l.key >= lo(); l = overflow_.best())
    {
      overflow_.set(l.key, 0); // erase at the best end: O(1)
      store(l);
    }
  }

  std::vector<Qty> qty_;
  std::vector<std::uint64_t> live_;
  Key hi_ = 0;   // top of the window; hi_ % 64 == 63
  Key best_ = 0; // best live key; an upper bound of it while a batch is applied
  std::size_t count_ = 0;
  bool positioned_ = false;
  BlockSide<64> overflow_;
};

} // namespace depthbook
