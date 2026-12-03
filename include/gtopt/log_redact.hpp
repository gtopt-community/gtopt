/**
 * @file      log_redact.hpp
 * @brief     Optional redaction of absolute paths in log output
 * @date      2026-11-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Logs name input / output files by absolute path, which reveals user
 * names and directory layouts when logs are shared or shipped to a
 * service log store.  `--redact-paths` turns on a spdlog
 * formatter that rewrites every absolute path in a log line to its last
 * component (`/home/u/cases/x/demand.parquet` -> `.../demand.parquet`).
 * Off by default: the full paths stay in the log.
 */

#pragma once

#include <memory>
#include <string>
#include <string_view>

#include <spdlog/formatter.h>

namespace gtopt
{

/// Rewrite every absolute path in @p text to `.../<last component>`.
/// A path starts with `/` at the start of the text or after a space,
/// quote, `(`, `[`, `<`, `=`, `,` or `:` and runs up to the next space,
/// quote, `)`, `]`, `>` or `,`.  A single-component token (`/s`, `/`) is
/// kept, so units such as `MW /h` and plain slashes survive.
[[nodiscard]] std::string redact_paths(std::string_view text);

/// Process-wide switch read by make_log_formatter(); off by default.
void set_log_path_redaction(bool on) noexcept;
[[nodiscard]] bool log_path_redaction() noexcept;

/// A spdlog formatter for @p pattern: the plain `pattern_formatter`, or
/// one that applies redact_paths() to every formatted line when
/// log_path_redaction() is on.  Use instead of `set_pattern`.
[[nodiscard]] std::unique_ptr<spdlog::formatter> make_log_formatter(
    const std::string& pattern);

}  // namespace gtopt
