// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      json_foreign_sections.cpp
 * @brief     Skip the allow-listed top-level planning keys of other tools
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_foreign_sections.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/logging.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] bool is_json_blank(char c) noexcept
{
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/// Overwrite [first, last) with spaces, newlines kept (line numbers of
/// later errors stay right).
void blank_range(std::string& text, std::size_t first, std::size_t last)
{
  for (std::size_t i = first; i < last && i < text.size(); ++i) {
    if (text[i] != '\n' && text[i] != '\r') {
      text[i] = ' ';
    }
  }
}

}  // namespace

bool json_foreign_sections_enabled() noexcept
{
  // read-only, before any thread; the view is a string literal, so
  // data() is null-terminated
  // NOLINTNEXTLINE(concurrency-mt-unsafe,bugprone-suspicious-stringview-data-usage)
  const char* env = std::getenv(k_json_foreign_sections_env.data());
  if (env == nullptr) {
    return true;
  }
  std::string v {env};
  std::ranges::transform(v,
                         v.begin(),
                         [](unsigned char c)
                         { return static_cast<char>(std::tolower(c)); });
  return !(v == "0" || v == "off" || v == "false" || v == "no");
}

const ForeignSectionSpec* find_foreign_section(std::string_view key) noexcept
{
  const auto* it = std::ranges::find(
      k_foreign_planning_sections, key, &ForeignSectionSpec::key);
  return it == k_foreign_planning_sections.end() ? nullptr : &*it;
}

std::vector<ForeignSectionHit> blank_foreign_sections(std::string& text,
                                                      std::string_view source)
{
  std::vector<ForeignSectionHit> hits;
  if (!json_foreign_sections_enabled()) {
    return hits;
  }
  struct Span
  {
    std::size_t first;  ///< opening quote of the member name
    std::size_t last;  ///< one past the end of the value
    std::string key;
  };
  std::vector<Span> spans;
  // Malformed JSON (only reachable under --json-lenient, which skips the
  // strict check): leave the text alone and let the parser report the
  // error with its position.
  try {
    using Value =
        daw::json::basic_json_value<decltype(StrictParsePolicy)::value>;
    const Value doc {daw::string_view {text.data(), text.size()}};
    if (!doc.is_class()) {
      return hits;
    }
    const char* const text_end = text.data() + text.size();
    for (const auto& member : doc) {
      if (!member.name) {
        continue;
      }
      const std::string_view name {member.name->data(), member.name->size()};
      if (find_foreign_section(name) == nullptr) {
        continue;
      }
      const auto value = member.value.get_state();
      const char* vend = value.last;
      if (vend == nullptr || value.first == nullptr || vend <= value.first) {
        // a literal (null / true / false / number) whose state daw leaves
        // unset until it is parsed: from the ':' after the name up to the
        // next separator
        vend = name.data() + name.size();
        if (vend < text_end && *vend == '"') {
          ++vend;
        }
        while (vend < text_end && (is_json_blank(*vend) || *vend == ':')) {
          ++vend;
        }
        while (vend < text_end && *vend != ',' && *vend != '}'
               && !is_json_blank(*vend))
        {
          ++vend;
        }
      }
      if (vend == nullptr || name.data() < text.data() || vend > text_end) {
        continue;  // not a view into `text`: leave it to the parser
      }
      const auto name_at = static_cast<std::size_t>(name.data() - text.data());
      const auto end_at = static_cast<std::size_t>(vend - text.data());
      if (name_at == 0) {
        continue;
      }
      spans.push_back({
          .first = name_at - 1,
          .last = end_at,
          .key = std::string {name},
      });
    }
  } catch (const daw::json::json_exception&) {
    return hits;
  }
  for (const auto& sp : spans) {
    // the separating comma: the one after the value, else (the last
    // member) the one before the name
    std::size_t first = sp.first;
    std::size_t last = sp.last;
    std::size_t after = last;
    while (after < text.size() && is_json_blank(text[after])) {
      ++after;
    }
    if (after < text.size() && text[after] == ',') {
      last = after + 1;
    } else {
      std::size_t before = first;
      while (before > 0 && is_json_blank(text[before - 1])) {
        --before;
      }
      if (before > 0 && text[before - 1] == ',') {
        first = before - 1;
      }
    }
    const auto* spec = find_foreign_section(sp.key);
    SPDLOG_WARN(
        "{}: skipping the top-level '{}' section ({} bytes): it belongs to "
        "{} ({}); gtopt does not read it",
        source,
        sp.key,
        sp.last - sp.first,
        spec != nullptr ? spec->owner : "?",
        spec != nullptr ? spec->content : "");
    hits.push_back({.key = sp.key, .bytes = sp.last - sp.first});
    blank_range(text, first, last);
  }
  return hits;
}

}  // namespace gtopt
