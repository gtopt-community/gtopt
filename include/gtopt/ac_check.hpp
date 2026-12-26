/**
 * @file      ac_check.hpp
 * @brief     AC validation of the DC (Kirchhoff) dispatch on every block
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.ac_check` (monolithic, `network_model = "dc"`; under
 * `network_model = "lindistflow"` with `ac_check_lindistflow = "system"`,
 *, the whole mixed network: a LinDistFlow bus takes its P
 * and Q from the LP's active / reactive balances — the identity of
 * `ldf_ac_check` — and an optimised transformer its solved tap; the
 * slack of an island is the first `ac_check_slack_buses` bus in it):
 *
 *  - `"report"`: after the solve of a (scene, phase), every (scenario,
 *    stage, block) of the DC dispatch is checked by an AC power flow
 *    (`ac_power_flow.hpp`, Newton–Raphson) of the same network:
 *      P: the bus injections of the LP, read from the balance rows
 *         (generation, served demand, storage, DC links, curtailment
 *         spill: everything but the AC lines' own terms);
 *      Q: `Demand::qload` (× served share) or the `power_factor` of the
 *         served load; units without `vset` at their `power_factor`;
 *      PV: units with `Generator::vset` hold their bus |V|, their Q
 *         within `qmin`/`qmax` (else ±√(smax² − P²)), switched to PQ
 *         at the limit (`ac_check_q_limits`);
 *      shunts: `Bus::shunt_q`, `Capacitor` banks (switched within their
 *         `vmin_pu`/`vmax_pu` band, `ac_check_shunt_control`), line
 *         charging `Line::shunt_q`;
 *      branches: every line with a reactance, in service and built in
 *         the block (r, x [Ω] over `voltage`² [kV²], or p.u. on
 *         `ac_check_base_mva` without a voltage), taps and phase shifts;
 *      slack: one per island (the `reference_theta` bus, else the bus
 *         with the most generation), the AC-minus-DC mismatch spread
 *         over the units by `ac_check_slack`; warm start from the
 *         previous block; blocks in parallel.
 *    Outputs: Bus `vac_sol` [p.u.] / `thetaac_sol` [rad], Line `iac_sol`
 *    [kA], `lossac_sol` [MW], `sac_sol` [MVA, the larger terminal flow];
 *    `ac_check_blocks_s<scene>_p<phase>.csv` (per block),
 *    `ac_check_lines_*.csv` (overloads), `ac_check_units_*.csv` (slack
 *    shares, Q-limit hits), `ac_check_s*_p*.csv` (horizon summary) and
 *    the log.
 *  - `ac_check_calibrate` (`voltage` / `strength` / `both`, with
 *    `report` or `derate`): before any derating, the reactive and
 *    fault-level reserve requirements of the ReserveZones
 *    (`reactive_req`, `fault_level_req`) are calibrated from the AC
 *    network and the LP re-solved until no requirement rises (at most
 *    `ac_check_iterations` passes): in every AC-infeasible or low-|V|
 *    block a virtual SVC holds each flagged zone's pilot bus at its
 *    `vmin_pu`; its Q is the deficit ΔQ and the requirement becomes
 *    max(Q_req, Q_provided + ΔQ + margin) — never lower, so the loop is
 *    monotone.  Unset effectiveness factors come from the Q–V
 *    sensitivities (B'') and unset fault-level contributions / S0 from
 *    the Z-bus (first pass).  `ac_check_calibration_s*_p*.csv` logs
 *    every change.
 *  - `"derate"`: report, then iterate: per line and block the active
 *    limit becomes √(S² − Q_AC²) (S = `smax`, else the active limit as
 *    MVA), the AC-minus-DC loss of each line is booked as a fixed
 *    withdrawal at its receiving bus, and the LP is re-solved, until the
 *    limits and losses move less than `ac_check_derate_tolerance` [MW]
 *    or `ac_check_iterations` re-solves.  After the first iteration
 *    the limits move by at most `ac_check_derate_damping` of the way to
 *    the new AC targets (halved while the change grows, regrown by 1.25 while
 * it shrinks); an LP that turns infeasible is rolled back to the last solved
 * plan.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtopt/ac_opf.hpp>
#include <gtopt/block.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/error.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/scenario.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_lu.hpp>
#include <gtopt/stage.hpp>

namespace gtopt
{

class SystemLP;

enum class AcCheckMode : std::uint8_t
{
  off = 0,
  report = 1,
  derate = 2,
};

/// Who takes the AC-minus-DC active mismatch (the extra losses).
enum class AcCheckSlack : std::uint8_t
{
  single = 0,  ///< the island's slack bus
  headroom = 1,  ///< every dispatched unit by pmax − p
  pmax = 2,  ///< every dispatched unit by pmax
};

/// How `derate` treats the investment decisions.
enum class AcDerateStrategy : std::uint8_t
{
  free = 0,  ///< limits and investment move every iteration
  freeze = 1,  ///< investment fixed after `freeze_after` re-solves
  monotone = 2,  ///< a line's derating never shrinks
  capacity_cuts = 3,  ///< overloaded expandable lines: C ≥ S_AC
};

/// How `derate` books the AC losses on the LP.
enum class AcLossUpdate : std::uint8_t
{
  constant = 0,  ///< L_AC − L_DC at the receiving bus (a fixed MW)
  tangent = 1,  ///< the tangent of R f² at the LP flow (loss factors)
  /// marginal loss factors of the AC point (V², Q), the LP's own R f²
  /// slope subtracted; the constant keeps the AC loss at the LP flow
  loss_factors = 2,
};

/// How `derate` limits an overloaded expandable line.
enum class AcMvaUpdate : std::uint8_t
{
  constant = 0,  ///< C − f ≥ δ (the derating at the built C*)
  tangent = 1,  ///< a·C − f ≥ Q²/P_max, a = C*/P_max (first order)
};

