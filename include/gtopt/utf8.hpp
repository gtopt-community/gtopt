/**
 * @file      utf8.hpp
 * @brief     UTF-8 validation and repair (find / repair invalid sequences)
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Part of gtopt_core (cmake_local/GtoptCoreSources.cmake): the JSON
 * loaders (json_strict) and writers (json_write, to_json_text) of the
 * core use them.  Moved out of constraint_parser, which re-exports them.
 */

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace gtopt
{

/**
 * @brief Byte offset of the first invalid UTF-8 sequence in @p text, or
 *        `std::nullopt` when @p text is valid UTF-8.
 *
 * Rejects overlong encodings, surrogates (U+D800..U+DFFF), code points
 * above U+10FFFF and truncated sequences.
 */
[[nodiscard]] std::optional<std::size_t> find_invalid_utf8(
    std::string_view text) noexcept;

/**
 * @brief Replace every invalid UTF-8 sequence of @p text in place by
 *        U+FFFD (EF BF BD); true when something was replaced.
 *
 * One U+FFFD per maximal subpart of an ill-formed sequence (the Unicode /
 * WHATWG "best practice"): a truncated `E2 82` becomes one U+FFFD, a
 * stray continuation byte one each.  Valid text is left untouched (no
 * allocation).  For writers: loaders reject invalid UTF-8, output repairs
 * it (daw_json_link's writer over-reads a string ending in a truncated
 * sequence).
 */
bool repair_utf8(std::string& text);

/// @p text with invalid UTF-8 replaced by U+FFFD (see `repair_utf8`).
[[nodiscard]] std::string repaired_utf8(std::string_view text);

}  // namespace gtopt
