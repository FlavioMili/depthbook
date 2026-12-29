#include <catch2/catch_test_macros.hpp>

#include "book/block_side.hpp"
#include "book_sync.hpp"
#include "depth_parser.hpp"
#include "order_book.hpp"
#include "types.hpp"

using namespace depthbook;

namespace
{
using Book = OrderBook<BlockSide<64>>;

DepthMessage ev(UpdateId U, UpdateId u, Ticks bid_px = 0, Qty bid_qty = 0)
{
  DepthMessage m;
  m.first_id = U;
  m.last_id = u;
  if (bid_px != 0)
    m.bids.push_back({bid_key(bid_px), bid_qty});
  return m;
}

DepthMessage snap(UpdateId id, Ticks bid_px = 100, Qty bid_qty = 1)
{
  DepthMessage m;
  m.last_id = id;
  m.bids.push_back({bid_key(bid_px), bid_qty});
  return m;
}
} // namespace

TEST_CASE("first event requests a snapshot, later ones are buffered", "[sync]")
{
  Book book;
  BookSync sync(book);
  CHECK(sync.on_update(ev(10, 12)) == SyncAction::request_snapshot);
  CHECK(sync.on_update(ev(13, 15)) == SyncAction::buffered);
  CHECK_FALSE(sync.live());
  CHECK(sync.buffered() == 2);
}

TEST_CASE("snapshot older than the first buffered U is refetched", "[sync]")
{
  Book book;
  BookSync sync(book);
  (void)sync.on_update(ev(10, 12));
  CHECK(sync.on_snapshot(snap(9)) == SnapshotAction::refetch);
  CHECK_FALSE(sync.live());
  CHECK(sync.on_snapshot(snap(10)) == SnapshotAction::live); // lastUpdateId == U is fine
}

TEST_CASE("buffered events: drop u <= lastUpdateId, apply the rest", "[sync]")
{
  Book book;
  BookSync sync(book);
  (void)sync.on_update(ev(10, 12, 101, 5)); // entirely before the snapshot: dropped
  (void)sync.on_update(ev(13, 15, 102, 6)); // straddles lastUpdateId = 14
  (void)sync.on_update(ev(16, 18, 103, 7));
  REQUIRE(sync.on_snapshot(snap(14)) == SnapshotAction::live);
  CHECK(sync.local_id() == 18);
  CHECK(book.top().bid_price == 103);
  CHECK(book.bids().size() == 3); // 100 (snapshot), 102, 103 -- not 101
}

TEST_CASE("first-event bracket boundaries", "[sync]")
{
  SECTION("U == lastUpdateId + 1 is accepted")
  {
    Book book;
    BookSync sync(book);
    (void)sync.on_update(ev(11, 12));
    CHECK(sync.on_snapshot(snap(10)) == SnapshotAction::refetch); // 10 < U=11
    CHECK(sync.on_snapshot(snap(11)) == SnapshotAction::live);
  }
  SECTION("u == lastUpdateId is dropped, next must connect")
  {
    Book book;
    BookSync sync(book);
    (void)sync.on_update(ev(8, 10, 101, 1));
    (void)sync.on_update(ev(11, 12, 102, 1));
    REQUIRE(sync.on_snapshot(snap(10)) == SnapshotAction::live);
    CHECK(sync.local_id() == 12);
    CHECK(book.bids().size() == 2); // 100 + 102
  }
  SECTION("first remaining event does not reach lastUpdateId + 1: gap")
  {
    Book book;
    BookSync sync(book);
    (void)sync.on_update(ev(10, 11));
    (void)sync.on_update(ev(15, 16)); // 12..14 missing
    CHECK(sync.on_snapshot(snap(12)) == SnapshotAction::gap_resync);
    CHECK_FALSE(sync.live());
    CHECK(book.bids().empty());
  }
}

TEST_CASE("live: stale ignored, contiguous applied, gap resyncs", "[sync]")
{
  Book book;
  BookSync sync(book);
  (void)sync.on_update(ev(5, 6));
  REQUIRE(sync.on_snapshot(snap(6)) == SnapshotAction::live);
  CHECK(sync.on_update(ev(5, 6)) == SyncAction::ignored_stale); // u == local
  CHECK(sync.on_update(ev(3, 4)) == SyncAction::ignored_stale);
  CHECK(sync.on_update(ev(7, 9, 200, 3)) == SyncAction::applied);
  CHECK(book.top().bid_price == 200);
  CHECK(sync.on_update(ev(8, 11)) == SyncAction::applied); // overlap U <= local+1 <= u
  CHECK(sync.local_id() == 11);
  CHECK(sync.on_update(ev(13, 14)) == SyncAction::gap_resync); // 12 missing
  CHECK_FALSE(sync.live());
  CHECK(book.bids().empty());
  CHECK(sync.buffered() == 1); // the gap event starts the new buffer
  CHECK(sync.on_update(ev(15, 16)) == SyncAction::buffered);
  // recovery
  REQUIRE(sync.on_snapshot(snap(14, 300, 9)) == SnapshotAction::live);
  CHECK(sync.local_id() == 16);
  CHECK(book.top().bid_price == 300);
  CHECK(sync.on_update(ev(17, 17)) == SyncAction::applied);
}

TEST_CASE("events without ids cannot be sequenced", "[sync]")
{
  Book book;
  BookSync sync(book);
  DepthMessage no_ids;
  CHECK(sync.on_update(no_ids) == SyncAction::buffered);
  CHECK(sync.buffered() == 0);
  (void)sync.on_update(ev(1, 1));
  REQUIRE(sync.on_snapshot(snap(1)) == SnapshotAction::live);
  CHECK(sync.on_update(no_ids) == SyncAction::gap_resync);
}