/// Which blocks the AC check solves.
enum class AcCheckBlocks : std::uint8_t
{
  all = 0,  ///< every (scenario, stage, block): the final validation
  selected = 1,  ///< the representative blocks of `ac_check_block_selectors`
};

/// A representative-block selector (`ac_check_block_selectors`).
enum class AcBlockSelector : std::uint8_t
{
  peak_demand = 0,  ///< highest served demand
  peak_net_demand = 1,  ///< highest demand − VRE output
  solar_peak = 2,  ///< highest PV output (VRE when no PV unit)
  min_demand = 3,  ///< lowest served demand
  min_net_demand = 4,  ///< lowest demand − VRE (`night` is an alias)
  max_flow = 5,  ///< highest Σ |f| / rating of the DC dispatch
  hours = 6,  ///< blocks starting at `ac_check_block_hours` (clock hour)
  uids = 7,  ///< the blocks of `ac_check_block_uids`
};

/// Scope of the top-k of each selector.
enum class AcSelectionScope : std::uint8_t
{
  stage = 0,  ///< per (scenario, stage)
  global = 1,  ///< over every (scenario, stage) of the (scene, phase)
};

/// How far a derate found on the checked blocks reaches (`selected`).
enum class AcSubsetApply : std::uint8_t
{
  checked = 0,  ///< only the checked blocks
  stage = 1,  ///< the tightest derate to every block of the stage
  all = 2,  ///< the tightest derate to every block of the horizon
};

/// How the blocks are grouped into pool tasks (`ac_check_chunk_mode`).
enum class AcChunkMode : std::uint8_t
{
  per_scene = 0,  ///< one task per (scenario, stage)
  per_block = 1,  ///< one task per block
  chunked = 2,  ///< `chunk_size` blocks per task (auto when 0)
};

/// Newton start of a block without a warm start (`ac_check_cold_start`).
/// Dispatch of a band-controlled shunt bank in the AC check.
enum class AcShuntDispatch : std::uint8_t
{
  automatic,  ///< continuous for a bank without integer steps
  steps,  ///< every bank switches its `q_step` steps
};

