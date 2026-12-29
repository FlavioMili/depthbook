#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <random>
#include <vector>

#include "order_book.hpp"
#include "sides.hpp"
#include "synthetic.hpp"
#include "types.hpp"

using namespace depthbook;

namespace
{
// Trivially correct reference: an ordered map, best = largest key.
struct Reference
{
  std::map<Key, Qty, std::greater<>> m;
  void set(Key k, Qty q)
  {
    if (q == 0)
      m.erase(k);
    else
      m[k] = q;
  }
  [[nodiscard]] std::vector<Level> dump() const
  {
    std::vector<Level> v;
    for (const auto& [k, q] : m)
      v.push_back({k, q});
    return v;
  }
};

template <class S> std::vector<Level> dump(const S& s)
{
  std::vector<Level> v;
  s.for_each([&](Level l) { v.push_back(l); });
  return v;
}

template <class S> void require_equal(const S& s, const Reference& ref)
{
  REQUIRE(s.size() == ref.m.size());
  REQUIRE(s.empty() == ref.m.empty());
  const Level b = s.best();
  if (ref.m.empty())
    REQUIRE(b.qty == 0);
  else
    REQUIRE(b == Level{ref.m.begin()->first, ref.m.begin()->second});
  REQUIRE(dump(s) == ref.dump());
}
} // namespace

TEMPLATE_LIST_TEST_CASE("side basics", "[book]", depthbook::test::AllSides)
{
  TestType s(64);
  CHECK(s.empty());
  CHECK(s.best().qty == 0);
  s.set(100, 5);
  s.set(90, 7);
  s.set(110, 1);
  CHECK(s.best() == Level{110, 1});
  CHECK(s.size() == 3);
  s.set(110, 2); // modify best
  CHECK(s.best() == Level{110, 2});
  s.set(110, 0); // delete best reveals next best
  CHECK(s.best() == Level{100, 5});
  s.set(95, 0); // delete a missing level is a no-op
  CHECK(s.size() == 2);
  s.set(90, 3); // modify away from the top
  CHECK(s.best() == Level{100, 5});
  CHECK(dump(s) == std::vector<Level>{{100, 5}, {90, 3}});
  s.set(100, 0);
  s.set(90, 0);
  CHECK(s.empty());
  CHECK(s.best().qty == 0);
  s.set(7, 7); // reusable after draining
  CHECK(s.best() == Level{7, 7});
  s.clear();
  CHECK(s.empty());
}

TEMPLATE_LIST_TEST_CASE("extreme keys", "[book]", depthbook::test::AllSides)
{
  TestType s(64);
  Reference ref;
  for (Key k : {Key{1}, Key{2}, Key{0xFFFFFFFEU}, Key{0xFFFFFFFDU}, Key{1U << 31}, Key{12345}})
  {
    s.set(k, k % 1000 + 1);
    ref.set(k, k % 1000 + 1);
    require_equal(s, ref);
  }
  for (Key k : {Key{0xFFFFFFFEU}, Key{1}, Key{1U << 31}})
  {
    s.set(k, 0);
    ref.set(k, 0);
    require_equal(s, ref);
  }
}

TEMPLATE_LIST_TEST_CASE("golden: sample snapshot + update", "[book]", depthbook::test::AllSides)
{
  OrderBook<TestType> book(64);
  const std::vector<Level> bids{{bid_key(10000000), 314000000}, {bid_key(9999000), 100000000}};
  const std::vector<Level> asks{{ask_key(10001000), 500000000}, {ask_key(10002000), 1500000000}};
  book.load_snapshot(bids, asks);
  CHECK(book.top() == TopOfBook{10000000, 314000000, 10001000, 500000000});
  const std::vector<Level> ub{{bid_key(10000000), 520000000}};
  const std::vector<Level> ua{{ask_key(10001000), 0}};
  book.apply(ub, ua);
  // best bid 100000.0 x 5.2, best ask 100020.0 x 15.0
  CHECK(book.top() == TopOfBook{10000000, 520000000, 10002000, 1500000000});
}

TEMPLATE_LIST_TEST_CASE("empty sides produce a zero top of book", "[book]",
                        depthbook::test::AllSides)
{
  OrderBook<TestType> book(16);
  CHECK(book.top() == TopOfBook{});
  const std::vector<Level> bids{{bid_key(5), 1}};
  book.apply(bids, {});
  CHECK(book.top() == TopOfBook{5, 1, 0, 0});
}

