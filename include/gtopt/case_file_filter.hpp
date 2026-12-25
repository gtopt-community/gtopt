/**
 * @file      case_file_filter.hpp
 * @brief     Leave the elements of some case files out of a System
 * @date      2026-12-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The cascade's per-level `exclude_files` / `only_files`
 * (`CascadeLevel`): a level may build its LP without the elements loaded
 * from some case files — e.g. the warm-up levels of a cascade without the
 * irrigation agreements (`laja_water_rights.json` + `laja.pampl`).  The
 * file of each element is `System::element_origins`
 * (`element_origin.hpp`).
 *
 * Matching: an entry matches the basename of a case file exactly or as a
 * glob (`*` any run, `?` one character, `[abc]` / `[a-z]` / `[!a]` a
 * class).  Every entry must match at least one case file (a typo would
 * otherwise silently keep everything).
 *
 * After the filter a reference check runs: a kept element (a JSON element
 * or a user constraint) that still names a left-out element — and no kept
 * element of that name exists — is an error naming both.  JSON elements
 * are checked on their string members (references by name); user
 * constraints on the quoted element ids and the param / set / table
 * identifiers of their expressions.  References by uid number are not
 * checked here (the LP build rejects them).
 */

#pragma once

#include <cstddef>
#include <expected>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

/// True when the glob pattern @p p matches the name @p s (whole string).
[[nodiscard]] bool case_file_pattern_matches(std::string_view p,
                                             std::string_view s) noexcept;

/// What `apply_case_file_filter` left out.
struct CaseFileFilterReport
{
  /// Case files the filter selected out (sorted).
  std::vector<std::string> files {};
  /// Left-out elements: file -> array key -> count.  An element defined
  /// by several files is counted under its first file.
  std::map<std::string, std::map<std::string, std::size_t>> dropped {};
  /// Total elements left out.
  std::size_t total {0};
};

/// Leave out of @p sys the elements of the case files selected by
/// @p exclude_files (or kept by @p only_files), then check that no kept
/// element references a left-out one.  Both empty: nothing happens (an
/// empty report).  Errors: both lists set, an entry matching no case file,
/// a dangling reference (all of them listed, both ends named).
[[nodiscard]] std::expected<CaseFileFilterReport, std::string>
apply_case_file_filter(System& sys,
                       std::span<const Name> exclude_files,
                       std::span<const Name> only_files);

/// One line per left-out file: `laja.pampl: 61 user_constraint_array, 3
/// user_param_array`.
[[nodiscard]] std::vector<std::string> format_case_file_filter_report(
    const CaseFileFilterReport& report);

}  // namespace gtopt