/// The banks written by `reactive_candidates`.
enum class AcCandidateModel : std::uint8_t
{
  switched,  ///< continuous Q in [0, capacity] within a band
  stepped,  ///< `reactive_step` integer steps within a band
  fixed,  ///< always in service
};

enum class AcColdStart : std::uint8_t
{
  flat = 0,  ///< |V| = 1, θ = 0
  dc = 1,  ///< the DC power-flow angles on flat magnitudes
  /// `ac_check_lindistflow = system`: the LP's LinDistFlow magnitudes
  /// √w at the LinDistFlow buses, 1 p.u. elsewhere, θ = 0; a start that
  /// fails is redone from the DC angles, then flat
  ldf = 2,
};

/// What `ac_check` does under `network_model = "lindistflow"`
/// (`ac_check_lindistflow`).
enum class AcCheckLindistflow : std::uint8_t
{
  /// skipped with a warning (the behaviour before):
  /// LinDistFlow has `ldf_ac_check`
  skip = 0,
  /// one AC power flow of the whole network per checked block: the DC
  /// zone at its LP dispatch, the LinDistFlow zone at the LP's active
  /// and reactive bus balances, the solved taps of the optimised
  /// transformers
  system = 1,
};

/// Who solves a checked block (`ac_check_validator`).
enum class AcValidator : std::uint8_t
{
  power_flow = 0,  ///< Newton power flow at the LP dispatch
  opf = 1,  ///< the minimal-redispatch AC-OPF (acopf::Objective::validate)
};

/// The Newton start of a block (`ac_check_warm_start`).
enum class AcWarmStart : std::uint8_t
{
  none = 0,  ///< flat start
  previous_iteration = 1,  ///< the same block of the previous check
  scenario = 2,  ///< the seed (first) scenario's same block
  neighbor_block = 3,  ///< the previous block of its task
  automatic = 4,  ///< the first of the above that exists
};

