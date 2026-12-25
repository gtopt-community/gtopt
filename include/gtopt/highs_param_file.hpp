/**
 * @file      highs_param_file.hpp
 * @brief     Which HiGHS options file the HiGHS plugin applies to every solve
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The HiGHS plugin applies a HiGHS options file (the HiGHS `--options_file`
 * format: `name = value` per line, `#` comments) to EVERY solve, LP and
 * MIP, so any HiGHS option without a typed gtopt field can be set per case
 * — e.g. the gtopt HiGHS fork's `simplex_lu_backend = gtlu_basis` or
 * `mip_root_max_separation_rounds`.  Which file:
 *
 *  - `solver_options.param_file` itself when its file name starts with
 *    `highs` (`solvers/highs.opts`, or the auto-discovered
 *    `solvers/highs.prm` when the case runs with `--solver highs`);
 *  - else the sibling `highs.opts` in the directory of `param_file` (cases
 *    usually pin `param_file` to `solvers/cplex.prm`; the HiGHS options
 *    then live next to it, like `highs_warmstart.opts` and `cuopt.cfg`).
 *
 * Without `param_file` no file is read.  The file is applied after the
 * per-bundle reset and before the typed `SolverOptions` fields, which win
 * on conflict (as with the CPLEX `.prm`); the warm-start sibling
 * `highs_warmstart.opts` still wins on advanced-basis solves.  An option
 * the linked HiGHS does not know (upstream HiGHS lacks the fork's
 * options) or a value it rejects is skipped with one warning per file and
 * name; the solve proceeds.
 *
 * Header-only and free of HiGHS headers, so the choice is unit-tested on
 * any host.
 */

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace gtopt
{

/// Sibling HiGHS options file applied to every solve.
inline constexpr std::string_view k_highs_options_sibling = "highs.opts";

/// The HiGHS options file of every solve for @p param_file, or nullopt
/// when @p param_file is unset or empty (see the file comment).  The file
/// need not exist; the caller treats a missing file as no file.
[[nodiscard]] inline std::optional<std::filesystem::path> highs_options_file(
    const std::optional<std::string>& param_file)
{
  if (!param_file.has_value() || param_file->empty()) {
    return std::nullopt;
  }
  const std::filesystem::path path {*param_file};
  if (path.filename().string().starts_with("highs")
      && path.filename() != "highs_warmstart.opts")
  {
    return path;
  }
  return path.parent_path() / std::string {k_highs_options_sibling};
}

}  // namespace gtopt
