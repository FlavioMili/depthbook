#pragma once

#include <cstdint>
#include <string_view>

#include "types.hpp"

namespace depthbook
{

// One parsed message: a diff `depthUpdate` event or a REST snapshot. Levels
// are side-normalised keys in wire order (best -> worst for Binance). Reuse
// one message across calls: once its vectors reach their high-water mark,
// parsing allocates nothing.
struct DepthMessage
{
  UpdateId first_id = 0; // U; 0 when absent (REST snapshot)
  UpdateId last_id = 0;  // u, or lastUpdateId for a snapshot; 0 when absent
  Levels bids;
  Levels asks;

  void clear() noexcept
  {
    first_id = last_id = 0;
    bids.clear();
    asks.clear();
  }
  [[nodiscard]] bool has_update_ids() const noexcept { return first_id != 0 && last_id != 0; }
};

enum class ParseStatus : std::uint8_t
{
  ok,
  malformed,       // not valid JSON, or not the shape of a depth message
  bad_number,      // price/quantity not representable exactly in ticks / 1e-8 units
  not_depth_event, // "e" present but not "depthUpdate"
};

[[nodiscard]] const char* to_string(ParseStatus s) noexcept;

// Parse a depth event or REST snapshot. Messages in Binance's exact compact
// form take a hand-written fast path (fixed key order, SWAR decimals, no
// allocation); anything else -- other key orders, whitespace, unknown keys,
// errors -- is handled by parse_depth_simdjson, so the result never depends
// on which path ran. On failure `out` is unspecified and must not be applied.
[[nodiscard]] ParseStatus parse_depth(std::string_view json, DepthMessage& out);

// General path alone (simdjson On-Demand): the fallback above, and the
// baseline the fast path is benchmarked against.
[[nodiscard]] ParseStatus parse_depth_simdjson(std::string_view json, DepthMessage& out);

} // namespace depthbook
