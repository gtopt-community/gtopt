/**
 * @file      solver_param_file.hpp
 * @brief     Resolve relative `solver_options.param_file` paths against the
 *            case `input_directory`.
 * @date      2026-11-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Cases emitted by plexos2gtopt / plp2gtopt pin
 * `solver_options.param_file = "solvers/cplex.prm"` — a path relative to the
 * case directory, like every other input file the case references.  The
 * solver plugins hand that string verbatim to the backend
 * (`CPXreadcopyparam`, …) and derive sibling files from its directory
 * (`cplex_warmstart.prm`, `cuopt.cfg`, `highs_warmstart.opts`, …), so a run
 * started from any directory other than the case directory silently fell
 * back to solver defaults.  The helpers here turn the relative path into the
 * path that actually exists before any plugin sees it: `input_directory`
 * first (the case directory wins), the working directory only as a
 * fallback when the case has no such file.  The choice is logged.
 */

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/planning_options.hpp>
#include <gtopt/solver_cfg.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// Where a resolved solver parameter file was found.
enum class ParamFileSource : std::uint8_t
{
  absolute,  ///< the given path was already absolute
  input_directory,  ///< `<input_directory>/<file>` (the case directory)
  working_directory,  ///< `<cwd>/<file>` (fallback only)
};

/// A resolved solver parameter file and where it was found.
struct ResolvedParamFile
{
  std::filesystem::path path {};  ///< absolute, lexically normalised
  ParamFileSource source {ParamFileSource::absolute};
};

/// Resolve a (possibly relative) solver parameter file, reporting where it
/// was found.
///
/// Absolute paths are returned unchanged.  A relative path is tried first as
/// `input_directory / file` (the full relative path, so `solvers/cplex.prm`
/// maps to `<input_directory>/solvers/cplex.prm`): the case directory wins.
/// Only when that file does not exist is the path tried relative to the
/// current working directory.  The first candidate that exists is returned
/// in absolute form; `std::nullopt` when neither exists.
[[nodiscard]] std::optional<ResolvedParamFile> resolve_solver_param_file_source(
    std::string_view file, std::string_view input_directory);

/// Path-only form of resolve_solver_param_file_source().
[[nodiscard]] std::optional<std::filesystem::path> resolve_solver_param_file(
    std::string_view file, std::string_view input_directory);

/// Absolute paths of the parameter files the OPERATOR names: the value of
/// every `<...>.param_file=` entry of @p set_options (`--set`) and the
/// `param_file` of @p config (the `.gtopt.conf [solver.<name>]` section in
/// use), resolved like any other `param_file`.  Files that do not exist
/// are left out.
[[nodiscard]] std::vector<std::filesystem::path> operator_solver_param_files(
    std::span<const std::string> set_options,
    const SolverOptions* config,
    std::string_view input_directory);

/// Resolve `param_file` in place on one `SolverOptions` bundle.
///
/// Also classifies the file for the solver plugins
/// (`$GTOPT_CASE_SOLVER_PARAM_DIRS`), which drop the entries that name
/// files or servers from case data.  Without a path sandbox a file of the
/// case `input_directory` is case data.  With one, every file is, except a
/// file of @p operator_files outside both the sandbox's read-write root
/// and `input_directory` (the case, or an earlier job, can write there).
///
/// A resolved path replaces the stored string (absolute) and is logged at
/// INFO with @p where as context, naming whether the input_directory copy or
/// the working-directory fallback was used; a file that cannot be found is kept
/// as given and reported at WARN (the plugin will then fail to open it and the
/// solver runs with its defaults).  Returns `false` only in that not-found
/// case; an unset / empty `param_file` is a successful no-op.
bool resolve_solver_param_file(
    SolverOptions& opts,
    std::string_view input_directory,
    std::string_view where,
    std::span<const std::filesystem::path> operator_files = {});

/// Resolve `param_file` on every `SolverOptions` bundle carried by
/// @p options: the global `solver_options`, the monolithic and MIP-start
/// relaxation overrides, and the SDDP forward / backward overrides (the
/// top-level `sddp_options`, the cascade's global `sddp_options` and every
/// cascade level's `sddp_options`; see `for_each_solver_options`).
/// @p operator_files: see `resolve_solver_param_file`.
/// Returns the number of param files that could not be found.
int resolve_solver_param_files(
    PlanningOptions& options,
    std::span<const std::filesystem::path> operator_files = {});

// ─── Warm-start file vs typed algorithm ─────────────────────────

/// Parameter-file dialect of a backend's warm-start sibling.
enum class WarmstartDialect : std::uint8_t
{
  cplex,  ///< `cplex_warmstart.prm`: `CPXPARAM_LPMethod`
  gurobi,  ///< `gurobi_warmstart.prm`: `Method`
  mindopt,  ///< `mindopt_warmstart.prm`: `Method`
  highs,  ///< `highs_warmstart.opts`: `simplex_strategy`, `solver`
};

/// A warm-start sibling file name and its dialect.
struct WarmstartSibling
{
  std::string_view file;
  WarmstartDialect dialect;
};

/// The warm-start siblings the plugins read next to `param_file`, applied
/// LAST on advanced-basis solves (they override the typed options).
inline constexpr std::array warmstart_siblings {
    WarmstartSibling {
        .file = "cplex_warmstart.prm",
        .dialect = WarmstartDialect::cplex,
    },
    WarmstartSibling {
        .file = "gurobi_warmstart.prm",
        .dialect = WarmstartDialect::gurobi,
    },
    WarmstartSibling {
        .file = "mindopt_warmstart.prm",
        .dialect = WarmstartDialect::mindopt,
    },
    WarmstartSibling {
        .file = "highs_warmstart.opts",
        .dialect = WarmstartDialect::highs,
    },
};

/// The LP method a warm-start file pins: `primal`, `dual` or `barrier`;
/// `nullopt` when the file pins none (or an automatic / concurrent /
/// unrecognised value).  The last occurrence of a key wins, as when the
/// backend applies the file.
[[nodiscard]] std::optional<LPAlgo> warmstart_pinned_algorithm(
    const SolverCfgPairs& pairs, WarmstartDialect dialect);

/// The warm method every backend derives from the typed `algorithm` when
/// the warm-start file pins none: dual simplex for `dual`, primal simplex
/// otherwise (barrier cannot start from a basis).
[[nodiscard]] constexpr LPAlgo warmstart_method_for(LPAlgo typed) noexcept
{
  return typed == LPAlgo::dual ? LPAlgo::dual : LPAlgo::primal;
}

/// True when a warm-start file pinning @p pinned would override the
/// method derived from an explicitly configured @p typed algorithm.  An
/// unset algorithm (`default_algo`) never conflicts: the file then only
/// replaces the backend's own choice.
[[nodiscard]] constexpr bool warmstart_algorithm_conflicts(
    std::optional<LPAlgo> pinned, LPAlgo typed) noexcept
{
  return typed != LPAlgo::default_algo && pinned.has_value()
      && *pinned != warmstart_method_for(typed);
}

/// Check every warm-start sibling next to @p param_file against the typed
/// @p algorithm and log a WARN per conflicting file (@p where names the
/// options bundle).  Returns the number of conflicting files.  The files
/// are read through the process-wide cache the plugins use.
int check_warmstart_algorithm(std::string_view param_file,
                              LPAlgo algorithm,
                              std::string_view where);

}  // namespace gtopt
