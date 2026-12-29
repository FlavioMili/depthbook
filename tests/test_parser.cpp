#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ios>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <string_view>

#include "depth_parser.hpp"
#include "synthetic.hpp"
#include "types.hpp"

using namespace depthbook;

namespace
{
std::string slurp(const std::string& path)
{
  std::ifstream f(path, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

void require_same(const DepthMessage& a, const DepthMessage& b)
{
  REQUIRE(a.first_id == b.first_id);
  REQUIRE(a.last_id == b.last_id);
  REQUIRE(a.bids == b.bids);
  REQUIRE(a.asks == b.asks);
}
} // namespace

TEST_CASE("sample snapshot and update parse", "[parser]")
{
  DepthMessage m;
  REQUIRE(parse_depth(slurp(DEPTHBOOK_TEST_DATA_DIR "/sample_snapshot.json"), m) ==
          ParseStatus::ok);
  CHECK(m.bids == Levels{{bid_key(10000000), 314000000}, {bid_key(9999000), 100000000}});
  CHECK(m.asks == Levels{{ask_key(10001000), 500000000}, {ask_key(10002000), 1500000000}});
  CHECK(m.last_id == 0);

  REQUIRE(parse_depth(slurp(DEPTHBOOK_TEST_DATA_DIR "/sample_update.json"), m) == ParseStatus::ok);
  CHECK_FALSE(m.has_update_ids());
  CHECK(m.bids == Levels{{bid_key(10000000), 520000000}});
  CHECK(m.asks == Levels{{ask_key(10001000), 0}});
}

TEST_CASE("real Binance message shape", "[parser]")
{
  const std::string_view msg =
      R"({"e":"depthUpdate","E":1796039069314,"s":"BTCUSDT","U":103973252999,"u":103973253007,)"
      R"("b":[["59630.00000000","0.61549000"],["59629.71000000","0.00000000"]],"a":[["59630.01000000","4.39523000"]]})";
  DepthMessage m;
  REQUIRE(parse_depth(msg, m) == ParseStatus::ok);
  CHECK(m.first_id == 103973252999U);
  CHECK(m.last_id == 103973253007U);
  CHECK(m.bids == Levels{{bid_key(5963000), 61549000}, {bid_key(5962971), 0}});
  CHECK(m.asks == Levels{{ask_key(5963001), 439523000}});

  DepthMessage m2;
  REQUIRE(parse_depth_simdjson(msg, m2) == ParseStatus::ok);
  require_same(m, m2);
}

TEST_CASE("REST snapshot shape", "[parser]")
{
  const std::string_view msg =
      R"({"lastUpdateId":103972843451,"bids":[["59681.97000000","1.18868000"]],"asks":[["59681.98000000","1.24113000"]]})";
  DepthMessage m;
  REQUIRE(parse_depth(msg, m) == ParseStatus::ok);
  CHECK(m.first_id == 0);
  CHECK(m.last_id == 103972843451U);
  CHECK(m.bids.size() == 1);
  CHECK(m.asks.size() == 1);
}

TEST_CASE("key order, whitespace, unknown keys and empty sides", "[parser]")
{
  const std::string_view msg =
      " {\n \"a\" : [ ] , \"x\":{\"y\":[1,\"]\"]}, \"u\" : 5,\t\"b\":[[\"1.5\" , \"2\", []]], "
      "\"U\":3 , \"E\":null }\n";
  DepthMessage m;
  REQUIRE(parse_depth(msg, m) == ParseStatus::ok);
  CHECK(m.first_id == 3);
  CHECK(m.last_id == 5);
  CHECK(m.asks.empty());
  CHECK(m.bids == Levels{{bid_key(150), 200000000}});
}

TEST_CASE("malformed and invalid messages are rejected", "[parser]")
{
  DepthMessage m;
  CHECK(parse_depth(R"({"e":"trade","b":[]})", m) == ParseStatus::not_depth_event);
  CHECK(parse_depth(R"({"b":[["1.001","1"]]})", m) == ParseStatus::bad_number); // sub-tick price
  CHECK(parse_depth(R"({"b":[["0.00","1"]]})", m) == ParseStatus::bad_number);  // zero price
  CHECK(parse_depth(R"({"b":[["42949672.95","1"]]})", m) ==
        ParseStatus::bad_number); // > 32-bit ticks
  CHECK(parse_depth(R"({"b":[["1","-1"]]})", m) == ParseStatus::bad_number);
  // Same errors inside an otherwise compact Binance event (fast path declines, general path
  // decides).
  CHECK(parse_depth(R"({"e":"depthUpdate","E":1,"s":"X","U":1,"u":2,"b":[["1.001","1"]],"a":[]})",
                    m) == ParseStatus::bad_number);
  for (std::string_view bad :
       {"", "{", "}", "[]", R"({"b":[["1","1"]})", R"({"b":[["1"]]})", R"({"b":[["1","1"],]})",
        R"({"u":})", R"({"u":-1})", R"({"b":[[1,"1"]]})", R"({"b":[["1","1"]]} x)",
        R"({"e":"depthUpdate","E":1,"s":"X","U":1,"u":2,"b":[["1","1"]],"a":[]} x)"})
  {
    INFO(bad);
    CHECK(parse_depth(bad, m) != ParseStatus::ok);
  }
}

TEST_CASE("fast path and simdjson agree on a synthetic stream", "[parser]")
{
  auto s =
      synthetic::generate({.levels_per_side = 2000, .events = 2000, .seed = 3, .make_json = true});
  DepthMessage a;
  DepthMessage b;
  REQUIRE(parse_depth(s.snapshot_json, a) == ParseStatus::ok);
  REQUIRE(parse_depth_simdjson(s.snapshot_json, b) == ParseStatus::ok);
  require_same(a, b);
  require_same(a, s.snapshot);
  for (std::size_t i = 0; i < s.events.size(); ++i)
  {
    REQUIRE(parse_depth(s.events_json[i], a) == ParseStatus::ok);
    REQUIRE(parse_depth_simdjson(s.events_json[i], b) == ParseStatus::ok);
    require_same(a, b);
    require_same(a, s.events[i]);
  }
}

TEST_CASE("random truncation and byte flips never crash and agree with simdjson", "[parser]")
{
  auto s =
      synthetic::generate({.levels_per_side = 50, .events = 200, .seed = 9, .make_json = true});
  DepthMessage a;
  DepthMessage b;
  std::mt19937 rng(1);
  // DEPTHBOOK_FUZZ_ROUNDS raises the mutation count (e.g. 2000 under ASan).
  const char* env = std::getenv("DEPTHBOOK_FUZZ_ROUNDS");
  const int fuzz_rounds = env != nullptr ? std::atoi(env) : 20;
  for (const std::string& base : s.events_json)
  {
    for (int t = 0; t < fuzz_rounds; ++t)
    {
      std::string m = base;
      if (t % 2 == 0)
        m.resize(rng() % m.size());
      else
        m[rng() % m.size()] = "0123456789.,[]{}\":ab "[rng() % 21];
      // Parse a heap copy of exactly m.size() bytes so ASan catches over-reads.
      const std::unique_ptr<char[]> exact(new char[m.size()]);
      std::memcpy(exact.get(), m.data(), m.size());
      const auto st = parse_depth({exact.get(), m.size()}, a);
      // The fast path may accept what strict JSON rejects (e.g. leading zeros
      // in an id), never the other way round, and never with other values.
      if (parse_depth_simdjson(m, b) == ParseStatus::ok)
      {
        REQUIRE(st == ParseStatus::ok);
        require_same(a, b);
      }
    }
  }
}
