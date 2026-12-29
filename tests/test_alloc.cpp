#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include "alloc_counter.hpp"
#include "book/block_side.hpp"
#include "book/ladder_side.hpp"
#include "book/map_side.hpp"
#include "depth_parser.hpp"
#include "order_book.hpp"
#include "synthetic.hpp"

#include <cstddef>
#include <tuple>

using namespace depthbook;

// After a warm-up pass (pools populated, vectors at their high-water mark),
// parsing + applying a second pass over the same kind of traffic must not
// touch the heap. std::map is excluded: it allocates per node by design.
using NonAllocatingSides = std::tuple<FlatMapSide, LadderSide<16>, BlockSide<64>>;

TEMPLATE_LIST_TEST_CASE("steady state performs zero heap allocations", "[alloc]",
                        NonAllocatingSides)
{
  auto st =
      synthetic::generate({.levels_per_side = 5000, .events = 4000, .seed = 11, .make_json = true});
  DepthMessage msg;
  OrderBook<TestType> book(20000);
  REQUIRE(parse_depth(st.snapshot_json, msg) == ParseStatus::ok);
  book.load_snapshot(msg.bids, msg.asks);
  for (const auto& j : st.events_json) // warm-up
  {
    REQUIRE(parse_depth(j, msg) == ParseStatus::ok);
    book.apply(msg.bids, msg.asks);
  }
  // Replay the same events again from the same snapshot: identical sizes, so
  // the high-water marks are already reached.
  REQUIRE(parse_depth(st.snapshot_json, msg) == ParseStatus::ok);
  book.load_snapshot(msg.bids, msg.asks);
  const std::size_t before = test::allocation_count();
  for (const auto& j : st.events_json)
  {
    (void)parse_depth(j, msg);
    book.apply(msg.bids, msg.asks);
  }
  CHECK(test::allocation_count() == before);
}
