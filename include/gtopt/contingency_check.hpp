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
 *     repeats until no violation or `contingency_max_rounds`.  On a MIP
 *     these LP rounds run with the commitment fixed and only collect
 *     rows; the MIP is then re-solved with them, and checked again.
 *
 * A final check always runs (cheap) and reports the residual violations.
 * See docs/formulation/mathematical-formulation.md ("Preventive N-1
 * security", §5.6 quater) and docs/input-data.md §3.37.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <gtopt/builtin_defaults.hpp>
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
  corrective,
};

enum class ContingencyAuto : std::uint8_t
{
  none,  ///< `contingency_array` only
  lines,  ///< plus every AC branch (`contingency_min_kv` filter)
  generators,  ///< plus every generator (`Contingency.generators`)
  all,  ///< plus every AC branch and every generator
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
  shed,  ///< corrective only: per-island balance + demand_fail_cost slack
};

/// Parsed and validated `contingency_*` model options.
struct ContingencyConfig
{
  ContingencyMode mode {};
  ContingencyAuto auto_list {};
  double min_kv {};  ///< 0 = no voltage filter
  ContingencyScreening screening {};
  ContingencyRating rating {};
  double penalty {};  ///< 0 = hard rows
  double tolerance {
      DefaultRef<double> {"model", "contingency-tolerance"}};  ///< MW
  int max_rows_per_round {DefaultRef<int> {
      "model", "contingency-max-rows-per-round"}};  ///< per block
  int max_rounds {DefaultRef<int> {"model", "contingency-max-rounds"}};
  double lodf_threshold {
      DefaultRef<double> {"model", "contingency-lodf-threshold"}};
  ContingencyIslanding islanding {};
  /// Corrective redispatch window τ [min]: 0 = reserve-only recourse
  /// (Arroyo & Galiana), > 0 = immediate STE check + ramp-capped recourse
  /// (NTSyCS Art. 5-30, e.g. 15 min).
  double corrective_minutes {};
  /// Post-window rating in corrective mode (lte when τ > 0, else rating).
  ContingencyRating post_rating {};

  /// Parse the options; the error names the offending option and its
  /// valid values (rejects `contingency_islanding = shed`).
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
  int mip_resolves {0};  ///< `preventive` on a MIP: re-solves of the MIP
  int rows_added {0};
  int islanding_skipped {0};  ///< (contingency, topology) pairs skipped
  int topologies {0};  ///< distinct factorised topologies
  int initial_violations {0};  ///< violations of the first check
  int residual_violations {0};  ///< violations of the final check
  double max_residual {0.0};  ///< MW, largest final overload
  double max_initial {0.0};  ///< MW, largest first-check overload
  /// `report` blocks not screened: a series-compensated (negative
  /// reactance) branch in service, unsupported by the LODF screening
  /// (#1129; `preventive` refuses such a case)
  int unscreened_blocks {0};
  /// no residual violation above tolerance and no unscreened block
  bool converged {true};
  /// `preventive` on a MIP: the last MIP re-solve stopped at a limit with
  /// an incumbent (its message); the dispatch is not proven optimal.
  /// Empty otherwise.
  std::string incumbent_stop {};
};

/// The screening loop of one (scene, phase) LP after its solve (no-op
/// with `contingency_mode = off`).  An error for invalid options, an
/// unknown or non-AC contingency branch, an islanding contingency under
/// `contingency_islanding = error`, a failed re-solve (e.g. hard rows
/// infeasible: give a `contingency_penalty`).
[[nodiscard]] std::expected<ContingencyStats, Error> contingency_refine(
    SystemLP& system, const SolverOptions& solver_options);

/// Corrective N-1 redispatch (`contingency_mode = "corrective"`):
/// adds per-contingency post-outage generation / load deltas bounded by
/// the scheduled spinning reserves and post-outage DC bus balances and
/// line ratings (Arroyo & Galiana 2005; Ribeiro et al. 2025), re-solves
/// the monolithic LP once and writes the contingency flows, redispatch
/// and nodal security prices (`ps_b = Σ_k π_{k,b}`, `pe_b = π_{0,b} + ps_b`).
[[nodiscard]] std::expected<ContingencyStats, Error>
contingency_corrective_refine(SystemLP& system,
                              const SolverOptions& solver_options,
                              const ContingencyConfig& cfg);

}  // namespace gtopt
