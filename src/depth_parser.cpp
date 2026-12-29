#include "depth_parser.hpp"

#include <simdjson.h>

#include <charconv>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#include "fixed_point.hpp"
#include "types.hpp"

namespace depthbook
{
namespace
{

// Validate a decoded level and side-normalise its key. Tick 0 and 2^32 - 1
// are rejected: a price of 0 is not tradable, and ask_key(0) is reserved.
bool make_level(std::uint64_t ticks, std::uint64_t qty, bool ask, Level& out) noexcept
{
  if (ticks == 0 || ticks >= std::numeric_limits<Ticks>::max() ||
      qty > static_cast<std::uint64_t>(std::numeric_limits<Qty>::max()))
    return false;
  const auto t = static_cast<Ticks>(ticks);
  out = {ask ? ask_key(t) : bid_key(t), static_cast<Qty>(qty)};
  return true;
}

// ---- fast path: Binance's compact form, every read bounds-checked ----------
bool lit(const char*& p, const char* end, std::string_view s) noexcept
{
  if (static_cast<std::size_t>(end - p) < s.size() || std::memcmp(p, s.data(), s.size()) != 0)
    return false;
  p += s.size();
  return true;
}

bool uint(const char*& p, const char* end, std::uint64_t& v) noexcept
{
  const auto [q, ec] = std::from_chars(p, end, v);
  p = q;
  return ec == std::errc{};
}

bool quoted_until(const char*& p, const char* end, std::string_view& s) noexcept
{
  const char* q = p; // not std::find: that becomes a libc memchr call, slower on short strings
  while (q != end && *q != '"')
    ++q;
  s = {p, q};
  p = q;
  return q != end;
}

// The N characters of s as the low bytes of a word, to compare against load8().
template <std::size_t N> consteval std::uint64_t word(const char (&s)[N])
{
  std::uint64_t v = 0;
  for (std::size_t i = 0; i + 1 < N; ++i)
    v |= std::uint64_t{static_cast<unsigned char>(s[i])} << (8 * i);
  return v;
}

[[gnu::always_inline]] inline std::uint64_t load8(const char* p) noexcept
{
  std::uint64_t v;
  std::memcpy(&v, p, 8);
  return v;
}

// Fast run: p is just past the opening [" of a level. Consumes levels while
// both numbers have Binance's shape. Returns true when it consumed the last
// level of the array (p is then past its "]), false when p is at a level it
// leaves to level(). One level reads at most 46 bytes from p. pw / qw predict
// the integer widths from level to level.
bool level_run(const char*& p, const char* end, Level*& out, bool ask) noexcept
{
  std::uint32_t pw = 5; // BTCUSDT prices have 5 integer digits
  std::uint32_t qw = 1;
  while (end - p >= 48)
  {
    const auto px = detail::parse_fixed_swar<price_decimals>(p, pw);
    const char* q = p + px.length;
    if (px.length == 0 || (load8(q) & 0xFFFFFF) != word("\",\""))
      return false;
    const auto qty = detail::parse_fixed_swar<qty_decimals>(q + 3, qw);
    q += 3 + qty.length;
    const std::uint64_t tail = load8(q);
    if (qty.length == 0 || (tail & 0xFFFF) != word("\"]") ||
        !make_level(px.value, qty.value, ask, *out))
      return false;
    ++out;
    if ((tail & 0xFFFFFFFFFF) != word("\"],[\"")) [[unlikely]]
    {
      p = q + 2;
      return true;
    }
    p = q + 5;
  }
  return false;
}

// One level of any width, p just past its opening [" : the last levels of a
// message and number shapes Binance does not send ("3.14").
bool level(const char*& p, const char* end, Level& out, bool ask) noexcept
{
  std::string_view px;
  std::string_view qty;
  if (!quoted_until(p, end, px) || !lit(p, end, "\",\"") || !quoted_until(p, end, qty) ||
      !lit(p, end, "\"]"))
    return false;
  const auto t = parse_decimal<price_decimals>(px);
  const auto q = parse_decimal<qty_decimals>(qty);
  return t && q && make_level(*t, *q, ask, out);
}

// [["px","qty"],...]. Every level takes >= 9 bytes (["1","1"]), so the
// remaining length bounds the count: size the vector once (no zeroing, see
// Levels), write through a pointer with no per-level capacity check, and
// trim at the end.
bool levels(const char*& p, const char* end, Levels& v, bool ask)
{
  if (!lit(p, end, "["))
    return false;
  if (lit(p, end, "]"))
    return true;
  v.resize(static_cast<std::size_t>(end - p) / 9 + 1);
  Level* out = v.data();
  if (!lit(p, end, "[\""))
    return false;
  for (;;)
  {
    if (!level_run(p, end, out, ask) && !level(p, end, *out++, ask))
      return false;
    if (lit(p, end, "]"))
      break;
    if (!lit(p, end, ",[\""))
      return false;
  }
  v.resize(static_cast<std::size_t>(out - v.data()));
  return true;
}

//   {"e":"depthUpdate","E":<n>,"s":"<sym>","U":<n>,"u":<n>,"b":[...],"a":[...]}
//   {"lastUpdateId":<n>,"bids":[...],"asks":[...]}
bool parse_fast(std::string_view json, DepthMessage& m)
{
  const char* p = json.data();
  const char* const end = p + json.size();
  std::uint64_t event_time = 0;
  std::string_view symbol;
  if (lit(p, end, R"({"e":"depthUpdate","E":)"))
  {
    if (!uint(p, end, event_time) || !lit(p, end, R"(,"s":")") || !quoted_until(p, end, symbol) ||
        !lit(p, end, R"(","U":)") || !uint(p, end, m.first_id) || !lit(p, end, R"(,"u":)") ||
        !uint(p, end, m.last_id) || !lit(p, end, R"(,"b":)") || !levels(p, end, m.bids, false) ||
        !lit(p, end, R"(,"a":)"))
      return false;
  }
  else if (!lit(p, end, R"({"lastUpdateId":)") || !uint(p, end, m.last_id) ||
           !lit(p, end, R"(,"bids":)") || !levels(p, end, m.bids, false) ||
           !lit(p, end, R"(,"asks":)"))
    return false;
  return levels(p, end, m.asks, true) && lit(p, end, "}") && p == end;
}

// ---- general path: simdjson On-Demand ---------------------------------------
using simdjson::ondemand::array;
using simdjson::ondemand::value;

ParseStatus simdjson_levels(value v, Levels& out, bool ask)
{
  array arr;
  if (v.get_array().get(arr))
    return ParseStatus::malformed;
  for (auto entry : arr)
  {
    array pair;
    if (entry.get_array().get(pair))
      return ParseStatus::malformed;
    std::string_view s[2];
    std::size_t i = 0;
    for (auto e : pair) // elements after the first two are ignored
    {
      if (i < 2 ? e.get_string().get(s[i]) != simdjson::SUCCESS : e.error() != simdjson::SUCCESS)
        return ParseStatus::malformed;
      ++i;
    }
    if (i < 2)
      return ParseStatus::malformed;
    const auto t = parse_decimal<price_decimals>(s[0]);
    const auto q = parse_decimal<qty_decimals>(s[1]);
    Level l{};
    if (!t || !q || !make_level(*t, *q, ask, l))
      return ParseStatus::bad_number;
    out.push_back(l);
  }
  return ParseStatus::ok;
}

} // namespace

const char* to_string(ParseStatus s) noexcept
{
  switch (s)
  {
  case ParseStatus::ok:
    return "ok";
  case ParseStatus::malformed:
    return "malformed";
  case ParseStatus::bad_number:
    return "bad_number";
  case ParseStatus::not_depth_event:
    return "not_depth_event";
  }
  return "?";
}

ParseStatus parse_depth(std::string_view json, DepthMessage& out)
{
  out.clear();
  if (parse_fast(json, out)) [[likely]]
    return ParseStatus::ok;
  return parse_depth_simdjson(json, out);
}

ParseStatus parse_depth_simdjson(std::string_view json, DepthMessage& out)
{
  out.clear();
  // On-Demand needs SIMDJSON_PADDING readable bytes past the document, which
  // a WebSocket frame buffer does not guarantee: copy into a padded buffer
  // (part of the measured cost on purpose).
  thread_local simdjson::ondemand::parser parser;
  thread_local std::string padded;
  if (padded.size() < json.size() + simdjson::SIMDJSON_PADDING)
    padded.resize(2 * json.size() + simdjson::SIMDJSON_PADDING);
  std::memcpy(padded.data(), json.data(), json.size());
  std::memset(padded.data() + json.size(), 0, simdjson::SIMDJSON_PADDING);
  simdjson::ondemand::document doc;
  simdjson::ondemand::object obj;
  if (parser.iterate(padded.data(), json.size(), padded.size()).get(doc) ||
      doc.get_object().get(obj))
    return ParseStatus::malformed;
  for (auto field : obj)
  {
    std::string_view key;
    value v;
    if (field.unescaped_key().get(key) || field.value().get(v))
      return ParseStatus::malformed;
    ParseStatus st = ParseStatus::ok;
    if (key == "b" || key == "bids")
      st = simdjson_levels(v, out.bids, false);
    else if (key == "a" || key == "asks")
      st = simdjson_levels(v, out.asks, true);
    else if (key == "U")
      st = v.get_uint64().get(out.first_id) ? ParseStatus::malformed : st;
    else if (key == "u" || key == "lastUpdateId")
      st = v.get_uint64().get(out.last_id) ? ParseStatus::malformed : st;
    else if (std::string_view type; key == "e")
      st = v.get_string().get(type) ? ParseStatus::malformed
           : type != "depthUpdate"  ? ParseStatus::not_depth_event
                                    : st;
    if (st != ParseStatus::ok)
      return st;
  }
  return doc.at_end() ? ParseStatus::ok : ParseStatus::malformed;
}

} // namespace depthbook
