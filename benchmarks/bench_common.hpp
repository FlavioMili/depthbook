#pragma once

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "book/block_side.hpp"
#include "book/ladder_side.hpp"
#include "book/map_side.hpp"

namespace depthbook::bench
{

// Name shown in tables for every structure under comparison.
template <class S> inline constexpr const char* side_name = "?";
template <> inline constexpr const char* side_name<StdMapSide> = "std::map";
template <> inline constexpr const char* side_name<FlatMapSide> = "std::flat_map";
template <> inline constexpr const char* side_name<BlockSide<64>> = "blocks 64";
template <> inline constexpr const char* side_name<LadderSide<14>> = "ladder 2^14+blocks";
template <> inline constexpr const char* side_name<LadderSide<16>> = "ladder 2^16+blocks";

struct Capture
{
  std::string snapshot;
  std::vector<std::string> events;
  [[nodiscard]] bool ok() const { return !snapshot.empty() && !events.empty(); }
};

inline Capture load_capture(const std::string& base)
{
  Capture c;
  if (!std::filesystem::exists(base + ".snapshot.json"))
    return c;
  std::ifstream sf(base + ".snapshot.json");
  std::stringstream ss;
  ss << sf.rdbuf();
  c.snapshot = ss.str();
  std::ifstream ef(base + ".events.jsonl");
  for (std::string line; std::getline(ef, line);)
    if (!line.empty())
      c.events.push_back(std::move(line));
  return c;
}

} // namespace depthbook::bench
