#pragma once

#include <cstddef>
#include <flat_map>
#include <map>
#include <span>

#include "types.hpp"

namespace depthbook
{

// Baselines (and the test oracle): a standard ordered container per side,
// ascending by key so the best level is at the back.
//   std::map       red-black tree: O(log n), one heap node per level.
//   std::flat_map  sorted key and value vectors: O(log n) search, O(rank)
//                  shifting, contiguous. Best at the back means an update
//                  at rank r from the top moves only r elements.
template <class Map> class MapSide
{
public:
  explicit MapSide(std::size_t /*capacity_hint*/ = 0) {}

  void set(Key k, Qty q)
  {
    if (q == 0)
      levels_.erase(k);
    else
      levels_.insert_or_assign(k, q);
  }
  void apply_sorted(std::span<const Level> batch)
  {
    for (const Level& l : batch)
      set(l.key, l.qty);
  }
  void clear() noexcept { levels_.clear(); }
  [[nodiscard]] std::size_t size() const noexcept { return levels_.size(); }
  [[nodiscard]] bool empty() const noexcept { return levels_.empty(); }
  [[nodiscard]] Level best() const noexcept
  {
    return levels_.empty() ? Level{} : Level{levels_.rbegin()->first, levels_.rbegin()->second};
  }
  template <class F> void for_each(F&& fn) const
  {
    for (auto it = levels_.rbegin(); it != levels_.rend(); ++it)
      fn(Level{it->first, it->second});
  }
  [[nodiscard]] std::size_t memory_bytes() const noexcept
  {
    if constexpr (requires { levels_.keys(); })
      return sizeof(*this) + levels_.keys().capacity() * sizeof(Key) +
             levels_.values().capacity() * sizeof(Qty);
    else // libstdc++ _Rb_tree_node<pair<u32, i64>> is 48 B, plus ~16 B malloc overhead
      return sizeof(*this) + levels_.size() * 64;
  }

private:
  Map levels_;
};

using StdMapSide = MapSide<std::map<Key, Qty>>;
using FlatMapSide = MapSide<std::flat_map<Key, Qty>>;

} // namespace depthbook
