/**
 * @file      system_file_loader.hpp
 * @brief     Load a `System` (and optional `model_options`) from an external
 *            Planning JSON file, with cascade-style path resolution.
 * @date      2026-05-27
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Shared by the cascade method (`CascadeLevel::system_file`) and the SDDP
 * aperture-system feature (`*::aperture_system_file`).  A referenced file is a
 * full Planning JSON; only its `.system` (and, for the model-options variant,
 * its `.options.model_options`) is consumed — the rest is intentionally
 * ignored so the parent `simulation` and the caller's option overlays remain
 * authoritative.
 */

#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <gtopt/basic_types.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

/// Resolve which aperture-system file applies, given the per-phase override
/// and the already-resolved global default (the cascade-level tier is folded
/// into @p global_file upstream, e.g. by `CascadePlanningMethod`).  An empty
/// string is treated as "unset" so a blank JSON value never shadows the
/// global.  Returns an empty `OptName` when no aperture system applies — the
/// backward pass then falls back to the regular forward system.
///
/// Resolution order realised here: `phase_file` (highest) → `global_file`.
[[nodiscard]] constexpr auto resolve_aperture_system_file(
    const OptName& phase_file, const OptName& global_file) noexcept -> OptName
{
  if (phase_file.has_value() && !phase_file->empty()) {
    return phase_file;
  }
  if (global_file.has_value() && !global_file->empty()) {
    return global_file;
  }
  return OptName {};
}

/// Resolve a relative `file` path the way `parse_planning_files` resolves
/// planning JSONs: try the path as given (relative to CWD) first, then fall
/// back to `input_directory / filename`.  Absolute paths are used as-is.
/// Returns the best candidate; the caller surfaces a clear error if it does
/// not exist.
[[nodiscard]] std::filesystem::path resolve_system_file(
    std::string_view file, const std::string& input_directory);

/// What `finish_loading_system` expanded from the System's external files.
struct SystemLoadSummary
{
  /// `user_constraint_file` + `user_constraint_files` entries read.
  std::size_t constraint_files {};
  /// User constraints those files added to `user_constraint_array`.
  std::size_t user_constraints {};
  /// `let` statements of those files.
  std::size_t element_lets {};
};

/// Options of `finish_loading_system`.
struct FinishSystemOptions
{
  /// Directory of the external system file the System came from (cascade
  /// `system_file`, aperture `aperture_system_file`).  A relative
  /// `user_constraint_file(s)` entry is resolved against
  /// `options.input_directory` first (as for the main case); when it is not
  /// found there, against this directory; then as given (CWD).  Unset for
  /// the main case.
  std::optional<std::filesystem::path> system_file_dir {};
  /// Reset the process-wide raw-offer reject table before loading the
  /// reserve-market tables.  True for the main case only: a swapped system
  /// must not erase the rejects recorded for the main one.
  bool reset_reserve_rejects {true};
};

/// The one post-parse expansion of a System's file-backed content, shared by
/// every place that loads a System (`gtopt_main`, the cascade
/// `system_file` swap, the SDDP aperture reduced-system loader):
///
///  - `user_constraint_file` / `user_constraint_files` (PAMPL or JSON) are
///    parsed and appended to `user_constraint_array` / `user_param_array`;
///  - the reserve-market book tables are read.
///
/// A missing or invalid file is an error.  Non-empty constraint files that
/// expand to zero user constraints are an error too (they used to be
/// dropped silently on a swapped system).  Must run once per parsed
/// System: running it twice appends the constraints twice.
[[nodiscard]] std::expected<SystemLoadSummary, std::string>
finish_loading_system(Planning& planning,
                      const FinishSystemOptions& finish = {});

/// A loaded external system together with the `model_options` declared in its
/// Planning JSON (`.options.model_options`).  Used by the SDDP aperture-system
/// path, which honours the reduced model's own `model_options` (e.g.
/// `use_single_bus`, `use_kirchhoff=false`) — unlike the cascade
/// `system_file` path, which keeps the level's own overlay authoritative.
struct LoadedSystem
{
  System system {};
  ModelOptions model_options {};
  /// What `finish_loading_system` expanded on `system`.
  SystemLoadSummary summary {};
  /// Resolved path of the file read.
  std::filesystem::path path {};
};

/// Load both the `system` and the `options.model_options` blocks from an
/// external Planning JSON file, then run `finish_loading_system` on the
/// System under the caller's @p options (PAMPL limits, reserve-market
/// options; `input_directory` replaced by @p input_directory) with the
/// file's directory as the fallback for relative constraint files.  The
/// returned System is therefore complete: its `user_constraint_files` are
/// already expanded into `user_constraint_array`.
/// Throws `std::runtime_error` on a read failure or an expansion error.
[[nodiscard]] LoadedSystem load_system_with_model_options(
    std::string_view file,
    const std::string& input_directory,
    const PlanningOptions& options);

/// As above with default planning options.
[[nodiscard]] LoadedSystem load_system_with_model_options(
    std::string_view file, const std::string& input_directory);

/// Load only the (finished) `system` block from an external Planning JSON
/// file.  The loaded file's `options` and `simulation` blocks are discarded.
/// Throws `std::runtime_error` if the file cannot be found or read, or its
/// constraint files cannot be expanded.
[[nodiscard]] System load_system_from_file(std::string_view file,
                                           const std::string& input_directory,
                                           const PlanningOptions& options);

/// As above with default planning options.
[[nodiscard]] System load_system_from_file(std::string_view file,
                                           const std::string& input_directory);

}  // namespace gtopt
