/**
 * @file      utf8_names.hpp
 * @brief     UTF-8 helpers: validation, code-point decoding and the
 *            accent-insensitive ranking of "did you mean ...?" hints
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Element names are UTF-8 (Spanish names such as "Colbún", "Ñuble" or
 * "Los Ángeles" are common).  Name lookups compare bytes exactly; these
 * helpers never change that.  They serve the diagnostics only: the edit
 * distance of a "did you mean ...?" hint counts code points, not bytes,
 * and ranks with accents and case folded, so "Colbun" or "colbún"
 * suggests "Colbún", and a hint never splits a multibyte character.
 * gtopt-stability uses the same helpers (no copy).  The validity check
 * itself is find_invalid_utf8 (constraint_parser.hpp).
 */

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// True for a UTF-8 continuation byte (10xxxxxx).
[[nodiscard]] constexpr bool utf8_is_continuation(char c) noexcept
{
  return (static_cast<unsigned char>(c) & 0xC0U) == 0x80U;
}

/**
 * @brief @p pos moved back to the first byte of the UTF-8 sequence it
 *        falls in, so `text.substr(0, pos)` never ends inside a multibyte
 *        character.  Steps back over at most three continuation bytes (a
 *        longest sequence); @p pos >= `text.size()` returns `text.size()`.
 */
[[nodiscard]] constexpr std::size_t utf8_floor(std::string_view text,
                                               std::size_t pos) noexcept
{
  if (pos >= text.size()) {
    return text.size();
  }
  for (int k = 0; k < 3 && pos > 0 && utf8_is_continuation(text[pos]); ++k) {
    --pos;
  }
  return pos;
}

/**
 * @brief @p pos moved forward past the continuation bytes of the UTF-8
 *        sequence it falls in (at most three), so `text.substr(pos)`
 *        never starts inside a multibyte character; capped at
 *        `text.size()`.
 */
[[nodiscard]] constexpr std::size_t utf8_ceil(std::string_view text,
                                              std::size_t pos) noexcept
{
  for (int k = 0; k < 3 && pos < text.size() && utf8_is_continuation(text[pos]);
       ++k)
  {
    ++pos;
  }
  return pos < text.size() ? pos : text.size();
}

/**
 * @brief The code points of @p text.  An invalid byte decodes as one
 *        U+FFFD (replacement character), so any byte string decodes and
 *        nothing is read past its end.
 */
[[nodiscard]] std::u32string utf8_code_points(std::string_view text);

/**
 * @brief @p cps folded for ranking: ASCII and Latin-1 letters lower-cased
 *        with their accents removed (á, Á → a; ñ, Ñ → n; ü → u), and the
 *        combining diacritical marks U+0300..U+036F dropped, so the
 *        decomposed (NFD) "o + U+0301" folds like the precomposed (NFC)
 *        "ó".  Every other code point is kept as it is.
 *
 * For ranking suggestions only: never use it to decide whether two names
 * are the same element.
 */
[[nodiscard]] std::u32string fold_for_ranking(std::u32string_view cps);

/// Levenshtein distance of two code-point sequences.
[[nodiscard]] std::size_t code_point_edit_distance(std::u32string_view a,
                                                   std::u32string_view b);

/**
 * @brief Up to @p max_names of @p names closest to @p target, best first.
 *
 * Rank: the code-point edit distance of the folded names
 * (`fold_for_ranking`), then the code-point distance of the names as
 * written, then the name bytes (deterministic).  The returned views are
 * the elements of @p names, unchanged (whole names, never cut).
 */
[[nodiscard]] std::vector<std::string_view> closest_names(
    std::string_view target,
    std::span<const std::string_view> names,
    std::size_t max_names);

}  // namespace gtopt
