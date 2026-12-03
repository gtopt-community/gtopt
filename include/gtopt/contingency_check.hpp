/**
 * @file      contingency_check.hpp
 * @brief     Preventive branch N-1 / N-k screening (LODF, lazy rows)
 * @date      Thu Dec  3 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `contingency_refine` runs after the solve of one (scene, phase) LP of
 * the monolithic method (`model_options.contingency_mode`):
 *
 *  1. the post-contingency flow of every monitored line m after the
 *     outage of the branch set K of each listed contingency is
 *     `f_m + Σ_{k∈K} Γ_{m,k} f_k` (LODF / GLODF of the in-service
 *     topology of the block, `ptdf_lodf.hpp`);
 *  2. `report`: the violations are written and logged, the LP is not
 *     touched;
 *  3. `preventive`: the worst violations of each block (at most
 *     `contingency_max_rows_per_round`, one per monitored line) become
 *     rows C81 `−F^c_ba ≤ f_m + Σ Γ_{m,k} f_k ≤ F^c_ab` (soft with a
 *     penalty), the LP is re-solved with dual simplex, and the loop
 *     repeats until no violation or `contingency_max_rounds`.
 *
 * A final check always runs (cheap) and reports the residual violations.
 * See docs/formulation/mathematical-formulation.md ("Preventive N-1
 * security") and docs/analysis/security_constrained_dispatch.md §9.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <gtopt/error.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class SystemLP;
struct ModelOptions;

enum class ContingencyMode : std::uint8_t
{
  off,
  report,
  preventive,
};

enum class ContingencyAuto : std::uint8_t
{
  none,  ///< `contingency_array` only
  lines,  ///< plus every AC branch (`contingency_min_kv` filter)
};

enum class ContingencyScreening : std::uint8_t
{
  lazy,
  full,
};

/// Post-contingency rating (per line: ste → lte → normal fallback).
enum class ContingencyRating : std::uint8_t
{
  normal,
  lte,
  ste,
};

enum class ContingencyIslanding : std::uint8_t
{
  skip,  ///< warn and leave the contingency out of the block
  error,  ///< fail the run
};

/// Parsed and validated `contingency_*` model options.
struct ContingencyConfig
{
  ContingencyMode mode {ContingencyMode::off};
  ContingencyAuto auto_list {ContingencyAuto::none};
  double min_kv {0.0};  ///< 0 = no voltage filter
  ContingencyScreening screening {ContingencyScreening::lazy};
  ContingencyRating rating {ContingencyRating::ste};
  double penalty {0.0};  ///< 0 = hard rows
  double tolerance {0.1};  ///< MW
  int max_rows_per_round {5};  ///< per block
  int max_rounds {20};
  double lodf_threshold {1e-4};
  ContingencyIslanding islanding {ContingencyIslanding::skip};

  /// Parse the options; the error names the offending option and its
  /// valid values (also rejects the reserved `corrective` mode and
  /// `contingency_islanding = shed`).
  [[nodiscard]] static std::expected<ContingencyConfig, std::string> from(
      const ModelOptions& mo);
};

/// "normal" / "lte" / "ste".
[[nodiscard]] std::string_view rating_name(ContingencyRating r) noexcept;
/// Parse a rating name; false when unknown.
[[nodiscard]] bool parse_rating(std::string_view name,
                                ContingencyRating& out) noexcept;

/// Outcome of one `contingency_refine` call.
struct ContingencyStats
{
  int contingencies {0};  ///< resolved contingencies (explicit + auto)
  int monitored {0};  ///< monitored lines
  int rounds {0};  ///< re-solves
  int rows_added {0};
  int islanding_skipped {0};  ///< (contingency, topology) pairs skipped
  int topologies {0};  ///< distinct factorised topologies
  int initial_violations {0};  ///< violations of the first check
  int residual_violations {0};  ///< violations of the final check
  double max_residual {0.0};  ///< MW, largest final overload
  double max_initial {0.0};  ///< MW, largest first-check overload
  bool converged {true};  ///< no residual violation above tolerance
};

/// The screening loop of one (scene, phase) LP after its solve (no-op
/// with `contingency_mode = off`).  An error for invalid options, an
/// unknown or non-AC contingency branch, an islanding contingency under
/// `contingency_islanding = error`, a failed re-solve (e.g. hard rows
/// infeasible: give a `contingency_penalty`), or a MIP in `preventive`
/// mode (Phase 1).
[[nodiscard]] std::expected<ContingencyStats, Error> contingency_refine(
    SystemLP& system, const SolverOptions& solver_options);

}  // namespace gtopt