// Random single updates, mixing near-top and far-away keys and wide jumps
// so ladders shift windows both ways and blocks split and merge.
TEMPLATE_LIST_TEST_CASE("differential: random single updates", "[book][diff]",
                        depthbook::test::AllSides)
{
  for (std::uint64_t seed = 1; seed <= 6; ++seed)
  {
    TestType s(256);
    Reference ref;
    std::mt19937_64 rng(seed);
    Key centre = 1U << 30;
    for (int i = 0; i < 20000; ++i)
    {
      if (rng() % 2000 == 0)
        centre += static_cast<Key>(rng() % 200000) - 100000; // regime jump
      Key k = 0;
      switch (rng() % 4)
      {
      case 0:
        k = centre + static_cast<Key>(rng() % 64);
        break; // near top
      case 1:
        k = centre - static_cast<Key>(rng() % 5000);
        break; // body
      case 2:
        k = centre - static_cast<Key>(rng() % 400000);
        break; // deep tail
      default:
        k = ref.m.empty() ? centre : ref.m.begin()->first; // the current best
      }
      const Qty q = (rng() % 3 == 0) ? 0 : static_cast<Qty>(rng() % 1000 + 1);
      s.set(k, q);
      ref.set(k, q);
      REQUIRE(s.best() ==
              (ref.m.empty() ? Level{} : Level{ref.m.begin()->first, ref.m.begin()->second}));
      REQUIRE(s.size() == ref.m.size());
      if (i % 997 == 0)
        require_equal(s, ref);
    }
    require_equal(s, ref);
  }
}

// Whole synthetic events through apply_sorted (finger / merge paths), plus
// shuffled batches to exercise the out-of-order fallbacks.
TEMPLATE_LIST_TEST_CASE("differential: synthetic event stream", "[book][diff]",
                        depthbook::test::AllSides)
{
  for (std::size_t levels : {std::size_t{10}, std::size_t{300}, std::size_t{3000}})
  {
    auto st = synthetic::generate({.levels_per_side = levels, .events = 3000, .seed = levels});
    OrderBook<TestType> book(levels * 2);
    Reference rb;
    Reference ra;
    book.load_snapshot(st.snapshot.bids, st.snapshot.asks);
    for (const Level& l : st.snapshot.bids)
      rb.set(l.key, l.qty);
    for (const Level& l : st.snapshot.asks)
      ra.set(l.key, l.qty);
    require_equal(book.bids(), rb);
    require_equal(book.asks(), ra);
    std::mt19937 rng(static_cast<unsigned>(levels));
    for (std::size_t i = 0; i < st.events.size(); ++i)
    {
      auto& ev = st.events[i];
      if (i % 7 == 0)
        std::shuffle(ev.bids.begin(), ev.bids.end(), rng);
      book.apply(ev.bids, ev.asks);
      for (const Level& l : ev.bids)
        rb.set(l.key, l.qty);
      for (const Level& l : ev.asks)
        ra.set(l.key, l.qty);
      REQUIRE(book.bids().best() == Level{rb.m.begin()->first, rb.m.begin()->second});
      REQUIRE(book.asks().best() == Level{ra.m.begin()->first, ra.m.begin()->second});
      if (i % 500 == 0)
      {
        require_equal(book.bids(), rb);
        require_equal(book.asks(), ra);
      }
    }
    require_equal(book.bids(), rb);
    require_equal(book.asks(), ra);
  }
}

TEMPLATE_LIST_TEST_CASE("snapshot load replaces previous contents", "[book]",
                        depthbook::test::AllSides)
{
  OrderBook<TestType> book(64);
  const std::vector<Level> a{{bid_key(10), 1}, {bid_key(9), 1}};
  const std::vector<Level> b{{bid_key(20), 2}};
  book.load_snapshot(a, a);
  book.load_snapshot(b, {});
  CHECK(book.bids().size() == 1);
  CHECK(book.asks().empty());
  CHECK(book.top() == TopOfBook{20, 2, 0, 0});
  // unsorted snapshot input still loads correctly
  const std::vector<Level> unsorted{{bid_key(5), 1}, {bid_key(7), 2}, {bid_key(6), 3}};
  book.load_snapshot(unsorted, {});
  CHECK(dump(book.bids()) == std::vector<Level>{{7, 2}, {6, 3}, {5, 1}});
}
