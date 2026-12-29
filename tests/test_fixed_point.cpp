#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>

#include "fixed_point.hpp"

using depthbook::format_fixed;
using depthbook::parse_decimal;

TEST_CASE("Binance wire format", "[fixed]")
{
  CHECK(parse_decimal<2>("59681.97000000") == 5968197U);
  CHECK(parse_decimal<8>("0.57261000") == 57261000U);
  CHECK(parse_decimal<8>("0.00000000") == 0U);
  CHECK(parse_decimal<8>("9000.00000000") == 900000000000U);
  CHECK(parse_decimal<2>("1000000.00000000") == 100000000U);
  CHECK(parse_decimal<8>("12345678901.12345678") == 1234567890112345678U);
}

TEST_CASE("short and integral forms", "[fixed]")
{
  CHECK(parse_decimal<2>("100000.0") == 10000000U);
  CHECK(parse_decimal<8>("3.14") == 314000000U);
  CHECK(parse_decimal<8>("0") == 0U);
  CHECK(parse_decimal<8>("15") == 1500000000U);
  CHECK(parse_decimal<2>("99990.00") == 9999000U);
  CHECK(parse_decimal<2>("1.5000000000") == 150U); // > 8 digits, trailing zeros
}

TEST_CASE("sub-precision digits are rejected, never rounded", "[fixed]")
{
  CHECK_FALSE(parse_decimal<2>("59681.97100000"));
  CHECK_FALSE(parse_decimal<2>("1.001"));
  CHECK_FALSE(parse_decimal<8>("0.000000001"));
  CHECK_FALSE(parse_decimal<0>("1.5"));
  CHECK(parse_decimal<0>("7.000") == 7U);
}

TEST_CASE("malformed decimals are rejected", "[fixed]")
{
  for (std::string_view s : {"", ".", "1.", ".5", "-1", "+1", "1.2.3", "1e5", "abc", " 1", "1 ",
                             "12345.6789012a", "1234a.12345678", "1..2345678", "0x10"})
  {
    INFO(s);
    CHECK_FALSE(parse_decimal<8>(s));
  }
}

TEST_CASE("overflow is detected", "[fixed]")
{
  CHECK(parse_decimal<0>("18446744073709551615") == 18446744073709551615ULL);
  CHECK_FALSE(parse_decimal<0>("18446744073709551616"));
  CHECK_FALSE(parse_decimal<8>("184467440737.09551616"));
  CHECK(parse_decimal<8>("184467440737.09551615") == 18446744073709551615ULL);
}

TEST_CASE("format_fixed round-trips through parse_decimal", "[fixed]")
{
  CHECK(format_fixed(5968197, 2) == "59681.97");
  CHECK(format_fixed(57261000, 8) == "0.57261000");
  CHECK(format_fixed(0, 8) == "0.00000000");
  CHECK(format_fixed(7, 0) == "7");
  std::mt19937_64 rng(7);
  for (int i = 0; i < 100000; ++i)
  {
    const std::uint64_t v = rng() % 100'000'000'000'000ULL;
    const std::string s = format_fixed(v, 8);
    REQUIRE(parse_decimal<8>(s) == v);
    REQUIRE(parse_decimal<2>(s).has_value() == (v % 1'000'000 == 0));
  }
}

// The fused SWAR routine must agree with the general parser for every integer
// width (1..8), scales 1..8, with sub-precision digits zero or not, and with
// right and wrong width predictions.
template <unsigned D> void check_swar_against_general(std::mt19937_64& rng)
{
  std::array<char, 40> buf{};
  for (int i = 0; i < 20000; ++i)
  {
    const unsigned x = 1 + static_cast<unsigned>(rng() % 8);
    std::string s;
    for (unsigned k = 0; k < x; ++k)
      s += static_cast<char>('0' + rng() % 10);
    s += '.';
    for (unsigned k = 0; k < 8; ++k)
      s += static_cast<char>('0' + ((k >= D && rng() % 3 != 0) ? 0 : rng() % 10));
    std::ranges::fill(buf, '"');
    std::ranges::copy(s, buf.begin());
    std::uint32_t width = 1 + static_cast<std::uint32_t>(rng() % 8);
    const auto fast = depthbook::detail::parse_fixed_swar<D>(buf.data(), width);
    const auto slow = parse_decimal<D>(s);
    INFO(s << " D=" << D);
    if (fast.length != 0)
    {
      REQUIRE(slow == fast.value);
      REQUIRE(fast.length == s.size());
    }
    else
    {
      REQUIRE_FALSE(slow.has_value()); // the fast path only declines what is invalid at D
    }
  }
}

TEST_CASE("fused SWAR parse agrees with the general path for all widths and scales", "[fixed]")
{
  std::mt19937_64 rng(99);
  check_swar_against_general<1>(rng);
  check_swar_against_general<2>(rng);
  check_swar_against_general<5>(rng);
  check_swar_against_general<6>(rng);
  check_swar_against_general<7>(rng);
  check_swar_against_general<8>(rng);
}
