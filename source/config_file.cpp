/**
 * @file      config_file.cpp
 * @brief     Strict INI parser (parse_ini_file_strict)
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <format>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <gtopt/config_file.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] std::string_view trim_ini(std::string_view s) noexcept
{
  constexpr std::string_view ws = " \t\r\n";
  const auto b = s.find_first_not_of(ws);
  if (b == std::string_view::npos) {
    return {};
  }
  const auto e = s.find_last_not_of(ws);
  return s.substr(b, e - b + 1);
}

}  // namespace

std::expected<std::vector<IniEntry>, std::string> parse_ini_text_strict(
    std::string_view text, std::string_view where)
{
  std::vector<IniEntry> entries;
  std::set<std::pair<std::string, std::string>, std::less<>> seen;
  std::string section;
  bool in_section = false;
  int lineno = 0;
  const auto fail = [&](std::string_view what)
  { return std::unexpected(std::format("{}:{}: {}", where, lineno, what)); };

  // Same line splitting as std::getline: '\n' ends a line, a final line
  // without one still counts, and a trailing '\n' adds no empty line.
  while (!text.empty()) {
    const auto nl = text.find('\n');
    const auto raw = text.substr(0, nl);
    text = nl == std::string_view::npos ? std::string_view {}
                                        : text.substr(nl + 1);
    ++lineno;
    const auto line = trim_ini(raw);
    if (line.empty() || line.front() == '#' || line.front() == ';') {
      continue;
    }

    if (line.front() == '[') {
      if (line.back() != ']') {
        return fail(std::format("malformed section header '{}'", line));
      }
      const auto name = trim_ini(line.substr(1, line.size() - 2));
      if (name.empty()) {
        return fail("empty section name");
      }
      section = std::string {name};
      in_section = true;
      continue;
    }

    const auto eq = line.find('=');
    if (eq == std::string_view::npos) {
      return fail(std::format("expected 'key = value', got '{}'", line));
    }
    const auto key = trim_ini(line.substr(0, eq));
    const auto value = trim_ini(line.substr(eq + 1));
    if (key.empty()) {
      return fail("empty key");
    }
    if (!in_section) {
      return fail(std::format("key '{}' outside of any [section]", key));
    }
    if (!seen.emplace(section, std::string {key}).second) {
      return fail(std::format("duplicate key '{}' in [{}]", key, section));
    }
    entries.push_back(IniEntry {
        .section = section,
        .key = std::string {key},
        .value = std::string {value},
        .line = lineno,
    });
  }
  return entries;
}

std::expected<std::vector<IniEntry>, std::string> parse_ini_file_strict(
    const std::filesystem::path& path)
{
  // An operator INI config is a few KB; the cap stops a pathological
  // file before the whole-file read below.
  constexpr std::uintmax_t max_ini_bytes = std::uintmax_t {4} * 1024 * 1024;
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (!ec && size > max_ini_bytes) {
    return std::unexpected(
        std::format("{} is {} bytes, over the {}-byte limit: refused",
                    path.string(),
                    size,
                    max_ini_bytes));
  }
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    return std::unexpected(
        std::format("{}: cannot open file for reading", path.string()));
  }
  const std::string text {std::istreambuf_iterator<char> {file}, {}};
  if (file.bad()) {
    return std::unexpected(std::format("{}: read error", path.string()));
  }
  return parse_ini_text_strict(text, path.string());
}

}  // namespace gtopt