/// The `ac_check_*` model options, parsed with their defaults (`from`
/// sets every member; the default values are in the defaults file).
struct AcCheckConfig
{
  AcCheckMode mode {};
  AcCheckSlack slack {};
  bool q_limits {DefaultRef<bool> {"model", "ac-check-q-limits"}};
  /// `ac_check_emit_operating_points`: write the operating point of
  /// every checked block (gtopt-stability hand-off)
  bool emit_operating_points {};
  bool shunt_control {DefaultRef<bool> {"model", "ac-check-shunt-control"}};
  AcShuntDispatch shunt_dispatch {};
  double tolerance {
      DefaultRef<double> {"model", "ac-check-tolerance"}};  ///< [MVA]
  /// Pool threads: 0 = the LP solver pool (cpu_factor 2, memory limit),
  /// 1 = sequential, N = N threads.
  int threads {DefaultRef<int> {"model", "ac-check-threads"}};
  double base_mva {DefaultRef<double> {"model", "ac-check-base-mva"}};
  /// `model_options.f_base` [Hz]: the system nominal frequency carried
  /// into the operating-point hand-off (gtopt-stability); 0 = not fixed
  double f_base {0.0};
  int iterations {DefaultRef<int> {"model", "ac-check-iterations"}};
  double derate_tolerance {
      DefaultRef<double> {"model", "ac-check-derate-tolerance"}};  ///< [MW]
  /// Max step of the derate iterations after the first (0, 1]; halved
  /// while the change grows.
  double derate_damping {
      DefaultRef<double> {"model", "ac-check-derate-damping"}};
  AcDerateStrategy strategy {};
  int freeze_after {DefaultRef<int> {"model", "ac-check-derate-freeze-after"}};
  AcLossUpdate loss_update {};
  AcMvaUpdate mva_update {};
  /// `derate`: lazy linear voltage rows (`ac_check_voltage_rows`)
  bool voltage_rows {DefaultRef<bool> {"model", "ac-check-voltage-rows"}};
  double voltage_row_cost {DefaultRef<double> {
      "model", "ac-check-voltage-row-cost"}};  ///< [$/p.u.·h]; 0 = hard rows
  /// max |ΔV| [p.u.] a voltage row asks for per iteration; 0 = no limit
  double voltage_trust_region {
      DefaultRef<double> {"model", "ac-check-voltage-trust-region"}};
  /// MIP: unfix the polished plan and re-solve the MIP each iteration
  bool reoptimize_investment {
      DefaultRef<bool> {"model", "ac-check-reoptimize-investment"}};
  int max_mip_resolves {DefaultRef<int> {"model", "ac-check-max-mip-resolves"}};
  /// Size shunt support at the AC-infeasible blocks and write it as
  /// Capacitor elements (`ac_check_capacitors_s*_p*.json`).
  bool reactive_candidates {
      DefaultRef<bool> {"model", "ac-check-reactive-candidates"}};
  double reactive_step {
      DefaultRef<double> {"model", "ac-check-reactive-step"}};  ///< [MVAr]
  AcCandidateModel candidate_model {};
  /// a PV bus at a Q limit is a candidate site
  bool candidates_pv {
      DefaultRef<bool> {"model", "ac-check-reactive-candidates-pv"}};
  /// voltage rows with a deficit invest in reactive support
  /// (`ac_check_reactive_invest`)
  bool reactive_invest {false};
  double candidate_cost {DefaultRef<double> {
      "model", "ac-check-reactive-candidate-cost"}};  ///< [$/MVAr-year]; 0 =
                                                      ///< installed banks
  AcChunkMode chunk_mode {};
  /// `chunked` blocks per task (0: max(⌈n / (4·threads)⌉, min(8, n)))
  int chunk_size {DefaultRef<int> {"model", "ac-check-chunk-size"}};
  AcWarmStart warm_start {};
  /// a warm start over this many Newton iterations is redone flat
  int warm_max_iterations {
      DefaultRef<int> {"model", "ac-check-warm-max-iterations"}};
  /// A Newton solution with an energised bus below this |V| [p.u.] is a
  /// low-voltage branch: the solve is redone from the next (higher
  /// voltage) start and, when every start lands there, the block is
  /// AC-unsolvable (`ac_check_vmin_floor`; 0 accepts it)
  double vmin_floor {DefaultRef<double> {"model", "ac-check-vmin-floor"}};
  /// start without a warm start (`ac_check_cold_start`); a DC start that
  /// fails is redone flat
  AcColdStart cold_start {};
  /// `ac_check_lindistflow`: skip (default) or check the whole system
  /// under `network_model = "lindistflow"`
  AcCheckLindistflow lindistflow {};
  /// `ac_check_slack_buses`: bus names / uids; the slack of an island
  /// is the first of them in it (before the `reference_theta` bus)
  std::vector<std::string> slack_buses {};
  /// `ac_check_voltage_control`: false treats every unit as PQ (its
  /// `vset` ignored), the no-voltage-control reference (default true)
  bool voltage_control {DefaultRef<bool> {"model", "ac-check-voltage-control"}};
  /// `ac_check_pv_dispatched`: a unit with `vset` holds its bus only
  /// when dispatched (P > 0), an offline unit is PQ at Q = 0 (default
  /// false: every unit with a generation column holds it)
  bool pv_dispatched {DefaultRef<bool> {"model", "ac-check-pv-dispatched"}};
  /// `ac_check_q_limits_retry`: with `q_limits`, a power flow that fails
  /// with every PV bus at its set point is re-solved with the PV buses
  /// beyond their Q range at the best iterate held at that limit
  /// (acpf::Options::q_limits_retry).  Default: on under
  /// `ac_check_lindistflow = system`, off otherwise.
  bool q_limits_retry {false};
  /// who solves a checked block (`ac_check_validator`)
  AcValidator validator {};
  /// Newton sparse LU; `linear_auto` resolves it per network size and
  /// thread count (sparse_lu::choose_auto)
  sparse_lu::Backend linear_solver {sparse_lu::Backend::builtin};
  bool linear_auto {true};
  /// builtin LU pivot test and growth check (`ac_check_lu_pivot_mode`,
  /// `ac_check_lu_growth_limit`)
  sparse_lu::PivotMode lu_pivot_mode {};
  double lu_growth_limit {
      DefaultRef<double> {"model", "ac-check-lu-growth-limit"}};
  /// builtin LU: a static-order failure re-pivots the Jacobian with
  /// threshold pivoting (`ac_check_lu_threshold_fallback`,
  /// `sparse_lu::Options::threshold_fallback`, btf_amd,
  /// u = 0.1) before the dense-LU fallback; false: straight to the
  /// dense LU, as in 1.4.0 and earlier
  bool lu_threshold_fallback {
      DefaultRef<bool> {"model", "ac-check-lu-threshold-fallback"}};
  /// the LP's zero-impedance ties in the power flow
  /// (`ac_check_tie_mode`): `merge` (default) joins their buses, so the
  /// AC network is the LP's (the tie flows come from the bus balance);
  /// `floor` stamps them with their impedance, |z| floored at 1e-9
  /// p.u. (the behaviour before)
  acpf::ZeroImpedanceMode tie_mode {};
  /// Time every LU factor / solve (AcCheckStats::lu_*_seconds); set by
  /// benchmarks, not an option
  bool lu_profile {false};
  AcCheckBlocks blocks {};
  std::vector<AcBlockSelector> selectors {};
  std::vector<std::string> selector_names {};
  int blocks_per_selector {
      DefaultRef<int> {"model", "ac-check-blocks-per-selector"}};
  AcSelectionScope scope {};
  AcSubsetApply subset_apply {};
  std::vector<int> block_hours {};  ///< hours of day (`hours`)
  std::vector<int> block_uids {};  ///< block uids (`uids`)
  /// `opf`: the AC-OPF solver settings (from the `ac_opf_*` options;
  /// objective `validate`)
  acopf::Options opf {.objective = acopf::Objective::validate};
  /// `ac_check_calibrate`: raise the reactive reserve requirements
  /// (virtual-SVC deficit) / set the fault-level data (Z-bus).
  bool calibrate_voltage {false};
  bool calibrate_strength {false};
  double calibrate_margin {
      DefaultRef<double> {"model", "ac-check-calibrate-margin"}};  ///< [MVAr]
  /// raise the requirement for a slack unit beyond its qmax
  bool calibrate_slack_q {
      DefaultRef<bool> {"model", "ac-check-calibrate-slack-q"}};

