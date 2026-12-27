/**
 * @file      gtopt_json_io.hpp
 * @brief     JSON parsing, serialization, and --set overlay for Planning
 * @date      2026-04-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Separated from gtopt_main.cpp so that the heavy DAW JSON headers
 * compile in their own translation unit.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <gtopt/planning.hpp>
#include <gtopt/resource_limits.hpp>

namespace gtopt
{

/// The text of the JSON input file @p path, already resolved (see
/// `resolve_json_file`).  A `.json.gz` / `.json.zst` file is decompressed
/// in memory through the path sandbox (`read_text_file`), so the parser
/// sees exactly the text of the plain file; a plain file is read as it
/// always was.  Error: a message naming @p path.
///
/// @p max_bytes caps the (decompressed) content; the default is the finite
/// `ResourceLimits::default_max_input_file_size` (8 GiB — a decompression
/// bomb is rejected even when the operator set no
/// `options.resource_limits.max_input_file_size`); pass
/// `ResourceLimits::input_file_cap()` / `planning_input_file_cap()` to
/// honour the operator override, or `std::nullopt` for "no cap" (an
/// explicit `max_input_file_size <= 0`).
[[nodiscard]] std::expected<std::string, std::string> read_json_input_text(
    const std::filesystem::path& path,
    std::optional<std::uint64_t> max_bytes =
        ResourceLimits::default_max_input_file_size);

/// Parse a single JSON string into a Planning object.
///
/// Single instantiation point for from_json<Planning> — call sites avoid
/// pulling in the heavy daw::json template machinery.
[[nodiscard]] Planning parse_planning_json(std::string_view json_content);

/// Parse planning JSON files into a Planning object.
///
/// Iterates over each path in @p planning_files, reads the JSON, and merges
/// it into a single Planning.  Returns an error string on the first failure.
///
/// @p enforce_dialect optionally drives the input-warn pass on every
/// alias canonicalization (see `canonicalize_json_keys`): when non-empty
/// and an alias's source dialect differs from this value, a
/// once-per-alias `spdlog::warn` is emitted.  Empty preserves the
/// pre-feature silent behaviour.
/// How several planning files are merged (`--merge-rule`).
enum class PlanningMergeRule : std::uint8_t
{
  /// Each file parsed and `Planning::merge`d: arrays appended, any
  /// repeated uid / name of a class is an error at LP build.
  legacy,
  /// `gtopt::merge_by_uid` (merge_by_uid.hpp) over the JSON texts first,
  /// then ONE parse: an identical repeat of an element is accepted, a
  /// different one (or one name on two uids) is an error naming both
  /// files.  On inputs legacy accepts, the same Planning.  Sealed files
  /// are merged after the plain ones, as Planning objects.
  by_uid,
};

/// "legacy" / "by-uid" (also "by_uid"); nullopt for anything else.
[[nodiscard]] std::optional<PlanningMergeRule> parse_planning_merge_rule(
    std::string_view name) noexcept;

[[nodiscard]] std::expected<Planning, std::string> parse_planning_files(
    const std::vector<std::string>& planning_files,
    const std::optional<std::string>& input_directory = {},
    std::string_view enforce_dialect = {},
    PlanningMergeRule merge_rule = PlanningMergeRule::legacy,
    const std::vector<std::string>& set_options = {});

/// Directory options read from the `options` block of planning files.
struct PlanningDirectoryPeek
{
  std::optional<std::string> output_directory {};
  std::optional<std::string> log_directory {};
};

/// Cheaply read `options.output_directory` / `options.log_directory`
/// from @p planning_files without deserialising the whole Planning.
///
/// Used to place the log files *before* the full parse runs (the file
/// sink must exist before the first log line).  Files are located the
/// same way as in `parse_planning_files`; later files override earlier
/// ones (same as `Planning::merge`).  Missing / malformed files are
/// skipped silently — the full parse reports them.
[[nodiscard]] PlanningDirectoryPeek peek_planning_directories(
    const std::vector<std::string>& planning_files,
    const std::optional<std::string>& input_directory = {});

/// Write the merged Planning to a JSON file.  A non-null @p provenance
/// replaces `planning.provenance` in the written document (the run
/// manifest stamps the post-solve `planning.json` sidecar this way without
/// copying the planning).
[[nodiscard]] std::expected<void, std::string> write_json_output(
    const Planning& planning,
    const std::string& json_file,
    const Provenance* provenance = nullptr);

/// The `options` block of @p planning as one JSON document (the effective
/// merged options printed by `gtopt --check-options`).
[[nodiscard]] std::expected<std::string, std::string> options_json_text(
    const Planning& planning);

/// JSON text of @p planning (no dialect renaming, no redaction).
[[nodiscard]] std::string planning_to_json_string(const Planning& planning);

/// Canonical JSON of @p options (the `options` member the planning JSON
/// writer emits; no dialect renaming).  Embedded in the run manifest.
[[nodiscard]] std::string planning_options_to_json(
    const PlanningOptions& options);

/// Apply all `--set key=value` overrides to a Planning object.
/// @return nothing on success, else a message (it starts with "Invalid",
///         exit code 2) that tells an unknown key (with the nearest known
///         keys) from an invalid value of a known one.
[[nodiscard]] std::expected<void, std::string> apply_set_options_checked(
    Planning& planning, const std::vector<std::string>& set_options);

/// `apply_set_options_checked`, logging the error.
/// Returns true if all options were applied successfully.
[[nodiscard]] bool apply_set_options(
    Planning& planning, const std::vector<std::string>& set_options);

/// Load user constraints from external file(s) referenced in planning,
/// with their params, `var` columns and `let` changes.
/// @return the number of `let` statements applied, else a message.
[[nodiscard]] std::expected<std::size_t, std::string> load_user_constraints(
    Planning& planning);

}  // namespace gtopt
