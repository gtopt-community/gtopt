/**
 * @file      utf8_names.cpp
 * @brief     UTF-8 validation, decoding and suggestion ranking (utf8_names.hpp)
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <tuple>

#include <gtopt/constraint_parser.hpp>
#include <gtopt/utf8_names.hpp>

namespace gtopt
{

namespace
{

constexpr char32_t utf8_replacement_char = U'�';

/// Base letter of a Latin-1 Supplement code point (U+00C0..U+00FF),
/// lower-cased and without its accent; 0 when it is no letter to fold.
[[nodiscard]] constexpr char32_t utf8_latin1_fold(char32_t c) noexcept
{
  constexpr std::u32string_view table =
      U"aaaaaaæceeeeiiiidnooooo×ouuuuyþß"
      U"aaaaaaæceeeeiiiidnooooo÷ouuuuyþy";
  return (c >= 0xC0 && c <= 0xFF) ? table[c - 0xC0] : char32_t {0};
}

}  // namespace

std::u32string utf8_code_points(std::string_view text)
{
  std::u32string out;
  out.reserve(text.size());
  const auto n = text.size();
  std::size_t i = 0;
  while (i < n) {
    // a valid sequence at i is decoded; any invalid byte is one U+FFFD
    const auto rest = text.substr(i, std::min<std::size_t>(4, n - i));
    const auto c0 = static_cast<unsigned char>(rest[0]);
    std::size_t len = 1;
    if (c0 >= 0xC2U && c0 <= 0xDFU) {
      len = 2;
    } else if (c0 >= 0xE0U && c0 <= 0xEFU) {
      len = 3;
    } else if (c0 >= 0xF0U && c0 <= 0xF4U) {
      len = 4;
    }
    if (c0 < 0x80U) {
      out.push_back(static_cast<char32_t>(c0));
      ++i;
      continue;
    }
    if (len == 1 || len > rest.size()
        || find_invalid_utf8(rest.substr(0, len)).has_value())
    {
      out.push_back(utf8_replacement_char);
      ++i;
      continue;
    }
    // lead-byte payload bits: 5 / 4 / 3 for 2- / 3- / 4-byte sequences
    const unsigned lead_mask = 0x7FU >> len;
    auto cp = static_cast<char32_t>(c0 & lead_mask);
    for (std::size_t k = 1; k < len; ++k) {
      cp = (cp << 6U) | (static_cast<unsigned char>(rest[k]) & 0x3FU);
    }
    out.push_back(cp);
    i += len;
  }
  return out;
}

std::u32string fold_for_ranking(std::u32string_view cps)
{
  std::u32string out;
  out.reserve(cps.size());
  for (const char32_t c : cps) {
    if (c >= U'̀' && c <= U'ͯ') {
      continue;  // combining diacritical mark (NFD accent)
    }
    if (c >= U'A' && c <= U'Z') {
      out.push_back(c - U'A' + U'a');
    } else if (const auto f = utf8_latin1_fold(c); f != 0) {
      out.push_back(f);
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::size_t code_point_edit_distance(std::u32string_view a,
                                     std::u32string_view b)
{
  std::vector<std::size_t> prev(b.size() + 1);
  std::vector<std::size_t> cur(b.size() + 1);
  for (std::size_t j = 0; j <= b.size(); ++j) {
    prev[j] = j;
  }
  for (std::size_t i = 1; i <= a.size(); ++i) {
    cur[0] = i;
    for (std::size_t j = 1; j <= b.size(); ++j) {
      const std::size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
      cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + cost});
    }
    std::swap(prev, cur);
  }
  return prev[b.size()];
}

std::vector<std::string_view> closest_names(
    std::string_view target,
    std::span<const std::string_view> names,
    std::size_t max_names)
{
  const auto target_cps = utf8_code_points(target);
  const auto target_folded = fold_for_ranking(target_cps);
  using Scored = std::tuple<std::size_t, std::size_t, std::string_view>;
  std::vector<Scored> scored;
  scored.reserve(names.size());
  for (const auto name : names) {
    const auto cps = utf8_code_points(name);
    scored.emplace_back(
        code_point_edit_distance(target_folded, fold_for_ranking(cps)),
        code_point_edit_distance(target_cps, cps),
        name);
  }
  std::ranges::sort(scored);
  const auto keep = std::min(max_names, scored.size());
  std::vector<std::string_view> out;
  out.reserve(keep);
  for (const auto& s : scored | std::views::take(keep)) {
    out.push_back(std::get<2>(s));
  }
  return out;
}

}  // namespace gtopt