  /// Throws std::invalid_argument on an unknown name / bad value.
  [[nodiscard]] static AcCheckConfig from(const ModelOptions& mo);
};

/// Horizon summary of the last check (every (scenario, stage, block)).
struct AcCheckStats
{
  int blocks {0};  ///< checked blocks
  int horizon_blocks {0};  ///< every block (= `blocks` under `all`)
  int converged {0};
  int resolves {0};  ///< LP re-solves (`derate`)
  /// MIP re-solves with the investment released
  /// (`ac_check_reoptimize_investment`)
  int mip_resolves {0};
  bool derate_converged {false};
  bool derate_rolled_back {false};  ///< an LP turned infeasible
  double derate_gap {0.0};  ///< final gap to the AC targets [MW]
  int capacity_cuts {0};  ///< capacity lower bounds raised (`capacity_cuts`)
  int voltage_rows {0};  ///< linear voltage rows added (`voltage_rows`)
  /// largest voltage-row slack at the last LP [p.u.] (soft rows)
  double voltage_deficit {0.0};
  /// reactive investment columns added (`ac_check_reactive_invest`)
  int reactive_invest {0};
  double reactive_invest_mvar {0.0};  ///< their built size [MVAr]
  int overload_blocks {0};
  int q_limit_blocks {0};  ///< blocks with a PV → PQ switch
  int voltage_blocks {0};  ///< blocks with a bus / unit |V| limit breach
  int beyond_limit_blocks {0};  ///< blocks pushing a unit past pmin/pmax
  double vmin {0.0};
  double vmax {0.0};
  double loss_ac_mwh {0.0};
  double loss_dc_mwh {0.0};
  double seconds {0.0};
  int checks {0};  ///< power-flow sweeps (1 + derate re-checks)
  /// Newton iterations of every sweep (saturating sum of the per-block
  /// `int` counts: blocks x sweeps x max_iterations, far below 2^31).
  int nr_iterations {0};
  int warm_starts {0};
  /// Newton sparse LU (every sweep): the backend and its work
  sparse_lu::Backend linear_solver {sparse_lu::Backend::builtin};
  long lu_analyses {0};  ///< pattern analyses (structure changes)
  long lu_factors {0};  ///< factors with pivoting
  long lu_refactors {0};  ///< refactors with the stored pivots
  long lu_repivots {0};  ///< refactors redone with pivoting
  long lu_solves {0};
  long lu_dense_fallbacks {0};
  std::size_t lu_jac_nnz {0};  ///< max nnz(J)
  std::size_t lu_fill_nnz {0};  ///< max nnz(L + U)
  std::size_t lu_task_bytes {0};  ///< max LU bytes of one pool task
  double lu_factor_seconds {0.0};  ///< with `lu_profile` only
  double lu_solve_seconds {0.0};
  int warm_fallbacks {0};  ///< warm starts redone from a flat start
  int dc_starts {0};  ///< blocks started from the DC angles
  int dc_fallbacks {0};  ///< DC starts redone from a flat start
  /// Newton solutions rejected as a low-voltage branch
  /// (`ac_check_vmin_floor`), redone starts included
  int low_voltage_rejects {0};
  /// Wall-time split of `seconds` (every sweep): the serial reading of
  /// the LP solution and block data, the block pool, the serial
  /// reduction, the LP re-solves and the report files.
  double prepare_seconds {0.0};
  double pool_seconds {0.0};
  double reduce_seconds {0.0};
  double resolve_seconds {0.0};
  double report_seconds {0.0};
  /// Σ over blocks of the block solve time (pool work; /pool_seconds =
  /// the mean busy threads)
  double block_seconds {0.0};
  int pool_tasks {0};  ///< pool tasks of the last sweep
  int calibration_passes {0};  ///< LP re-solves of the calibration
  int calibration_raises {0};  ///< requirements raised / coefficients set
  bool calibration_converged {false};
};

