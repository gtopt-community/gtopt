/**
 * @file      utf8.cpp
 * @brief     UTF-8 validation and repair (see include/gtopt/utf8.hpp)
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/utf8.hpp>

namespace gtopt
{

std::optional<std::size_t> find_invalid_utf8(std::string_view text) noexcept
{
  const auto n = text.size();
  std::size_t i = 0;
  const auto byte = [&](std::size_t k)
  { return static_cast<unsigned char>(text[k]); };
  const auto cont = [&](std::size_t k)
  { return k < n && (byte(k) & 0xC0U) == 0x80U; };
  while (i < n) {
    const unsigned c = byte(i);
    if (c < 0x80U) {
      ++i;
      // the ASCII text that follows, eight bytes at a time
      constexpr std::uint64_t high_bits = 0x8080808080808080U;
      std::uint64_t word = 0;
      while (n - i >= sizeof(word)) {
        std::memcpy(&word, text.data() + i, sizeof(word));
        if ((word & high_bits) != 0) {
          break;
        }
        i += sizeof(word);
      }
      continue;
    }
    if (c >= 0xC2U && c <= 0xDFU) {
      if (!cont(i + 1)) {
        return i;
      }
      i += 2;
      continue;
    }
    if (c >= 0xE0U && c <= 0xEFU) {
      if (!cont(i + 1) || !cont(i + 2)) {
        return i;
      }
      const unsigned c1 = byte(i + 1);
      if ((c == 0xE0U && c1 < 0xA0U) || (c == 0xEDU && c1 >= 0xA0U)) {
        return i;  // overlong, or a UTF-16 surrogate
      }
      i += 3;
      continue;
    }
    if (c >= 0xF0U && c <= 0xF4U) {
      if (!cont(i + 1) || !cont(i + 2) || !cont(i + 3)) {
        return i;
      }
      const unsigned c1 = byte(i + 1);
      if ((c == 0xF0U && c1 < 0x90U) || (c == 0xF4U && c1 >= 0x90U)) {
        return i;  // overlong, or above U+10FFFF
      }
      i += 4;
      continue;
    }
    return i;  // stray continuation byte, 0xC0/0xC1, or 0xF5..0xFF
  }
  return std::nullopt;
}

namespace
{

/// Length of the maximal subpart of the ill-formed sequence starting at
/// @p i (at least 1): the lead byte and the continuation bytes that could
/// still have completed it.
[[nodiscard]] std::size_t utf8_invalid_run(std::string_view text,
                                           std::size_t i) noexcept
{
  const auto n = text.size();
  const auto byte = [&](std::size_t k)
  { return static_cast<unsigned char>(text[k]); };
  const unsigned c = byte(i);
  std::size_t need = 0;  // continuation bytes after the lead
  unsigned lo = 0x80U;  // range of the first continuation byte
  unsigned hi = 0xBFU;
  if (c >= 0xC2U && c <= 0xDFU) {
    need = 1;
  } else if (c >= 0xE0U && c <= 0xEFU) {
    need = 2;
    lo = c == 0xE0U ? 0xA0U : 0x80U;
    hi = c == 0xEDU ? 0x9FU : 0xBFU;
  } else if (c >= 0xF0U && c <= 0xF4U) {
    need = 3;
    lo = c == 0xF0U ? 0x90U : 0x80U;
    hi = c == 0xF4U ? 0x8FU : 0xBFU;
  } else {
    return 1;  // stray continuation, C0/C1, F5..FF
  }
  std::size_t k = 1;
  if (i + 1 < n && byte(i + 1) >= lo && byte(i + 1) <= hi) {
    k = 2;
    while (k <= need && i + k < n && (byte(i + k) & 0xC0U) == 0x80U) {
      ++k;
    }
  }
  return std::min(k, need);  // a complete sequence would be valid
}

}  // namespace

bool repair_utf8(std::string& text)
{
  auto bad = find_invalid_utf8(text);
  if (!bad) {
    return false;
  }
  static constexpr std::string_view replacement {"\xEF\xBF\xBD"};
  std::string out;
  out.reserve(text.size() + 8);
  std::string_view rest {text};
  while (bad) {
    out.append(rest.substr(0, *bad));
    out.append(replacement);
    rest.remove_prefix(*bad + utf8_invalid_run(rest, *bad));
    bad = find_invalid_utf8(rest);
  }
  out.append(rest);
  text = std::move(out);
  return true;
}

std::string repaired_utf8(std::string_view text)
{
  std::string out {text};
  repair_utf8(out);
  return out;
}

}  // namespace gtopt
