#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "book/map_side.hpp"
#include "book_sync.hpp"
#include "depth_parser.hpp"
#include "order_book.hpp"
#include "sides.hpp"
#include "types.hpp"

using namespace depthbook;

// Replays a real capture (data/captures/btcusdt.*, recorded with
// `depthbook_live --record`, gitignored) through the full sync state machine and
// checks every structure ends identical to std::map. Skipped when absent.
TEMPLATE_LIST_TEST_CASE("real capture replays identically", "[capture]", depthbook::test::AllSides)
{
  const std::string base = DEPTHBOOK_CAPTURE_DIR "/btcusdt";
  if (!std::filesystem::exists(base + ".snapshot.json"))
    SKIP("no capture at " << base);
  std::ifstream sf(base + ".snapshot.json");
  std::stringstream ss;
  ss << sf.rdbuf();
  DepthMessage snap;
  REQUIRE(parse_depth(ss.str(), snap) == ParseStatus::ok);

  OrderBook<TestType> book(20000);
  OrderBook<StdMapSide> ref;
  BookSync sync(book);
  BookSync ref_sync(ref);
  std::ifstream ef(base + ".events.jsonl");
  std::string line;
  DepthMessage ev;
  bool requested = false;
  std::size_t applied = 0;
  while (std::getline(ef, line))
  {
    REQUIRE(parse_depth(line, ev) == ParseStatus::ok);
    const auto a = sync.on_update(ev);
    REQUIRE(a == ref_sync.on_update(ev));
    if (a == SyncAction::request_snapshot && !requested)
    {
      requested = true;
      REQUIRE(sync.on_snapshot(snap) == SnapshotAction::live);
      REQUIRE(ref_sync.on_snapshot(snap) == SnapshotAction::live);
    }
    REQUIRE(a != SyncAction::gap_resync);
    applied += a == SyncAction::applied ? 1 : 0;
    REQUIRE(book.top() == ref.top());
  }
  CHECK(applied > 0);
  std::vector<Level> x;
  std::vector<Level> y;
  book.bids().for_each([&](Level l) { x.push_back(l); });
  ref.bids().for_each([&](Level l) { y.push_back(l); });
  CHECK(x == y);
  x.clear();
  y.clear();
  book.asks().for_each([&](Level l) { x.push_back(l); });
  ref.asks().for_each([&](Level l) { y.push_back(l); });
  CHECK(x == y);
}
