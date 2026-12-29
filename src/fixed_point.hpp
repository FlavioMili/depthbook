#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

// Exact decimal <-> fixed-point integer conversion: a value is stored as
// value * 10^D, and any non-zero digit beyond D decimals is rejected, never
// rounded. No floating point, no locale, no allocation.

namespace depthbook
{

static_assert(std::endian::native == std::endian::little,
              "SWAR digit parsing assumes little endian");

inline constexpr std::array<std::uint64_t, 9> pow10 = {
    1, 10, 100, 1'000, 10'000, 100'000, 1'000'000, 10'000'000, 100'000'000};

namespace detail
{

// True when all 8 bytes are ASCII digits. Lemire, "Quickly identifying a
// sequence of digits in a string of characters" (2018), as used in simdjson.
[[nodiscard]] [[gnu::always_inline]] inline bool is_eight_digits(std::uint64_t v) noexcept
{
  return ((v & 0xF0F0F0F0F0F0F0F0ULL) |
          (((v + 0x0606060606060606ULL) & 0xF0F0F0F0F0F0F0F0ULL) >> 4)) == 0x3333333333333333ULL;
}

// Value of 8 ASCII digits with three multiplies. Lemire, "Quickly parsing
// eight digits" (2018).
[[nodiscard]] [[gnu::always_inline]] inline std::uint32_t
eight_digits_value(std::uint64_t v) noexcept
{
  v = ((v & 0x0F0F0F0F0F0F0F0FULL) * 2561) >> 8;
  v = ((v & 0x00FF00FF00FF00FFULL) * 6553601) >> 16;
  return static_cast<std::uint32_t>(((v & 0x0000FFFF0000FFFFULL) * 42949672960001ULL) >> 32);
}

} // namespace detail

// General path: "<digits>[.<digits>]" at scale 10^D. Handles any width, e.g.
// "3.14" and "0", and gives the precise verdict on everything the
// SWAR path declines. Binance's "<int>.<8 digits>" converts its fraction with
// one SWAR step read from inside the string (no padding needed).
template <unsigned D>
[[nodiscard]] std::optional<std::uint64_t> parse_decimal(std::string_view s) noexcept
{
  static_assert(D < pow10.size());
  // A plain loop: on strings this short, a libc memchr call (what find('.')
  // becomes) costs more than the scan.
  std::size_t dot = 0;
  while (dot < s.size() && s[dot] != '.')
    ++dot;
  dot = dot == s.size() ? std::string_view::npos : dot;
  const std::string_view whole_s = s.substr(0, dot);
  const std::string_view frac_s = dot == std::string_view::npos ? "" : s.substr(dot + 1);
  std::uint64_t whole = 0;
  // from_chars on an unsigned type rejects "", signs, spaces and overflow.
  const auto [end, ec] = std::from_chars(whole_s.data(), whole_s.data() + whole_s.size(), whole);
  if (ec != std::errc{} || end != whole_s.data() + whole_s.size() ||
      (dot != std::string_view::npos && frac_s.empty()))
    return std::nullopt;
  std::uint64_t frac = 0;
  std::uint64_t raw = 0;
  if (frac_s.size() == 8)
    std::memcpy(&raw, frac_s.data(), 8);
  if (frac_s.size() == 8 && detail::is_eight_digits(raw))
  {
    frac = detail::eight_digits_value(raw);
    if (frac % pow10[8 - D] != 0) // compile-time divisor: a multiply
      return std::nullopt;        // sub-precision digit: never round
    frac /= pow10[8 - D];
  }
  else
  {
    const std::size_t kept = std::min<std::size_t>(D, frac_s.size());
    if (!std::ranges::all_of(frac_s, [](char c) { return c >= '0' && c <= '9'; }) ||
        !std::ranges::all_of(frac_s.substr(kept), [](char c) { return c == '0'; }))
      return std::nullopt;
    for (const char c : frac_s.substr(0, kept))
      frac = frac * 10 + static_cast<std::uint64_t>(c - '0');
    frac *= pow10[D - kept];
  }
  if (whole > (std::numeric_limits<std::uint64_t>::max() - frac) / pow10[D])
    return std::nullopt;
  return whole * pow10[D] + frac;
}

// "<int>.<d digits>" (no '.' when d == 0).
[[nodiscard]] inline std::string format_fixed(std::uint64_t v, unsigned d)
{
  return d == 0 ? std::to_string(v) : std::format("{}.{:0{}}", v / pow10[d], v % pow10[d], d);
}

namespace detail
{

struct FixedD
{
  std::uint64_t value;
  std::uint32_t length; // bytes consumed; 0 = declined
};

// Fused fast path for Binance's wire shape "<1..8 digits>.<8 digits>" at p,
// with at least 17 readable bytes. Returns the value at scale 10^D and the
// length consumed, or length 0 when the shape does not match or a digit
// below 10^-D is non-zero (the caller then uses parse_decimal, which gives
// the precise verdict).
//
// `width` predicts the number of integer digits and is updated in place.
// Consecutive prices almost always have the same width, so checking
// p[width] == '.' first turns a data-dependent ctz -> address chain into a
// well-predicted branch.
//
// When integer digits + D fit in 8 (BTCUSDT price: 5 + 2) the '.' is spliced
// out of the two 8-byte words and the value comes from ONE SWAR conversion;
// otherwise two conversions are combined.
template <unsigned D>
[[nodiscard]] [[gnu::always_inline]] inline FixedD parse_fixed_swar(const char* p,
                                                                    std::uint32_t& width) noexcept
{
  static_assert(D >= 1 && D <= 8);
  constexpr std::uint64_t zeros = 0x3030303030303030ULL; // "00000000"
  std::uint64_t head;
  std::memcpy(&head, p, 8);
  std::uint32_t x = width;
  if (p[x] != '.') [[unlikely]]
  {
    // High bit of each byte that is NOT an ASCII digit; all 8 digits means '.' at p[8].
    const std::uint64_t t = head ^ zeros;
    const std::uint64_t non_digit = ((t + 0x7676767676767676ULL) | t) & 0x8080808080808080ULL;
    x = non_digit == 0 ? 8 : static_cast<std::uint32_t>(std::countr_zero(non_digit)) / 8;
    if (x == 0 || p[x] != '.')
      return {0, 0}; // no integer digit, or more than 8 of them
    width = x;
  }
  std::uint64_t frac;
  std::memcpy(&frac, p + x + 1, 8);
  if (D == 8 && x == 1)
  {
    // Most quantities are below 10: one digit needs no second conversion.
    const std::uint64_t digit = (head & 0xFF) - '0';
    if (digit > 9 || !is_eight_digits(frac))
      return {0, 0};
    return {digit * pow10[8] + eight_digits_value(frac), 10};
  }
  // Integer digits right-aligned in 8 bytes, left-padded with '0'.
  const std::uint64_t ints = (head << (8 * (8 - x))) | (x < 8 ? zeros >> (8 * x) : 0);
  if constexpr (D < 8)
  {
    if ((frac >> (8 * D)) != (zeros >> (8 * D))) // digits below 10^-D must be '0'
      return {0, 0};
    if (x + D <= 8)
    {
      // Drop D pad bytes from ints and put the D significant fraction digits
      // in the top D bytes: one word holding x + D digits, left-padded.
      const std::uint64_t word = (ints >> (8 * D)) | (frac << (8 * (8 - D)));
      if (!is_eight_digits(word))
        return {0, 0};
      return {eight_digits_value(word), x + 9};
    }
  }
  if (!is_eight_digits(ints) || !is_eight_digits(frac))
    return {0, 0};
  return {std::uint64_t{eight_digits_value(ints)} * pow10[D] +
              eight_digits_value(frac) / pow10[8 - D],
          x + 9};
}

} // namespace detail
} // namespace depthbook