/// Phase shift [rad] of branch @p b in one block, as the AC check and
/// its operating-point export use it: the block's angle (a controllable
/// PST's solved alpha, else the fixed angle) when @p block_shift has the
/// branch, else @p fixed_shift.  `nullopt` for a controllable PST without
/// a block angle: the template carries 0 for it, which must never be
/// exported silently (the caller warns, naming the line and block).
[[nodiscard]] constexpr std::optional<double> ac_branch_shift_rad(
    std::span<const double> block_shift,
    std::size_t b,
    double fixed_shift,
    bool controllable) noexcept
{
  if (b < block_shift.size()) {
    return block_shift[b];
  }
  if (controllable) {
    return std::nullopt;
  }
  return fixed_shift;
}

/// The `GTOPT_LU_DUMP_DIR` label of the Newton Jacobians of one island
/// of one block: `acpf_s<scenario>_t<stage>_b<block>_isl<k>_n<buses>`.
/// The scenarios and stages are solved in parallel and block uids repeat
/// across them, so the label names all three (the dump files of one
/// block would otherwise overwrite another's).
[[nodiscard]] std::string ac_check_lu_dump_label(
    ScenarioUid su, StageUid tu, BlockUid bu, int island, std::size_t n_buses);

/// Run the AC check (and the derate iterations) of a solved system;
/// a no-op returning empty stats when `ac_check` is off.
[[nodiscard]] std::expected<AcCheckStats, Error> ac_check_refine(
    SystemLP& system, const SolverOptions& solver_options);

}  // namespace gtopt
