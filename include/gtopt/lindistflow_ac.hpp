/**
 * @file      lindistflow_ac.hpp
 * @brief     In-process AC check and sequential LP of the LinDistFlow model
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.ldf_ac_check`:
 *
 *  - `"report"`: after the solve of a (scene, phase), every block's
 *    dispatch is checked by an AC power flow (`ac_power_flow.hpp`) of
 *    the same balanced network: bus injections from the LP (generation,
 *    served demand, storage, reactive sources — read from the balance
 *    rows), shunts and capacitor steps at the AC voltage, line
 *    impedances, solved taps, switch / build status.  Outputs: Bus
 *    `vac_sol` [p.u.], Line `iac_sol` [kA] and `lossac_sol` [MW], the
 *    per-block max |V_AC − √w| in `ac_check_s<scene>_p<phase>.csv` and
 *    the log.
 *  - `"slp"`: sequential LP.  From the AC point of iterate k, per line
 *    and block (ℓ = |I|² [p.u.], booked at the AC receiving end):
 *      voltage row:  shift by the full-DistFlow term ±|z|²ℓ;
 *      active loss:  r·ℓ minus the loss model's own loss (the PWL keeps
 *                    its marginal cost, the level becomes AC);
 *      reactive:     x·ℓ;
 *      capacitor:    coefficient q·|V_AC|² instead of q·vmin²;
 *    (ℓ and |V|² under-relaxed by `ldf_slp_damping`, w optionally kept
 *    in a trust region), re-solve, until max |V_LDF − V_AC| <
 *    `ldf_slp_tolerance` and the objective moves less than
 *    `ldf_slp_obj_tolerance`.  Integer columns are fixed at the first
 *    (MIP) solution (`ldf_slp_fix_integers`, default true).
 *    `ldf_calibrate`: the drop coefficients 2r, 2x are re-fitted per
 *    line and stage by least squares over the blocks' AC points
 *    (calibrated LinDistFlow, Taheri, Gupta & Molzahn, IEEE TSG 17(2),
 *    2026, doi:10.1109/TSG.2025.3630047); the per-block residual stays
 *    as the constant, so the AC points are reproduced and only the
 *    LP's voltage sensitivities change.
 *
 * Monolithic only (called by `PlanningLP::resolve_scene_phases`).
 */

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include <gtopt/ac_power_flow.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/error.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class SystemLP;

enum class LdfAcMode : std::uint8_t
{
  off = 0,
  report = 1,
  slp = 2,
};

/// Who takes the AC-minus-scheduled P mismatch (the extra losses).
enum class LdfAcSlack : std::uint8_t
{
  single = 0,  ///< the reference bus (a radial feeder's substation)
  headroom = 1,  ///< every unit by pmax − p
  pmax = 2,  ///< every unit by pmax
  marginal = 3,  ///< the block's marginal units (strictly inside bounds)
};

/// The `ldf_ac_*` / `ldf_slp_*` model options, parsed with defaults.
struct LdfAcConfig
{
  LdfAcMode mode {};
  acpf::Method method {};
  double pf_tolerance {DefaultRef<double> {"model", "ldf-ac-tolerance"}};
  bool scale_fractional {};
  int max_iterations {DefaultRef<int> {"model", "ldf-slp-iterations"}};
  double tolerance {DefaultRef<double> {"model", "ldf-slp-tolerance"}};
  double obj_tolerance {DefaultRef<double> {"model", "ldf-slp-obj-tolerance"}};
  double damping {DefaultRef<double> {"model", "ldf-slp-damping"}};
  double trust_region {DefaultRef<double> {"model", "ldf-slp-trust-region"}};
  bool fix_integers {DefaultRef<bool> {"model", "ldf-slp-fix-integers"}};
  bool calibrate {DefaultRef<bool> {"model", "ldf-calibrate"}};
  LdfAcSlack slack {};
  int threads {DefaultRef<int> {
      "model", "ldf-ac-threads"}};  ///< 0 = hardware concurrency
  int block_stride {DefaultRef<int> {
      "model", "ldf-ac-block-stride"}};  ///< check every k-th block (1 = all)
  /// Newton sparse LU (`ac_check_linear_solver`; auto: by size/threads)
  sparse_lu::Backend linear_solver {sparse_lu::Backend::builtin};
  bool linear_auto {true};
  /// builtin LU pivot test and growth check (`ac_check_lu_pivot_mode`,
  /// `ac_check_lu_growth_limit`)
  sparse_lu::Options lu {};

  /// Throws std::invalid_argument on an unknown name / out-of-range value.
  [[nodiscard]] static LdfAcConfig from(const ModelOptions& mo);
};

/// Outcome of one `ldf_ac_refine` call.
struct LdfAcStats
{
  int iterations {0};  ///< LP re-solves
  bool converged {false};
  double max_dv {0.0};  ///< max |V_AC − √w| of the last check [p.u.]
  double mean_dv {0.0};
  int blocks {0};  ///< AC-checked blocks
  int skipped {0};  ///< blocks not checked (fractional / no convergence)
  int fixed_integers {0};
  /// LinDistFlow buses off the AC slack's island in the worst block
  /// (another radial island with its own reference bus, #910); `report`
  /// leaves them unchecked, `slp` refuses them with an error.
  int unreached_buses {0};
  // horizon summary of the last check (every (scenario, stage, block))
  int horizon_blocks {0};
  int converged_blocks {0};
  int overload_blocks {0};
  int q_violation_blocks {0};
  int beyond_limit_blocks {0};
  double loss_ac_mwh {0.0};
  double loss_ldf_mwh {0.0};
};

namespace detail
{
/// The guard of every value the sequential LP writes into the LP (row
/// shift, drop coefficient, capacitor coefficient): a NaN / Inf @p value
/// is a `SolverError` naming @p what and its row @p row, so it never
/// reaches the solver; nullopt when the value is finite.
[[nodiscard]] std::optional<Error> non_finite_slp_term(std::string_view what,
                                                       int row,
                                                       double value);
}  // namespace detail

/// Run the AC check (and the SLP) of a solved (scene, phase) system.
[[nodiscard]] std::expected<LdfAcStats, Error> ldf_ac_refine(
    SystemLP& system, const SolverOptions& solver_options);

}  // namespace gtopt
