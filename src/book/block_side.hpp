#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ranges>
#include <span>
#include <vector>

#include "types.hpp"

namespace depthbook
{

// Finger-search blocked book. Used as the cold tail of LadderSide.
//
// Levels are kept ascending by key (best at the back) but split into
// fixed-capacity leaves of B levels, so an insert/erase moves at most B
// elements whatever its rank -- a sorted vector's cost grows with the rank,
// and in real Binance data 10% of updates land > 1800 levels deep. Each leaf
// is structure-of-arrays (4 B keys, then 8 B quantities) so the in-leaf
// search is a fixed-length, branch-free, vectorisable count over B keys.
//
// A directory holds, in key order, each leaf's id, minimum key and size.
// Lookup gallops from the best end, so it costs O(log distance-from-best)
// leaves, not O(log n). apply_sorted() also exploits Binance sending every
// event best -> worst: the search for each level resumes where the previous
// one stopped (a "finger"), so a whole event is one monotone sweep.
//
// Leaves come from a pool and are recycled through a free list; leaves under
// 1/4 full merge with a neighbour, bounding memory to <= 4x the live levels.
// Steady state performs no heap allocation.
template <unsigned B = 64> class BlockSide
{
  static_assert(B >= 8 && B <= 1024 && std::has_single_bit(B));
  static constexpr Key key_max = std::numeric_limits<Key>::max();

  // Unused key slots [n, B) hold key_max so position() needs no i < n guard.
  // Sizes live in dir_n_ so a leaf is an exact number of cache lines.
  struct alignas(64) Leaf
  {
    std::array<Key, B> keys;
    std::array<Qty, B> qtys;
  };

public:
  explicit BlockSide(std::size_t capacity_hint = 8192)
  {
    const std::size_t leaves = capacity_hint * 2 / B + 16;
    pool_.reserve(leaves);
    free_.reserve(leaves);
    dir_id_.reserve(leaves);
    dir_min_.reserve(leaves);
    dir_n_.reserve(leaves);
  }

  void set(Key k, Qty q)
  {
    if (dir_min_.empty())
    {
      if (q != 0)
        insert_first(k, q);
      return;
    }
    apply_at(find_leaf(k, dir_min_.size() - 1), k, q);
  }

  void apply_sorted(std::span<const Level> batch)
  {
    std::size_t finger = 0;
    Key prev = 0; // no finger until a level has been placed
    for (const Level& l : batch)
    {
      if (dir_min_.empty())
      {
        if (l.qty != 0)
          insert_first(l.key, l.qty);
        prev = 0;
        continue;
      }
      // The finger is valid only while keys keep decreasing.
      const std::size_t last = dir_min_.size() - 1;
      const std::size_t li = find_leaf(l.key, l.key < prev ? std::min(finger, last) : last);
      apply_at(li, l.key, l.qty);
      // li + 1 is always >= the correct leaf for any smaller key, even after
      // a split (new leaf at li + 1) or a merge/removal (indices shift down).
      finger = li + 1;
      prev = l.key;
    }
  }

  // Bulk load into an empty side from a strictly descending level list (a
  // REST snapshot): leaves are filled to 3/4 so both inserts and deletes
  // have slack afterwards.
  void assign_sorted(std::span<const Level> levels)
  {
    constexpr std::uint16_t fill = B * 3 / 4;
    for (const Level& l : levels | std::views::reverse)
    {
      if (l.qty == 0)
        continue;
      if (dir_n_.empty() || dir_n_.back() == fill)
      {
        dir_id_.push_back(alloc_leaf());
        dir_min_.push_back(l.key);
        dir_n_.push_back(0);
      }
      Leaf& lf = pool_[dir_id_.back()];
      const std::uint16_t n = dir_n_.back()++;
      lf.keys[n] = l.key;
      lf.qtys[n] = l.qty;
      ++size_;
    }
  }

  void clear() noexcept
  {
    pool_.clear();
    free_.clear();
    dir_id_.clear();
    dir_min_.clear();
    dir_n_.clear();
    size_ = 0;
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
  [[nodiscard]] Level best() const noexcept
  {
    if (dir_id_.empty())
      return {};
    const Leaf& lf = pool_[dir_id_.back()];
    const std::uint32_t n = dir_n_.back();
    return {lf.keys[n - 1], lf.qtys[n - 1]};
  }

  template <class F> void for_each(F&& fn) const
  {
    for (std::size_t d = dir_id_.size(); d-- > 0;)
    {
      const Leaf& lf = pool_[dir_id_[d]];
      for (std::uint32_t i = dir_n_[d]; i-- > 0;)
        fn(Level{lf.keys[i], lf.qtys[i]});
    }
  }

  [[nodiscard]] std::size_t memory_bytes() const noexcept
  {
    return sizeof(*this) + pool_.capacity() * sizeof(Leaf) +
           (free_.capacity() + dir_id_.capacity() + dir_min_.capacity()) * sizeof(std::uint32_t) +
           dir_n_.capacity() * sizeof(std::uint16_t);
  }

private:
  // Last directory index in [0, start] whose min key is <= k, or 0.
  // Galloping from `start` towards worse prices, then branchless binary search.
  [[nodiscard]] std::size_t find_leaf(Key k, std::size_t start) const noexcept
  {
    std::size_t hi = start;
    if (dir_min_[hi] <= k)
      return hi;
    for (std::size_t step = 1;; step *= 2)
    {
      const std::size_t lo = hi >= step ? hi - step : 0;
      if (dir_min_[lo] <= k)
      {
        // Invariant dir_min_[a] <= k < dir_min_[a + len]; compiles to cmp + cmov.
        std::size_t a = lo;
        for (std::size_t len = hi - lo; len > 1;)
        {
          const std::size_t half = len / 2;
          a = dir_min_[a + half] <= k ? a + half : a;
          len -= half;
        }
        return a;
      }
      if (lo == 0)
        return 0;
      hi = lo;
    }
  }

  // Number of keys < k in the leaf: fixed trip count, no early exit, no i < n
  // guard (unused tail slots hold key_max, and key_max < k is always false).
  [[nodiscard]] static std::uint32_t position(const Leaf& lf, Key k) noexcept
  {
    std::uint32_t c = 0;
#pragma omp simd reduction(+ : c)
    for (std::uint32_t i = 0; i < B; ++i)
      c += static_cast<std::uint32_t>(lf.keys[i] < k);
    return c;
  }

  std::uint32_t alloc_leaf()
  {
    std::uint32_t id;
    if (!free_.empty())
    {
      id = free_.back();
      free_.pop_back();
    }
    else
    {
      id = static_cast<std::uint32_t>(pool_.size());
      pool_.emplace_back();
    }
    pool_[id].keys.fill(key_max);
    return id;
  }

  void insert_first(Key k, Qty q)
  {
    const std::uint32_t id = alloc_leaf();
    pool_[id].keys[0] = k;
    pool_[id].qtys[0] = q;
    dir_id_.push_back(id);
    dir_min_.push_back(k);
    dir_n_.push_back(1);
    size_ = 1;
  }

  void apply_at(std::size_t li, Key k, Qty q)
  {
    Leaf& lf = pool_[dir_id_[li]];
    const std::uint32_t j = position(lf, k);
    if (j < dir_n_[li] && lf.keys[j] == k)
    {
      if (q != 0)
        lf.qtys[j] = q;
      else
        erase_at(li, j);
    }
    else if (q != 0)
    {
      insert_at(li, j, k, q);
    }
  }

  void insert_at(std::size_t li, std::uint32_t j, Key k, Qty q)
  {
    if (dir_n_[li] == B)
    {
      // Split: the upper (better) half moves to a new leaf at li + 1.
      constexpr std::uint16_t half = B / 2;
      const std::uint32_t nid = alloc_leaf(); // may reallocate pool_: take refs after
      Leaf& old_leaf = pool_[dir_id_[li]];
      Leaf& new_leaf = pool_[nid];
      std::copy_n(old_leaf.keys.begin() + half, half, new_leaf.keys.begin());
      std::copy_n(old_leaf.qtys.begin() + half, half, new_leaf.qtys.begin());
      std::fill_n(old_leaf.keys.begin() + half, half, key_max);
      dir_n_[li] = half;
      const auto at = static_cast<std::ptrdiff_t>(li) + 1;
      dir_id_.insert(dir_id_.begin() + at, nid);
      dir_min_.insert(dir_min_.begin() + at, new_leaf.keys[0]);
      dir_n_.insert(dir_n_.begin() + at, half);
      if (j > half)
      {
        ++li;
        j -= half;
      }
    }
    Leaf& lf = pool_[dir_id_[li]];
    const std::uint32_t n = dir_n_[li]++;
    std::shift_right(lf.keys.begin() + j, lf.keys.begin() + n + 1, 1);
    std::shift_right(lf.qtys.begin() + j, lf.qtys.begin() + n + 1, 1);
    lf.keys[j] = k;
    lf.qtys[j] = q;
    if (j == 0)
      dir_min_[li] = k;
    ++size_;
  }

  void erase_at(std::size_t li, std::uint32_t j)
  {
    Leaf& lf = pool_[dir_id_[li]];
    const std::uint32_t n = dir_n_[li]--;
    std::shift_left(lf.keys.begin() + j, lf.keys.begin() + n, 1);
    std::shift_left(lf.qtys.begin() + j, lf.qtys.begin() + n, 1);
    lf.keys[n - 1] = key_max;
    --size_;
    if (n == 1)
      remove_dir(li);
    else
    {
      if (j == 0)
        dir_min_[li] = lf.keys[0];
      if (n - 1 < B / 4)
        try_merge(li);
    }
  }

  // Merge leaf li into its worse neighbour, or its better neighbour into it,
  // when the result stays <= 3/4 full (hysteresis against split/merge churn).
  void try_merge(std::size_t li)
  {
    constexpr std::uint32_t limit = B * 3 / 4;
    auto fits = [&](std::size_t d) { return std::uint32_t{dir_n_[d]} + dir_n_[d + 1] <= limit; };
    if (li > 0 && fits(li - 1))
      merge_into(li - 1);
    else if (li + 1 < dir_id_.size() && fits(li))
      merge_into(li);
  }

  // Append leaf d + 1 to leaf d, then drop d + 1.
  void merge_into(std::size_t d)
  {
    Leaf& dst = pool_[dir_id_[d]];
    const Leaf& src = pool_[dir_id_[d + 1]];
    const std::uint16_t dn = dir_n_[d];
    const std::uint16_t sn = dir_n_[d + 1];
    std::copy_n(src.keys.begin(), sn, dst.keys.begin() + dn);
    std::copy_n(src.qtys.begin(), sn, dst.qtys.begin() + dn);
    dir_n_[d] = static_cast<std::uint16_t>(dn + sn);
    remove_dir(d + 1);
  }

  void remove_dir(std::size_t li)
  {
    const auto at = static_cast<std::ptrdiff_t>(li);
    free_.push_back(dir_id_[li]);
    dir_id_.erase(dir_id_.begin() + at);
    dir_min_.erase(dir_min_.begin() + at);
    dir_n_.erase(dir_n_.begin() + at);
  }

  std::vector<Leaf> pool_;
  std::vector<std::uint32_t> free_;
  std::vector<std::uint32_t> dir_id_; // leaf ids, ascending key order
  std::vector<Key> dir_min_;          // min key per leaf, parallel to dir_id_
  std::vector<std::uint16_t> dir_n_;  // live level count per leaf, parallel to dir_id_
  std::size_t size_ = 0;
};

} // namespace depthbook
