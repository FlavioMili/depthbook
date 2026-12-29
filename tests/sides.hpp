#pragma once

#include <tuple>

#include "book/block_side.hpp"
#include "book/ladder_side.hpp"
#include "book/map_side.hpp"

namespace depthbook::test
{
// Every side structure under test. Small ladder windows and small leaves are
// included on purpose: they force window shifts, splits and merges.
using AllSides = std::tuple<StdMapSide, FlatMapSide, LadderSide<8>, LadderSide<12>, LadderSide<16>,
                            BlockSide<8>, BlockSide<64>>;
} // namespace depthbook::test
