/**
 * @file      config_file.hpp
 * @brief     Lightweight INI config file reader for .gtopt.conf
 * @date      2026-03-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Reads the standard `~/.gtopt.conf` INI file used by all gtopt scripts.
 * The `[gtopt]` section provides default values for the C++ binary's
 * command-line options.  They are defaults only; precedence is
 * CLI flag > `--set` > planning JSON (last `-s` wins) > `.gtopt.conf` >
 * built-in default (see `MainOptions::config_defaults`).
 *
 * ### Search order
 * 1. `$GTOPT_CONFIG` environment variable (exact path)
 * 2. `./.gtopt.conf` (current working directory)
 * 3. `~/.gtopt.conf` (home directory)
 *
 * ### Format
 * ```ini
 * [gtopt]
 * solver          = highs
 * algorithm       = barrier
 * threads         = 4
 * output-format   = parquet
 * output-compression = zstd
 * sddp-max-iterations = 200
 * ```
 */

#pragma once

#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/logging.hpp>

namespace gtopt
{

/// Parsed INI sections: section name → {key → value}.
using IniData = std::map<std::string, std::map<std::string, std::string>>;

/**
 * @brief Parse a simple INI file.
 *
 * Handles `[section]` headers, `key = value` pairs, `#` and `;` comments,
 * and blank lines.  Keys are trimmed; values are trimmed.  Keys outside any
 * section are placed under the empty-string section.
 *
 * @param path Path to the INI file.
 * @return Parsed sections, or empty if the file cannot be opened.
 */
[[nodiscard]] inline IniData parse_ini_file(const std::filesystem::path& path)
{
  IniData data;
  std::ifstream file(path);
  if (!file.is_open()) {
    return data;
  }

  std::string current_section;
  std::string line;
  while (std::getline(file, line)) {
    // Trim leading whitespace
    const auto start = line.find_first_not_of(" \t");
    if (start == std::string::npos) {
      continue;  // blank line
    }
    line = line.substr(start);

    // Skip comments
    if (line.front() == '#' || line.front() == ';') {
      continue;
    }

    // Section header
    if (line.front() == '[') {
      const auto end = line.find(']');
      if (end != std::string::npos) {
        current_section = line.substr(1, end - 1);
        // Trim section name
        const auto s = current_section.find_first_not_of(" \t");
        const auto e = current_section.find_last_not_of(" \t");
        if (s != std::string::npos) {
          current_section = current_section.substr(s, e - s + 1);
        }
      }
      continue;
    }

    // Key = value
    const auto eq = line.find('=');
    if (eq == std::string::npos) {
      continue;  // skip malformed lines
    }

    auto key = line.substr(0, eq);
    auto val = line.substr(eq + 1);

    // Trim key
    if (const auto e = key.find_last_not_of(" \t"); e != std::string::npos) {
      key = key.substr(0, e + 1);
    }

    // Trim value
    // '\r' counts as whitespace so CRLF (Windows-edited) files do not
    // turn an empty value into "\r".
    if (const auto s = val.find_first_not_of(" \t\r\n"); s != std::string::npos)
    {
      val = val.substr(s);
      if (const auto e = val.find_last_not_of(" \t\r\n");
          e != std::string::npos)
      {
        val = val.substr(0, e + 1);
      }
    } else {
      val.clear();
    }

    data[current_section][key] = val;
  }

  return data;
}

/// One `key = value` line of a strictly parsed INI file.
struct IniEntry
{
  std::string section {};
  std::string key {};
  std::string value {};
  int line {0};  ///< 1-based line number in the file
};

/**
 * @brief Parse an INI file strictly, keeping line numbers.
 *
 * Same dialect as parse_ini_file() (`[section]`, `key = value`, full-line
 * `#` / `;` comments, CRLF tolerated), but every deviation is an error
 * instead of being skipped: a file that cannot be opened, a line that is
 * neither a comment, a section header nor `key = value`, an unterminated
 * or empty section header, a key outside any section, an empty key, or a
 * key repeated within one section (also across a re-opened section).
 * Used for files whose every line matters, such as the installed
 * defaults file (`share/gtopt/gtopt-defaults.conf`, see
 * builtin_defaults.hpp).
 *
 * @return The entries in file order, or a message naming the path and line.
 */
[[nodiscard]] std::expected<std::vector<IniEntry>, std::string>
parse_ini_file_strict(const std::filesystem::path& path);

/**
 * @brief parse_ini_file_strict() of text already in memory.
 *
 * @p where names the source in the messages (`<where>:<line>: ...`).  Use
 * it to parse exactly the bytes that were hashed or verified (one read),
 * never a second read of the file.
 */
[[nodiscard]] std::expected<std::vector<IniEntry>, std::string>
parse_ini_text_strict(std::string_view text, std::string_view where);

/**
 * @brief Find the `.gtopt.conf` file following the standard search order.
 *
 * 1. `$GTOPT_CONFIG` (if set and file exists)
 * 2. `~/.gtopt.conf` (home directory)
 *
 * The current working directory is deliberately NOT searched: a
 * `.gtopt.conf` shipped inside a case bundle (or an uploaded archive)
 * must not silently change how gtopt runs.  Use `gtopt --config FILE` or
 * `$GTOPT_CONFIG` to opt in to a project-local file.
 *
 * @return Path to the config file, or empty path if none found.
 */
[[nodiscard]] inline std::filesystem::path find_config_file()
{
  // 1. Environment variable
  if (const char* env = std::getenv("GTOPT_CONFIG")) {
    std::filesystem::path p(env);
    if (std::filesystem::exists(p)) {
      return p;
    }
    // An explicit override that points nowhere is almost always a typo;
    // say so instead of silently falling back to ~/.
    if (*env != '\0') {
      SPDLOG_WARN(
          "$GTOPT_CONFIG='{}' does not exist; falling back to "
          "~/.gtopt.conf",
          env);
    }
  }

  // 2. Home directory
  if (const char* home = std::getenv("HOME")) {
    std::filesystem::path p = std::filesystem::path(home) / ".gtopt.conf";
    if (std::filesystem::exists(p)) {
      return p;
    }
  }

  return {};
}

/**
 * @brief True when the current directory holds a `.gtopt.conf` that is not
 *        @p loaded — i.e. a file that older releases would have read and
 *        that is now ignored.  Used only to tell the user about it.
 */
[[nodiscard]] inline bool has_ignored_cwd_config(
    const std::filesystem::path& loaded)
{
  std::error_code ec;
  const std::filesystem::path cwd_conf = ".gtopt.conf";
  if (!std::filesystem::exists(cwd_conf, ec)) {
    return false;
  }
  return loaded.empty() || !std::filesystem::equivalent(cwd_conf, loaded, ec);
}

}  // namespace gtopt
