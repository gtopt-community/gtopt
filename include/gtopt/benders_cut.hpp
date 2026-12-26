/**
 * @file      benders_cut.hpp
 * @brief     Modular Benders cut construction and handling
 * @date      2026-03-11
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module extracts the cut-creation logic from the SDDP solver into
 * standalone, testable functions and a class-based interface.
 *
 * ## Free functions
 *
 * - `build_benders_cut()`        – standard optimality cut from reduced costs
 * - `relax_fixed_state_variable()` – elastic-filter column relaxation
 * - `build_feasibility_cut()`    – clone → relax → solve → extract cut
 * - `build_multi_cuts()`         – per-slack bound-constraint cuts
 * - `weighted_average_benders_cut()` – probability-weighted average
 *
 * ## BendersCut class
 *
 * `BendersCut` wraps the free functions as member functions and adds:
 * - An optional `AdaptiveWorkPool` for LP solve/resolve operations.
 *   When a pool is provided, the elastic-filter LP solve is submitted to
 *   the pool; otherwise it is performed synchronously.
 * - An infeasible-cut counter: every successful elastic-filter solve
 *   (i.e. every LP infeasibility event handled by the filter) is counted.
 *   The counter can be queried for monitoring-API integration.
 *
 * The SDDP solver (`sddp_method.hpp`) re-exports the free-function symbols
 * so that existing code that includes `sddp_method.hpp` continues to compile
 * without changes.
 */

#pragma once

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/option_defaults.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

// Forward declaration to avoid including the heavy work_pool.hpp header.
// Consumers that need the full AdaptiveWorkPool definition (e.g. to call
// make_solver_work_pool) should include <gtopt/work_pool.hpp> directly.
namespace gtopt
{
class AdaptiveWorkPool;
}  // namespace gtopt

namespace gtopt
{

// ─── State variable linkage ─────────────────────────────────────────────────

/// Raw-bound gap below which a dependent state column counts as PINNED
/// (`lowb ≈ uppb`, i.e. fixed to a forward trial value).  THE single
/// pin-detection epsilon shared by `relax_fixed_state_variable`, the
/// elastic-filter pre-pass (`compute_relaxation_specs`), and the
/// strengthened-cut box relaxation (`build_strengthened_benders_cut`)
/// — the strengthened-cut validity argument (theorem SB1's box domain)
/// requires all three sites to agree on what "pinned" means, so keep
/// them on this one constant.
inline constexpr double kStatePinDetectEps = 1e-10;

/**
 * @brief Describes one state-variable linkage between consecutive phases
 *
 * A state variable has a *source* column in phase t (e.g. efin, capainst)
 * and a *dependent* column in phase t+1 (e.g. eini, capainst_ini).  The
 * source column's physical bounds are captured at initialisation time so
 * the elastic filter can relax to the correct domain.
 */
struct StateVarLink
{
  ColIndex source_col {};  ///< Source column in source phase's LP
  ColIndex dependent_col {};  ///< Dependent column in target phase's LP
  PhaseIndex source_phase_index {};  ///< Phase where the source column lives
  PhaseIndex target_phase_index {};  ///< Phase where the dependent column lives
  double trial_value {0.0};  ///< Trial value from the last forward pass
  double source_low {0.0};  ///< Physical lower bound of source column
  double source_upp {0.0};  ///< Physical upper bound of source column
  /// Variable scale factor: physical = LP × var_scale.
  /// Used by the elastic filter to scale the penalty per LP unit.
  double var_scale {1.0};
  /// Energy-model marker of the elastic slacks (`elastic_cost_model =
  /// energy`): `VOLL × energy_equivalent_factor × cost_factor /
  /// scale_objective` per physical unit, possibly 0 or
  /// negative.  Only its presence matters for pricing (with
  /// `elastic_cost_ref > 0` the link takes the α blend; without it the
  /// uniform price, `elastic_cost_model = penalty`), and a link without
  /// `value_cost_ref` (test fixtures) keeps the legacy normalised
  /// weight `penalty × (elastic_cost / elastic_cost_ref)`.  The price
  /// itself comes from `value_cost` / `value_cost_ref`.
  double elastic_cost {0.0};
  /// Normaliser of `elastic_cost` (same expression with an energy factor
  /// of 1); > 0 marks the
  /// link energy-priced (`elastic_cost_model = energy`).
  double elastic_cost_ref {0.0};
  /// Absolute price of the state's violation, in PHYSICAL objective
  /// units per PHYSICAL state unit (the units of `SparseCol::cost`,
  /// which `add_col*` divides by `scale_objective`; NOT pre-divided):
  ///   VOLL [$/MWh] × |energy_equivalent_factor [MWh/unit]| ×
  ///   cost_factor(probability, discount) [-]
  /// with VOLL = `PlanningOptionsLP::elastic_voll`
  /// (`max(1 USD/MWh, demand_fail_cost)`).
  /// Every
  /// elastic clone (Phase-1 filters and `elastic_value_solve`) prices
  /// the link from it: slack cost = `elastic_value_price(...)` ×
  /// col_scale(dep) per raw slack unit, i.e. a raw LP coefficient of
  /// `price × col_scale(dep) / scale_objective`.  0 = the state has no
  /// energy conversion (e.g. a right): priced at the mean `value_cost`
  /// of the energy states of the same link set, else `value_cost_ref`.
  double value_cost {0.0};
  /// The same expression with an energy factor of 1: the price of one
  /// MWh at VOLL, in
  /// physical objective units.  The uniform price is `b ×
  /// value_cost_ref` (b = `elastic_base_cost`, dimensionless).  0 (test
  /// fixtures only) = legacy `penalty × col_scale(dep)` pricing.
  double value_cost_ref {0.0};
  /// `value_cost` is a direct money price (`StateVariable::
  /// elastic_unit_cost`, a `capainst` state: the expansion cost of one
  /// MW as the LP books it), not VOLL × energy factor:
  /// `elastic_value_price` returns it unchanged whatever the α blend /
  /// base, and it is left out of the energy means
  /// (`mean_value_energy_weight`, `elastic_value_fallback_cost`).
  bool direct_price {false};
  /// Price of an ACCEPTED elastic repair (`forward_accept_elastic`),
  /// LP objective cost per physical unit of state violation at the
  /// target phase = `demand_fail_cost [$/MWh] × energy_equivalent_factor
  /// × cost_factor(probability, discount) / scale_objective`.  0 = not
  /// an energy state (the accepted clone prices it with the penalty).
  double accept_cost {0.0};
  /// Back-pointer to the StateVariable this link represents.
  ///
  /// The StateVariable lives in `SimulationLP::m_global_variable_map_`
  /// (a `flat_map` populated once at LP build time, never reshuffled),
  /// so its address is stable for the lifetime of the solver run — the
  /// same lifetime that already couples source and dependent LP columns.
  ///
  /// Used by the SDDP solve passes to read/write runtime values
  /// (col_sol, reduced_cost) directly on the state variable, avoiding
  /// full per-LP `std::vector<double>` snapshots.  Nullable for test
  /// fixtures that exercise cut builders in isolation.
  const StateVariable* state_var {nullptr};
  /// Identity of the state-variable element, for diagnostic logs.
  /// Captured once at link collection time from the simulation registry
  /// Key.  The string_views reference the same stable storage as the
  /// map keys, so they outlive the link for the whole solver lifetime.
  /// LP class identity stored by value.  Mirrors
  /// `StateVariable::Key::class_name` — copied from the source Key
  /// at link-collection time.  Zero-runtime access to both
  /// PascalCase `full_name()` and snake_case `short_name()`.
  LPClassName class_name {};
  std::string_view col_name {};  ///< e.g. "efin", "sini"
  Uid uid {unknown_uid};  ///< Element UID
  /// Scenario / stage identity of the producing state variable.  The same
  /// element uid + col_name is registered once per (scenario, stage) within
  /// a scene, so these are needed to map a link to its counterpart in the
  /// aperture-system state-variable registry (aperture-system cut path).
  ScenarioUid scenario_uid {unknown_uid_of<Scenario>()};
  StageUid stage_uid {unknown_uid_of<Stage>()};
  /// Human-readable element name (e.g. "LMAULE", "RALCO").  Resolved
  /// from `SimulationLP::m_ampl_element_names_` at link-collection time
  /// via a reverse scan of the (class_name, name) → uid map.  Empty
  /// when the element was never registered in the AMPL name map — in
  /// that case diagnostic logs fall back to the numeric uid.
  std::string_view name {};
};

// ─── Cut-emission box-edge bookkeeping ──────────────────────────────────────

/// Per-cut tally of how many contributing links land in each decile band of
/// the source-column box ``[source_low, source_upp]``.
///
/// Shared diagnostic structure used by both
/// ``build_feasibility_cut_physical`` (single-cut path) and
/// ``build_multi_cuts`` (per-link multi-cut path).  The same band-classifier
/// drift between the two emitters used to silently produce subtly different
/// degeneracy thresholds; centralising it here keeps the threshold tunable
/// in exactly one place.
///
/// **Decile bands** (10 % of ``box_width = source_upp − source_low``):
///   - ``upper`` ← clamped value within the top 10 % of the box
///     (``≥ source_upp − 0.10 × box_width``).
///   - ``lower`` ← clamped value within the bottom 10 % of the box.
///   - ``inside`` ← everything else (the middle 80 %).
///
/// The "all-upper" pattern (``all_upper_degenerate()`` returns true) is the
/// signature of a degenerate "every state floored at emax" cut: the master
/// cannot satisfy a floor at every reservoir's emax simultaneously in one
/// phase, so installing such a cut guarantees cascade-infeasibility on the
/// next forward attempt.  Cut emitters use this signal to drop the cut
/// rather than install a doomed retry chain.
///
/// Exposed (rather than kept anonymous) so that the band-classification
/// invariant is unit-testable in isolation, without spinning up a full
/// elastic clone.
struct BoxEdgeStats
{
  int upper {};
  int lower {};
  int inside {};
  std::string upper_names;  ///< Comma-joined element names for WARN message

  /// Total active links contributing to a cut (= ``upper + lower + inside``).
  [[nodiscard]] constexpr int total() const noexcept
  {
    return upper + lower + inside;
  }

  /// True when EVERY active link clamps at the upper edge.  The threshold
  /// of ``≥ 2 active`` keeps the warning quiet for trivial single-link
  /// cuts on a small reservoir while still flaring on the multi-reservoir
  /// degenerate cascade observed on the large hydrothermal case.
  [[nodiscard]] constexpr bool all_upper_degenerate() const noexcept
  {
    return total() >= 2 && upper == total();
  }

  /// Tally one link's clamp into the appropriate decile bucket.
  /// ``clamped`` is the cut's implied source value after the per-link
  /// ``std::clamp(dep_clone_phys, source_low, source_upp)``; the helper
  /// compares it to the box's top / bottom 10 % bands.  Names land in
  /// ``upper_names`` only when the link has a non-empty AMPL name —
  /// otherwise the diagnostic falls back to the numeric uid in the WARN
  /// message that consumes ``upper_names``.
  void tally(double clamped, const StateVarLink& link);
};

// ─── Elastic relaxation result ──────────────────────────────────────────────

/// Result of relaxing one state-variable column via the elastic filter.
/// Contains the relaxation status and the indices of the penalised slack
/// columns added to the LP.
struct RelaxedVarInfo
{
  bool relaxed {false};  ///< True if the column was relaxed (was fixed)
  /// Overshoot slack col (sup > 0 → solution < trial)
  ColIndex sup_col {unknown_index};
  /// Undershoot slack col (sdn > 0 → solution > trial)
  ColIndex sdn_col {unknown_index};
  /// Row index of the elastic fixing equation
  /// `dep_col + sup_col − sdn_col = trial_value` added to the clone
  /// by `relax_fixed_state_variable`.  The dual of this row at the
  /// clone's Phase-1 optimum is the elastic-filter dual component that becomes
  /// the feasibility-cut coefficient on `source_col` — matches
  /// `plp-agrespd.f::AgrElastici` which reads `lp->getRowPrice()[row]`.
  RowIndex fixing_row {unknown_index};

  /// Inward nudge of the fixing row's trial (`trial_value + trial_nudge`,
  /// dependent-column LP units) applied by the elastic clone when the
  /// trial sits ON an edge of its source box
  /// (`ElasticCostPolicy::edge_nudge`); 0 = not nudged.  Cut builders
  /// evaluate the cut at the nudged trial (`v̂ + trial_nudge ×
  /// col_scale(dep)`), which is where the clone's duals and V belong.
  double trial_nudge {0.0};

  /// Legacy price unit of the clone (`κ`, > 0): the clone's absolute
  /// uniform price per physical unit (`b · value_cost_ref`, the
  /// VOLL-equivalent energy price in physical objective units) over the
  /// legacy one (`penalty`, × b under the energy model).  One value per
  /// clone (every relaxed link carries the same κ); for the PLP-parity
  /// models (`plp_unit_rc_tilt`, `unit`) the legacy price is 1 per
  /// physical unit, so κ = b · value_cost_ref (`value_cost_ref` under
  /// `energy`), and the installed-cut z slacks are priced at κ too.
  /// 1 for links without `value_cost_ref` (legacy fixtures).
  ///
  /// A Phase-1 (zero-objective) clone is homogeneous in its slack
  /// prices: scaling them all by κ scales every fixing-row dual and V
  /// by κ and leaves the primal repair unchanged.  The Phase-1 cut
  /// builders divide the duals by κ, so the fcut rows — and every
  /// absolute threshold, margin, dedup and implied-row test applied to
  /// them downstream — are the legacy rows (same row up to the positive
  /// factor κ, which is chosen as 1/κ).  The value solve
  /// (`elastic_value_solve`) never divides: its value is in objective
  /// units.
  double price_scale {1.0};

  /// The state may not be relaxed (`StateVariable::elastic_relax` false):
  /// its dependent column stays fixed at the trial in the clone, with no
  /// slack and no fixing row.  The clone optimum still depends on that
  /// trial, so every cut built from the clone carries the state with the
  /// reduced cost of the fixed column (`pinned_link_terms`).
  bool pinned {false};

  /// Implicit bool conversion: true iff the column was relaxed.
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  operator bool() const noexcept { return relaxed; }
};

/// Cut contribution of the states an elastic clone keeps fixed at the
/// trial (`RelaxedVarInfo::pinned`), see `pinned_link_terms`.
struct PinnedLinkTerms
{
  /// One state: coefficient `sigma` [clone objective ÷ κ per physical
  /// state unit] on `links[link_idx].source_col`.
  struct Term
  {
    std::size_t link_idx {};
    double sigma {};
  };
  std::vector<Term> terms {};
  /// Right-hand side of the terms: Σ σ_i · v̂_i, less what the dropped
  /// terms could contribute over their source boxes.
  double rhs {0.0};
  /// False when a reduced cost was not finite: no valid cut exists.
  bool finite {true};
  /// Some |σ| (per LP unit of the fixed column) reaches the threshold:
  /// the clone optimum depends on a fixed state.
  bool active {false};
};

/// Terms of the states the elastic clone does NOT relax.
///
/// The clone optimum w is a convex function of all incoming states, the
/// relaxed ones x_R and the fixed ones x_F.  Its subgradient is the dual
/// of the fixing row for a relaxed state and the reduced cost rc of the
/// fixed dependent column for a pinned one, so
///
///     0 >= w(x) >= w(v̂) + g_Rᵀ(x_R − v̂_R) + rcᵀ(x_F − v̂_F)
///
/// for every feasible x.  With σ = −g / κ and σ_F = −rc / κ the
/// feasibility cut is  Σ_R σ·x + Σ_F σ·x >= Σ σ·v̂ + w(v̂)/κ.  Without
/// the F terms the row holds only at x_F = v̂_F and removes feasible
/// states.
///
/// @param clone  Solved elastic clone (vertex reduced costs).
/// @param kappa  Divisor of the clone's prices (`price_scale`; 1 for a
///               value cut in objective units).
/// @param eps    A term with |σ| < @p eps is dropped when its largest
///               contribution over the source box is also below @p eps;
///               the rhs gives that contribution up, so the cut stays
///               valid.
[[nodiscard]] PinnedLinkTerms pinned_link_terms(
    const LinearInterface& clone,
    std::span<const StateVarLink> links,
    std::span<const RelaxedVarInfo> link_infos,
    double kappa,
    double eps);

// ─── Optimality cut ─────────────────────────────────────────────────────────

/// Propagate trial values: fix dependent columns to source-column solution
/// via column bounds (lo == hi).  This is the standard SDDP bound-fixing
/// formulation: the reduced cost of the fixed column at optimum is the
/// shadow price of the implicit bound, which becomes the cut coefficient.
void propagate_trial_values(std::span<StateVarLink> links,
                            std::span<const double> source_solution,
                            LinearInterface& target_li) noexcept;

/// Propagate trial values using the source StateVariable's cached
/// col_sol() instead of a full-LP solution span.  This is the only
/// overload used by production SDDP code — the older span-based overload
/// above is kept for tests that drive propagation directly.
void propagate_trial_values(std::span<StateVarLink> links,
                            LinearInterface& target_li) noexcept;

/// Physical-space Benders optimality cut builder.
///
///   α_phys ≥ z_t_phys + Σ_i rc_phys_i · (x_{t-1,i}_phys − v̂_i_phys)
///
/// Intended for use with `LinearInterface::add_equilibrated_row`, which
/// folds `col_scales` and the per-row equilibration internally.  All
/// inputs are in physical space:
///
/// @param alpha_col              α column index in the source phase's LP.
/// @param links                  State-variable linkage descriptors (same
///                               struct the LP-space overload consumes).
///                               `link.dependent_col` selects the target
///                               entry in @p reduced_costs_physical;
///                               `link.source_col` selects the matching
///                               entry in @p trial_values_physical.
/// @param reduced_costs_physical Physical reduced costs of the target
///                               LP's dependent columns — read from
///                               `target_li.get_col_cost()` (which
///                               applies `LP × scale_objective /
///                               col_scale`).
/// @param trial_values_physical  Physical trial values for each link's
///                               source column — read from
///                               `source_li.get_col_sol()[link.source_col]`
///                               (= `LP × col_scale_source`).  Indexed
///                               in parallel with `links`, so entry `i`
///                               corresponds to `links[i]`.
/// @param objective_value_physical Target subproblem optimum in $,
///                               i.e. `target_li.get_obj_value()`.
/// @param cut_coeff_eps          Drop state-var coefficients below this
///                               absolute threshold.  The parameter
///                               default 0 keeps all; the SDDP and
///                               monolithic callers pass
///                               `sddp_options.cut_coeff_eps`, whose
///                               effective default is 1e-8
///                               (`default_sddp_cut_coeff_eps`).
///
/// Returns a SparseRow with:
///   * row[alpha_col] = 1.0
///   * row[source_col] = -rc_phys
///   * row.lowb = obj_phys − Σ rc_phys · v̂_phys
///   * row.uppb = DblMax, row.scale = 1.0
///
/// The caller is expected to pass this row to
/// `LinearInterface::add_equilibrated_row`, which applies the LP's
/// column scales and per-row row-max equilibration to produce the
/// final LP-space row.
[[nodiscard]] auto build_benders_cut_physical(
    ColIndex alpha_col,
    std::span<const StateVarLink> links,
    std::span<const double> reduced_costs_physical,
    std::span<const double> trial_values_physical,
    double objective_value_physical,
    double cut_coeff_eps = 0.0) -> SparseRow;

/// Physical-space Benders cut builder that reads reduced cost and trial
/// value from each link's back-pointer state variable instead of taking
/// flat spans.  The SDDP backward pass uses this overload: the forward
/// pass already mirrors the target LP's `col_sol` / `reduced_cost` onto
/// every `StateVariable` via `capture_state_variable_values`, so the
/// builder can read the live values directly without re-taking the full
/// per-LP snapshots.
///
///   rc_phys  = state_var->reduced_cost_physical(scale_objective)
///            = rc_LP[dep] · scale_objective / col_scale[dep]
///              (the DEPENDENT column's own scale — never the source
///              column's `var_scale`, which ruiz makes different)
///   v̂_phys  = state_var->col_sol_physical()
///   lowb    = objective_value_physical − Σ rc_phys · v̂_phys
///   row[src_col] = −rc_phys,  row[alpha_col] = 1.0
///
/// The returned row carries no `already_lp_space` flag: `add_row` on an
/// equilibrated LP will fold `col_scales` and run per-row row-max
/// equilibration, so the resulting row is well-conditioned without any
/// post-hoc `rescale_benders_cut` pass.
///
/// @param alpha_col               α column in the source phase's LP.
/// @param links                   State-variable linkage descriptors.
///                                Links with a null `state_var` contribute
///                                zero (rc_phys = v̂_phys = 0), matching
///                                the test-fixture convention.
/// @param objective_value_physical Target subproblem optimum in $,
///                                i.e. `target_li.get_obj_value()`.
/// @param scale_objective         Global objective scale (required so
///                                `reduced_cost_physical()` can descale
///                                the LP reduced cost to $/phys_unit).
/// @param cut_coeff_eps           Drop state-var coefficients below this
///                                absolute threshold (parameter default
///                                0 = keep all; option default 1e-8, see
///                                the overload above).
[[nodiscard]] auto build_benders_cut_physical(
    ColIndex alpha_col,
    std::span<const StateVarLink> links,
    double objective_value_physical,
    double scale_objective,
    double cut_coeff_eps = 0.0) -> SparseRow;

/// Physical-space Benders cut builder that reads reduced cost from an
/// arbitrary `LinearInterface` (typically an elastic clone) and trial
/// value from each link's back-pointer `StateVariable`.  Intended for
/// cut paths whose rc comes from a local LP solve rather than the base
/// forward pass — the forward-pass feasibility cut and the aperture
/// per-aperture cut both fit this shape.
///
///   rc_phys  = rc_source.get_col_cost()[link.dependent_col]
///              (`ScaledView`: `LP × scale_objective / col_scale`)
///   v̂_phys  = link.state_var->col_sol_physical()
///
/// `scale_objective` is not a parameter: it is embedded in the
/// `get_col_cost()` view.  The clone must have been solved (rc and col
/// solution available) before this call.
[[nodiscard]] auto build_benders_cut_physical(
    ColIndex alpha_col,
    std::span<const StateVarLink> links,
    const LinearInterface& rc_source,
    double objective_value_physical,
    double cut_coeff_eps = 0.0) -> SparseRow;

// ─── Strengthened Benders cut (integer_cuts_mode = strengthened) ────────────

/// Result of `build_strengthened_benders_cut`.
struct StrengthenedCutResult
{
  /// The emitted cut `α + Σ(−λ_i)·x_i ≥ rhs` with
  /// `rhs = max(lp_rhs, mip_rhs)` — the LP-relaxation cut, tightened
  /// by the Lagrangian intercept when the MIP solve succeeded.
  SparseRow row {};
  /// LP-relaxation intercept `b_LP = z*_LP − ⟨λ, v̂⟩` (the certified
  /// Theorem-O1 baseline).
  double lp_rhs {};
  /// Lagrangian intercept `m* = L(λ) − ⟨λ, v̂⟩` from the single MIP
  /// solve.  Equals `lp_rhs` when the MIP was skipped / failed.
  double mip_rhs {};
  /// True when the MIP intercept was applied (`mip_rhs > lp_rhs`).
  bool tightened {false};
};

/// Strengthened Benders optimality cut for an integer-bearing target
/// subproblem (Zou, Ahmed & Sun 2019 §5; Theorem SB1 / Corollary SB2 in
/// `docs/analysis/investigations/sddp/sddip_integer_expansion_2026-07.md`).
///
/// On a CLONE of @p target_li (never mutated; state pins `dep = v̂`
/// must be in place, i.e. post-`propagate_trial_values`):
///
///  1. relax integrality, solve the **LP relaxation** at v̂ →
///     `z*_LP` and pinned reduced costs λ (the sound LP-relaxation
///     duals — a MIP re-solve has none);
///  2. build the Theorem-O1 cut `α + Σ(−λ_i)x_i ≥ z*_LP − ⟨λ, v̂⟩`
///     (`cut_coeff_eps` filter as usual; dropped links get λ_i = 0);
///  3. restore integrality, relax every pinned dependent column to its
///     physical source box `[source_low, source_upp]`, charge `−λ_i`
///     on each kept dependent column's objective coefficient, and
///     solve ONE MIP.  Its physical optimum is directly the
///     strengthened intercept `m* = L(λ) − ⟨λ, v̂⟩`;
///  4. emit `rhs = max(b_LP, m*)` — valid for every state in the box
///     by weak Lagrangian duality, and never looser than the LP cut.
///
/// The strengthening MIP runs under @p mip_opts — callers should pin a
/// tight `mip_gap` (the incumbent value over-tightens by up to
/// gap × |m*|; see the investigation doc §6.3) and a `time_limit`.
///
/// @return nullopt when the LP-relaxation solve fails (caller falls
///         back to its legacy cut path).  Otherwise the cut, with
///         `tightened == false` when the MIP solve failed / timed out
///         (the row is then the plain LP-relaxation cut — still valid).
[[nodiscard]] auto build_strengthened_benders_cut(
    ColIndex alpha_col,
    std::span<const StateVarLink> links,
    const LinearInterface& target_li,
    double cut_coeff_eps,
    const SolverOptions& lp_opts,
    const SolverOptions& mip_opts) -> std::optional<StrengthenedCutResult>;

/// Physical-space *feasibility* cut builder — PLP / classical-Benders
/// convention (no α term).  Produces a pure state-coupling constraint
///   Σ πᵢ · sᵢ ≥ Σ πᵢ · v̂ᵢ + Σ slack_iᵢ
/// where πᵢ is the dual of the fixing equation
/// `dep_col + sup − sdn = v̂` at the elastic clone's Phase-1 optimum,
/// and `slack_i = x[sup_i] - x[sdn_i]` is the net slack activation
/// (the amount the trial had to move to become feasible).  Matches
/// `plp-agrespd.f::AgrElastici` line-for-line (`lp->getRowPrice()[row]`
/// for the coefficient, `(b[row] + dx) * ray[i]` for the RHS term).
///
/// Why no α: a feasibility cut certifies "this trial point leads to
/// downstream infeasibility" — it carries no lower-bound information
/// on the expected future cost.  Mixing α into the cut would let the
/// master drive α negative to "satisfy" the cut trivially (the
/// LB-frozen-at-0 pathology).
///
/// @param links                   State-variable linkage descriptors.
///                                Each link contributes its
///                                `source_col` coefficient derived
///                                from its paired `link_info.fixing_row`.
/// @param link_infos              RelaxedVarInfo per link (same order
///                                and size as @p links).  Provides
///                                `fixing_row` for the row-dual read
///                                and `sup_col`/`sdn_col` for the
///                                slack-activation term in the RHS.
/// @param rc_source               Solved elastic clone — must have
///                                `crossover = true` so `get_row_price()`
///                                returns a valid vertex dual.
/// @param cut_coeff_eps           Drop state-var coefficients below
///                                this absolute threshold (default 0).
/// @param niter                   Unused; retained for signature
///                                stability (the former niter-scaled
///                                RHS bump is disabled, PLP parity).
/// @param link_rule               Which priced links enter the cut.
///                                `all` (default) keeps
///                                every link with |πᵢ| ≥ cut_coeff_eps:
///                                the classical L-shaped feasibility cut
///                                (Van Slyke & Wets 1969; Birge &
///                                Louveaux 2011, §5.1), valid for any
///                                number of coupled reservoirs.  `plp`
///                                also drops links whose slack barely
///                                moved (PLP `osicallsc.cpp`); exact with
///                                one reservoir, but it can remove
///                                feasible states when several are
///                                coupled.  See `FeasibilityCutLinks`.
///
/// States the clone does not relax (`RelaxedVarInfo::pinned`) enter with
/// the reduced cost of their fixed column under both rules
/// (`pinned_link_terms`); an empty row is returned when one is not finite.
[[nodiscard]] auto build_feasibility_cut_physical(
    std::span<const StateVarLink> links,
    std::span<const RelaxedVarInfo> link_infos,
    LinearInterface& rc_source,
    double cut_coeff_eps,
    int niter,
    FeasibilityCutLinks link_rule = default_feasibility_cut_links) -> SparseRow;

// ─── Elastic filter ─────────────────────────────────────────────────────────

/// Relative floor of every energy-priced elastic slack weight: a state
/// costs at least `k_elastic_cost_floor × base_cost`, so a zero (or
/// non-finite-factor) energy cost never makes its slack free, also at
/// `elastic_energy_alpha = 1` where the blend has no base term.
inline constexpr double k_elastic_cost_floor = 1e-3;

/// Mean ABSOLUTE normalised energy weight `|elastic_cost| /
/// elastic_cost_ref` over the energy-priced links of @p links with a
/// non-zero cost: the default `elastic_base_cost` of the price blend,
/// so the uniform and the energy term share one scale.  1 when no link
/// carries an energy cost.
[[nodiscard]] double mean_elastic_energy_weight(
    std::span<const StateVarLink> links) noexcept;

/// Mean normalised absolute energy price `value_cost / value_cost_ref`
/// over the links of @p links with a positive `value_cost`: the default
/// `elastic_base_cost` b of the value-solve price blend, so that
/// `b · value_cost_ref` is the mean absolute energy price of the
/// phase's energy states.  1 when no link carries one.
[[nodiscard]] double mean_value_energy_weight(
    std::span<const StateVarLink> links) noexcept;

/// THE elastic slack price, per PHYSICAL unit of the state violation of
/// @p link, in physical objective units (before the `col_scale(dep)`
/// lift and the `scale_objective` division of `add_col*`):
///   max((1 − α) · b · ref + α · c, k_elastic_cost_floor · b · ref),
/// ref = `link.value_cost_ref`, c = `link.value_cost`, or @p fallback
/// when the state has no energy conversion (`value_cost` 0).  Callers
/// pass α = 0 under `elastic_cost_model = penalty` (uniform price
/// b · ref for every state).  A non-positive @p base counts as 1.
/// nullopt when the link carries no absolute reference (`value_cost_ref`
/// 0, test fixtures).
[[nodiscard]] std::optional<double> elastic_value_price(
    const StateVarLink& link,
    double alpha,
    double base,
    double fallback) noexcept;

/// The absolute fallback price of the states without an energy
/// conversion in @p links: the mean `value_cost` of the links that have
/// one, else 0 (each link then falls back to its own `value_cost_ref`).
[[nodiscard]] double elastic_value_fallback_cost(
    std::span<const StateVarLink> links) noexcept;

/// Slack-pricing policy for the elastic Phase-1 clone.
///
/// Selects how `elastic_filter_solve` prices the per-link slack pair
/// (`sup` pulls the state down, `sdn` lifts it up) on the clone's
/// zeroed objective.  Default-constructed instances reproduce the
/// legacy behaviour byte-for-byte, so every existing call site
/// compiles and behaves unchanged.
struct ElasticCostPolicy
{
  enum class Model : uint8_t
  {
    /// Legacy gtopt pricing: both slack directions cost
    /// `penalty × dep_scale_phys` (see `compute_relaxation_specs`).
    penalty_scaled = 0,
    /// PLP `AgrElastici` pricing (plp-agrespd.f:496-815 +
    /// osicallsc.cpp:611-768): unit costs with a reduced-cost tilt
    /// toward the cheapest reservoir —
    ///   sdn (raises the state; PLP "sp"): `1 + max(tilt, 0)`
    ///   sup (lowers the state; PLP "sn"): `1 − min(tilt, 0)`
    /// with `tilt = rc_tilt_factor × rc_prev_phys` and
    /// `rc_prev_phys = StateVariable::source_reduced_cost() ×
    /// scale_objective / var_scale` — the source column's reduced
    /// cost in the PREVIOUS phase's last solved basis, lifted to the
    /// LP-folded "physical" convention (cost_factor stays folded,
    /// same as every other rc consumer).  Ignores the `penalty`
    /// argument and the phase discount.  The `(1 ± tilt)` price is
    /// per PHYSICAL unit — multiplied by `dep_scale_phys`
    /// (= `col_scale(dep)`) at spec time, because PLP's LP is
    /// UNSCALED so its flat unit costs ARE physical prices; a per-RAW
    /// price would under-charge auto-scaled state columns by exactly
    /// `col_scale` and skew the repair toward them (the 2-yr-case
    /// 0.1-vs-1.0 cut-coefficient leak).  Links with a null
    /// `state_var` (test fixtures) get tilt = 0, i.e. cost exactly
    /// `1.0 × col_scale(dep)` — PLP's value when rc = 0 on an
    /// unscaled column.
    plp_unit_rc_tilt = 1,
    /// Flat unit costs, NO rc tilt: both slack directions cost
    /// exactly 1.0 per PHYSICAL unit (`× dep_scale_phys`, same
    /// rationale as `plp_unit_rc_tilt`) — the Füllner–Rebennack
    /// §17.2 Phase-1 objective `eᵀy⁺ + eᵀy⁻`
    /// (`elastic_filter_mode = elastic_recursive`).  Physical pricing
    /// makes the clone optimum V measure physical repair, so the
    /// §17.3 intercept `σᵀv̂ + V` composes in one unit system and
    /// `σ_phys = σ_view / col_scale(dep)` lands at ±1 on every
    /// active link.  Ignores `penalty` and the phase discount.
    unit = 2,
  };
  Model model {Model::penalty_scaled};
  /// Convex blend of the Phase-1 slack weight of an energy-priced link
  /// (`sddp_options.elastic_energy_alpha` α in [0, 1],
  /// `sddp_options.elastic_base_cost` b):
  ///   weight = max((1 − α) · b + α · |w|, k_elastic_cost_floor · b),
  ///   w = elastic_cost / elastic_cost_ref
  /// (the normalised energy weight; |w| so a negative energy factor never
  /// makes a slack profitable, the floor so a zero one is never free).
  /// α = 1 (default) is the pure energy price |w| and α = 0 the uniform
  /// price b, both bit for bit where the floor does not bind.  With an
  /// absolute reference (`value_cost_ref > 0`, every production link)
  /// the same blend is taken in absolute objective units, for the
  /// Phase-1 clones and the value solve alike (`elastic_value_price`):
  /// `max((1 − α)·b·value_cost_ref + α·value_cost, k_elastic_cost_floor
  /// · b·value_cost_ref)` (× col_scale(dep)); b stays dimensionless and
  /// α is taken as 0 for links without `elastic_cost_ref` (the
  /// `penalty` model: uniform price b · value_cost_ref).
  double energy_alpha {1.0};
  /// b; 0 = unset: the mean energy factor of the link set
  /// (`mean_value_energy_weight`) for the money price, 1 for the legacy
  /// normalised weight of fixtures without `value_cost_ref`.
  double base_cost {0.0};
  /// PLP's 0.01 multiplier on the previous-basis reduced cost.
  double rc_tilt_factor {0.01};
  /// Global objective scale used to lift the stored raw rc to the
  /// physical convention (`rc_phys = rc_raw × scale_objective /
  /// var_scale`).  Callers pass `li.scale_objective()`.
  double scale_objective {1.0};
  /// Box-edge nudge (`sddp_options.fcut_strip_edge_duals`), relative to
  /// the source box width (0 = off).  A link whose trial sits exactly on
  /// an edge of its source box has its fixing row moved inward by
  /// `edge_nudge × max(1, width)` (LP units) and its outward slack
  /// capped there.  At the edge the fixing-row dual is degenerate: going
  /// out of the box is priced, going in is free, so every σ between 0
  /// and the slack price is optimal and solvers return the slack price.
  /// The aggregated cut then prices every state parked at emin / emax
  /// although moving it repairs nothing, and the previous phase meets
  /// the cut by moving one of them (2026-12-07 XM case: 500 fcut cycles,
  /// 8 of 9 cut coefficients on reservoirs at emin).  Just inside the
  /// box the dual is the true sensitivity (0 for a state that repairs
  /// nothing); the clone's duals are a dual-feasible solution of the
  /// edge problem too, so the cut built at the nudged trial is valid.
  double edge_nudge {0.0};
  /// Consumed-nudge shrink κ (`sddp_options.fcut_edge_nudge_shrink`,
  ///). When the nudge's free water covers the whole
  /// repair, the clone is re-solved at the trial (true V(v̂)) and then
  /// inside the box with one uniform LP-unit nudge
  /// δ = max(κ·V(v̂) / Σ c_k, kElasticNudgeTolFactor × feasible_eps), so
  /// its duals are the interior sensitivities instead of the degenerate
  /// edge duals.  0 = legacy (keep the at-trial clone and its edge
  /// duals).
  double edge_nudge_shrink {0.0};
  /// Uniform absolute nudge in LP units, capped by the relative
  /// `edge_nudge` one (0 = relative only).  Set by the consumed-nudge
  /// retry.
  double edge_nudge_abs {0.0};
  /// The consumed-nudge retry's own solve: skip the consumed check.
  bool edge_nudge_final {false};
  /// Box-edge free bound (`sddp_options.fcut_edge_dual_mode = free_bound`,
  ///): for a trial on an edge of its source box, drop the
  /// dependent column's (redundant) bound on that edge in the clone, so
  /// the fixing-row dual carries no box multiplier.  Exact, no extra
  /// solve; replaces the nudge when set.
  bool edge_free_bound {false};
  /// Slacks without the trial-dependent caps `sup ≤ trial − low`,
  /// `sdn ≤ upp − trial` (elastic_recursive; the dependent column's box
  /// already bounds the state).  An active cap prices the cap instead of
  /// the state: |σ| > c and a cut that may not cut its own trial (review
  /// G1 of). The free_bound edge cap (outward slack 0 at an
  /// edge, whose dependent bound is freed) is kept.
  bool uncapped_slacks {false};
  /// Box reduced-cost strip (`fcut_edge_dual_mode = rc_strip | both`,
  ///): `build_elastic_recursive_cut` uses σ − rc(dep)
  /// with the corrected intercept (Theorem 2 of the review).
  bool edge_rc_strip {false};
  /// Second solve of the clone (`sddp_options.elastic_second_pass`):
  /// re-solve warm from the pass-1 basis with this algorithm and read
  /// the duals / V from it.  nullopt = single solve (legacy).  The
  /// consumed-nudge retries run with this algorithm.
  std::optional<LPAlgo> second_pass {};
  /// Price factor of the §17.2 `+ I z` slacks on the installed
  /// feasibility-cut rows (elastic_recursive), relative to the state
  /// slacks (1 = same price per physical unit).  At 1 a cut row that a
  /// state relieves one-for-one (`efin_r ≥ b` and the state's own
  /// initial volume) ties with that state's slack: the fixing-row dual
  /// is then degenerate in [−c, 0], the solver may relax the cut row
  /// instead and return σ = 0 for every state, and the elastic_recursive cut
  /// has no coefficient (HOLGURAS, scene dropped).  A factor > 1 makes moving
  /// the state strictly cheaper, so the clone relaxes a cut row only for the
  /// part no state can repair; the cut stays valid for any positive price (V(x)
  /// = 0 ⇔ x feasible).
  double fcut_z_factor {1.0};
};

/// Default `ElasticCostPolicy::edge_nudge` of the SDDP elastic clones
/// (`sddp_options.fcut_strip_edge_duals = true`): 1e-5 of the box width.
inline constexpr double kElasticEdgeNudge = 1e-5;

/// Floor of the consumed-nudge retry's uniform nudge, in multiples of
/// the solver's primal feasibility tolerance (`feasible_eps`, 1e-6 when
/// unset): a nudge at the tolerance is invisible to the solver and the
/// degenerate edge duals come back (p43 offline sweep).
inline constexpr double kElasticNudgeTolFactor = 10.0;

/// Default `ElasticCostPolicy::fcut_z_factor` of the SDDP elastic clones
/// (`sddp_options.fcut_slack_cost_factor`, applied with
/// `fcut_strip_edge_duals = true`).  The run-time value comes from the
/// defaults file; this constant is the documented default for callers
/// outside the SDDP options path (tests, tools).
inline constexpr double kElasticFcutZFactor = 2.0;

/// Relax a single fixed state-variable column to its physical source bounds,
/// adding penalised slack variables.
/// Returns a RelaxedVarInfo with the relaxation status and slack column
/// indices.  Converts to bool (true iff relaxed) for backward compatibility.
[[nodiscard]] RelaxedVarInfo relax_fixed_state_variable(
    LinearInterface& li,
    const StateVarLink& link,
    PhaseIndex phase_index,
    double penalty);

/// One elasticized feasibility-cut row in the clone
/// (`elastic_filter_mode = elastic_recursive` only): the installed cut
/// row `a_rᵀx ≥ b_r` received a slack `z_r ≥ 0` with raw coefficient
/// +1 (`a_rᵀx + z_r ≥ b_r`) and cost = `row_scale(r)` — one raw z
/// unit relaxes the PHYSICAL cut LHS by the row's composite scale, so
/// this prices z per physical unit of violation, consistent with the
/// state-slack pricing.  The Füllner–Rebennack §17.2 `+ I z` term
/// keeps the Phase-1 clone solvable when a previously-installed cut
/// is itself unsatisfiable at the trial.
struct FcutSlackInfo
{
  RowIndex row {unknown_index};  ///< Cut row index (clone == source LP)
  ColIndex z_col {unknown_index};  ///< The added z_r slack column
};

/// Result of the elastic-filter clone–solve step.
/// Contains the solved LP clone and per-link slack column information.
struct ElasticSolveResult
{
  LinearInterface clone;  ///< Elastic clone (solved when `solved == true`)
  /// One RelaxedVarInfo per outgoing link (same order as @p links)
  std::vector<RelaxedVarInfo> link_infos {};
  /// One entry per elasticized feasibility-cut row (empty unless the
  /// caller passed `elastic_fcut_rows` — elastic_recursive mode).
  std::vector<FcutSlackInfo> fcut_infos {};
  /// True when the clone reached an optimal solution and its duals /
  /// primal values are usable for cut construction.  False when the
  /// clone itself came back non-optimal (i.e. state-variable
  /// relaxation alone cannot restore feasibility — infeasibility is
  /// rooted in rows the elastic filter cannot relax).  When false,
  /// callers should treat the clone as diagnostic-only (write it to
  /// disk for post-mortem) and NOT read duals from it.
  bool solved {true};
  /// Copied from `ElasticCostPolicy::edge_rc_strip`: the cut builder
  /// strips the dependent columns' box reduced costs from σ.
  bool rc_strip {false};
  /// V of pass 1 (NaN without a second pass) and the wall time of the
  /// second pass in seconds (0 without one).
  double v_first_pass {std::numeric_limits<double>::quiet_NaN()};
  double second_pass_seconds {0.0};
  /// Wall time of the pass-1 clone solve in seconds.
  double first_pass_seconds {0.0};
};

/// Clone the LP, apply elastic relaxation on fixed state-variable columns,
/// and solve the clone.  The original LP is never modified.
///
/// α is intentionally outside the state-variable pool this filter
/// operates on: callers (via `collect_state_variable_links`) already
/// exclude α from @p links, so α never receives slack variables and
/// its bounds are left untouched in the clone.  The Chinneck Phase-1
/// objective zeroing applies to every column including α AND to the
/// LP's objective CONSTANT (the solver-native offset from
/// `add_obj_constant` — demand-fail Option-A baseline, boundary-cut
/// c̄, …), so `clone.get_obj_value()` is the pure slack activation.
/// With α kept at whatever bounds the source LP has (pinned at 0 by
/// bootstrap or freed by a prior optimality cut), the clone's solve
/// measures the true feasibility gap on the forward state variables
/// without α absorbing it.
///
/// @param li                The LP to clone (not modified)
/// @param links             Outgoing state-variable links from the previous
/// phase.  Must not contain the α column — `collect_state_variable_links`
/// skips α by class name.
/// @param penalty           Elastic penalty coefficient for slack variables
/// @param opts              Solver options for the clone solve
/// @param cost_policy       Slack pricing model (default: legacy
///                          `penalty × dep_scale_phys`; the
///                          state_repair mode passes
///                          `plp_unit_rc_tilt`, elastic_recursive
///                          passes `unit`).
/// @param elastic_fcut_rows Feasibility-cut rows already installed in
///                          @p li to relax with a `+z_r` slack in the
///                          clone (`a_rᵀx + z_r ≥ b_r`, unit cost —
///                          the §17.2 `+ I z` term).  Default empty:
///                          no cut row is touched (legacy behaviour,
///                          byte-identical for every existing mode).
///                          The added slacks are reported in
///                          `ElasticSolveResult::fcut_infos`.
/// @return Solved elastic clone and per-link slack info, or nullopt if
///         no columns were fixed or the clone solve failed.
[[nodiscard]] auto elastic_filter_solve(
    const LinearInterface& li,
    std::span<const StateVarLink> links,
    double penalty,
    const SolverOptions& opts,
    const ElasticCostPolicy& cost_policy = {},
    std::span<const RowIndex> elastic_fcut_rows = {})
    -> std::optional<ElasticSolveResult>;

/// Elastic clone that KEEPS the original objective: the fixed state
/// columns are relaxed with penalised slacks (same slacks and fixing
/// rows as `elastic_filter_solve`) and the clone is solved.  Because the
/// objective is kept in absolute LP units, every slack is priced in the
/// same absolute units, whatever `elastic_cost_model` is: the
/// money price `elastic_value_price` (VOLL × energy factor × cost_factor
/// / scale_objective, blended by α within those
/// units) × col_scale(dep) — never the flat Phase-1 `penalty`, which is
/// kept only for links without `value_cost_ref` (test fixtures).  Its
/// optimum is the LP's cost plus the penalised state violation — a
/// relaxation, so its value and fixing-row duals give a cut that
/// under-estimates the original value wherever it is finite
/// (`aperture_failure_value = elastic`).  nullopt when no link is
/// relaxable; `solved == false` when the clone is not optimal.
[[nodiscard]] auto elastic_value_solve(const LinearInterface& li,
                                       std::span<const StateVarLink> links,
                                       double penalty,
                                       const SolverOptions& opts,
                                       ElasticCostPolicy cost_policy = {})
    -> std::optional<ElasticSolveResult>;

/// Chinneck-style elastic IIS filter.
///
/// Single-pass deletion-filter approximation of Chinneck's elastic algorithm
/// (2008, *Feasibility and Infeasibility in Optimization*, §3.5).
///
/// Procedure:
/// 1. Clone the LP and relax every fixed state-variable bound with two
///    penalised slack variables (same as `elastic_filter_solve()`).
/// 2. Solve the relaxed clone with @p penalty.  If it is itself infeasible
///    or some other solver error occurs, return nullopt.
/// 3. Inspect the slack values:
///      - links whose `sup` and `sdn` are both ≤ @p slack_tol are NOT
///        contributing to the infeasibility ("non-essential")
///      - links with at least one slack > @p slack_tol form the IIS
///        candidate set
/// 4. Re-fix the non-essential links to their original `trial_value`
///    (drop their slack columns out of consideration by zeroing the
///    upper bound on `sup`/`sdn`) and re-solve.  If the re-solve stays
///    feasible at the same penalty cost, the IIS is confirmed.  If it
///    becomes infeasible (one of the supposedly non-essential links was
///    actually essential due to penalty competition), undo the re-fix
///    and fall back to the conservative full-elastic IIS.
///
/// The returned `ElasticSolveResult` carries `link_infos` whose `sup_col`
/// / `sdn_col` are reset to `unknown_index` for non-essential links, so
/// downstream `build_multi_cuts()` skips them and emits cuts only on the
/// IIS subset.
///
/// @param li        The LP to clone (not modified)
/// @param links     Outgoing state-variable links from the previous phase
/// @param penalty   Elastic penalty coefficient (smaller than for
///                  `elastic_filter_solve` is fine — IIS uses *which*
///                  slack is non-zero, not by how much it dominates cost)
/// @param opts      Solver options
/// @param slack_tol Tolerance for considering a slack "active" (default 1e-6)
/// @return Solved IIS-filtered clone and link-infos, or nullopt on failure.
[[nodiscard]] auto chinneck_filter_solve(const LinearInterface& li,
                                         std::span<const StateVarLink> links,
                                         double penalty,
                                         const SolverOptions& opts,
                                         double slack_tol = 1e-6)
    -> std::optional<ElasticSolveResult>;

/// @brief Result structure for feasibility cut building
struct FeasibilityCutResult
{
  SparseRow cut {};  ///< The feasibility Benders cut
  ElasticSolveResult elastic;  ///< Clone + slack info (for multi-cut)
};

/// Build a Benders feasibility cut from a solved elastic clone.
///
/// This wraps the common pattern: clone → relax → solve → extract cut.
/// The function calls `elastic_filter_solve()` internally.
///
/// @param li          The LP to clone (not modified)
/// @param alpha_col   α column in the source phase's LP
/// @param links       Outgoing state-variable links from the source phase
/// @param penalty     Elastic penalty coefficient
/// @param opts        Solver options
/// @param scale_alpha     Unused; retained for source compatibility (the
///                        physical builder folds column scales itself).
/// @param scale_objective Unused; retained for source compatibility.
/// @return A feasibility cut (SparseRow) and the ElasticSolveResult,
///         or nullopt if the elastic solve fails.
[[nodiscard]] auto build_feasibility_cut(const LinearInterface& li,
                                         ColIndex alpha_col,
                                         std::span<const StateVarLink> links,
                                         double penalty,
                                         const SolverOptions& opts,
                                         double scale_alpha = 1.0,
                                         double scale_objective = 1.0)
    -> std::optional<FeasibilityCutResult>;

/// Build per-slack bound-constraint cuts from a solved elastic clone.
///
/// For each outgoing link whose slack was activated (non-zero) in the
/// elastic-clone solution, this function generates one feasibility cut
/// on the source column:
///
///   π · source_col ≥ π · clamp(v̂ + dx · scale, source_low, source_upp)
///
///   π   = −row_dual[fixing_row]   (signed sensitivity dual at the
///                                   elastic clone's optimum)
///   dx  = sdn_val − sup_val       (net slack activation on the
///                                   fixing row ``dep + sup − sdn = v̂``)
///
/// Per-link drops (mirroring PLP `osicallsc.cpp::osi_lp_get_feasible_cut`):
///   1. ``|π| < cut_coeff_eps``                       — drop tiny duals.
///   2. ``|π · dx| < 1e-9 × (|π · v̂| + 1e-8)``        — drop sub-tolerance
///      slack activations (the ``dx``-relative low-activation filter).
///
/// Whole-family drop (gtopt-specific guard, no PLP equivalent):
///   - When EVERY surviving per-link cut clamps at ``source_upp``
///     (top 10 % of ``[source_low, source_upp]``), the family is a
///     "every state floored at emax" degenerate cut.  Master retries
///     installing such a family always cascade-fail (the master cannot
///     reach emax on every reservoir simultaneously in one phase).
///     The function CLEARS its return vector in that case so the
///     caller sees "no cut produced" and declares infeasibility
///     directly, skipping the wasted retry chain (the large hydrothermal case:
///     28 backtracks → 0).  A WARN is emitted naming the reservoirs.
///
///   - When the clone optimum depends on a state it does not relax
///     (`PinnedLinkTerms::active`) no per-state bound is valid (it holds
///     only at the trial of that state): the vector is empty and the
///     caller installs the aggregated cut, which carries the state.
///
/// @param elastic        Solved elastic clone + per-link slack info
///                       (non-const because reading dual prices may
///                       trigger ``ensure_duals()`` on the backend).
///                       Per-direction slack costs
///                       (``slack_cost_sup``/``slack_cost_sdn``)
///                       are read directly from the clone's slack
///                       column costs via ``get_col_cost_raw()``,
///                       which transparently picks up the asymmetric
///                       bias applied at relaxation time and any
///                       future per-link variation.  No external
///                       penalty parameter needs to be plumbed
///                       through — the elastic clone is the single
///                       source of truth for slack pricing.
/// @param links          Outgoing state-variable links (same order
///                       as ``elastic.link_infos``).
/// @param context        LP context for the generated cut rows.
/// @param cut_coeff_eps  Threshold for the ``|π| < ε`` drop above
///                       (default 1e-8 in production, override for
///                       tests).
/// @param niter          Iteration counter; controls the outward
///                       FactEPS perturbation (``1e-10 × niter``).
/// @return Vector of feasibility cuts (one per surviving link), OR
///         an empty vector when the whole-family degeneracy guard
///         fires.  Caller (``sddp_forward_pass.cpp``) treats empty
///         as "no feasibility cut produced" and flags the scene
///         infeasible.
[[nodiscard]] auto build_multi_cuts(ElasticSolveResult& elastic,
                                    std::span<const StateVarLink> links,
                                    const LpContext& context,
                                    double cut_coeff_eps,
                                    int niter) -> std::vector<SparseRow>;

// ─── Feasibility-cut progress check ──────────────────────────────────────────

/// Relative tolerance under which a feasibility-cut row counts as NOT
/// violated at the trial state (`fcut_trial_violation`), and under which
/// two trial states count as equal (`same_trial_state`).
inline constexpr double fcut_no_progress_tol = 1e-7;

/// Solver feasibility tolerance assumed by `apply_fcut_inward_margin`
/// when the forward solver options leave `feasible_eps` unset (the
/// CPLEX / HiGHS / CLP default).
inline constexpr double kDefaultFcutFeasEps = 1e-6;

/// Trial value of a link: the source state variable's last physical
/// solution (`col_sol_physical()`, what the cut builders read as v̂),
/// else `trial_value` (cut-builder fixtures without a state variable).
[[nodiscard]] double link_trial_value(const StateVarLink& link) noexcept;

/// Relative violation of a physical-space feasibility-cut row at the
/// trial state of `links` (the outgoing links of the cut's phase):
///
///   max(lowb − a·v̂, a·v̂ − uppb, 0) / max(1, Σ|aᵢ v̂ᵢ|, |finite side|)
///
/// A row at or below `fcut_no_progress_tol` does not cut off the trial
/// state, so re-solving the phase under it cannot move the trial: the
/// forward backtrack makes no progress.  Infinite sides are ignored.
/// A row with a column that is not the source column of any link
/// cannot be evaluated and returns +inf (counted as progress).
[[nodiscard]] double fcut_trial_violation(
    const SparseRow& row, std::span<const StateVarLink> links) noexcept;

/// True when an installed feasibility-cut row `inst_coefs · x ≥
/// inst_lowb` (physical space, upper side free) already implies @p row:
/// both have the same columns, the coefficients of @p row are a common
/// positive multiple `r` of the installed ones (within
/// `fcut_no_progress_tol`), @p row has no finite upper side, and
/// `row.lowb ≤ r · inst_lowb` up to `fcut_no_progress_tol · max(1,
/// |row.lowb|)`.  Installing such a row changes nothing in the LP, so a
/// trial violation of it is the solver tolerance the installed row is
/// already kept to (`SDDPOptions::fcut_skip_implied`).
[[nodiscard]] bool fcut_row_implied(
    const SparseRow& row,
    std::span<const std::pair<ColIndex, double>> inst_coefs,
    double inst_lowb) noexcept;

/// LP algorithm the forward elastic clone runs with
/// (`sddp_options.elastic_algorithm`) given the forward pass's @p fwd.
[[nodiscard]] constexpr LPAlgo resolve_elastic_algorithm(ElasticAlgorithm mode,
                                                         LPAlgo fwd) noexcept
{
  switch (mode) {
    case ElasticAlgorithm::inherit:
      return fwd;
    case ElasticAlgorithm::solver_default:
      return LPAlgo::default_algo;
    case ElasticAlgorithm::primal:
      return LPAlgo::primal;
    case ElasticAlgorithm::dual:
      return LPAlgo::dual;
    case ElasticAlgorithm::barrier:
      return LPAlgo::barrier;
  }
  return fwd;
}

/// Pass-2 algorithm of the elastic clones (`sddp_options.
/// elastic_second_pass`): nullopt = single solve.
[[nodiscard]] constexpr std::optional<LPAlgo> elastic_second_pass_algorithm(
    ElasticSecondPass mode) noexcept
{
  switch (mode) {
    case ElasticSecondPass::none:
      return std::nullopt;
    case ElasticSecondPass::crossover:
      return LPAlgo::primal;
    case ElasticSecondPass::dual:
      return LPAlgo::dual;
  }
  return std::nullopt;
}

/// True when the elastic clone's pass-1 solve under @p opts is a cold
/// barrier WITH crossover, i.e. it already ends on a vertex (basic
/// solution, vertex duals):
///   - `force_barrier_crossover` (the backend forces barrier + primal
///     crossover over any `.prm` LPMethod), or
///   - `algorithm == barrier` with `crossover != none`,
/// and in both cases no `advanced_basis` (a warm start wins over
/// `force_barrier_crossover` and turns `barrier` into a simplex method).
/// `automatic` / `default_algo` are not counted: the solver may pick a
/// simplex method.  Such a pass 1 gets NO `elastic_second_pass` re-solve
/// (owner decision 2026-12-20): the "dual" pass 2 inherits the cold
/// barrier options (`force_barrier_crossover` survives the algorithm
/// change) and was another full barrier + crossover of the same clone.
[[nodiscard]] constexpr bool elastic_first_pass_is_barrier_crossover(
    const SolverOptions& opts) noexcept
{
  if (opts.advanced_basis) {
    return false;
  }
  return opts.force_barrier_crossover
      || (opts.algorithm == LPAlgo::barrier
          && opts.crossover != CrossoverMode::none);
}

/// The pass-2 algorithm the elastic clone actually runs after a pass 1
/// under @p opts: @p second_pass, or nullopt (single solve) when pass 1
/// is barrier + crossover (`elastic_first_pass_is_barrier_crossover`).
[[nodiscard]] constexpr std::optional<LPAlgo> effective_elastic_second_pass(
    std::optional<LPAlgo> second_pass, const SolverOptions& opts) noexcept
{
  if (elastic_first_pass_is_barrier_crossover(opts)) {
    return std::nullopt;
  }
  return second_pass;
}

/// Outcome of `fcut_box_clip`.
struct FcutBoxClip
{
  int n_clipped {0};  ///< rows limited to their box maximum (per row)
  /// Σ (r − M) over the clipped rows, in cut units.
  double residual {0.0};
  /// The same in physical state units: Σ (r − M) / ‖σ‖₁ (exact for a
  /// single-state row).
  double residual_phys {0.0};
  /// The same in MWh: Σ (r − M)·Σ|σ_i| f_i / ‖σ‖₁² with f_i the link's
  /// energy factor (`elastic_cost / elastic_cost_ref`, 1 when unpriced).
  double residual_energy {0.0};
  int n_shifted {0};  ///< rows shifted by the joint box LP
  double joint_shift {0.0};  ///< Σ v_k of the joint box LP (cut units)
  bool joint_failed {false};  ///< the installed rows alone are infeasible
};

/// Box limit of new feasibility-cut rows before they are installed on
/// the previous phase (`sddp_options.fcut_box_check = clip`,
///). The box is the previous phase's physical state box
/// `[source_low, source_upp]` of @p links (the dependent column bounds
/// of the elastic clone, same physical scaling as the cut rows); a
/// column with no link is free.
///
/// 1. Per row: a `≥` side above the coordinate-wise box maximum M of
///    `σᵀx` becomes M — the strongest version satisfiable inside the box
///    (every state with σ_i ≠ 0 at its favourable bound); mirror for a
///    `≤` side.  For a single-state row (state_repair) this is
///    `r_i ← min(r_i, emax_i)`.  The part beyond the box is the physical
///    shortfall, accumulated in the residuals.
/// 2. Jointly, when @p rows plus @p installed hold two rows or more: the
///    box LP  min Σ w_k v_k  s.t. x ∈ box, σ_kᵀx + v_k ≥ r_k (new rows),
///    σ_jᵀx ≥ r_j (installed rows, kept hard), v ≥ 0, w_k = 1/‖σ_k‖₁;
///    each new bound becomes r_k − v_k*, so the set is the closest
///    box-feasible one and no row is dropped.
///
/// @p rows are modified in place.  @p tol is the relative round-off
/// tolerance of the comparisons.
[[nodiscard]] FcutBoxClip fcut_box_clip(std::span<SparseRow> rows,
                                        std::span<const SparseRow> installed,
                                        std::span<const StateVarLink> links,
                                        const SolverOptions& opts,
                                        double tol = 1e-9);

/// True when two trial-state vectors agree element-wise within
/// `fcut_no_progress_tol · max(1, |a|)` (same size required).
[[nodiscard]] bool same_trial_state(std::span<const double> a,
                                    std::span<const double> b) noexcept;

/// Incoming state of a tolerance snap (`forward_snap_tol`): the state
/// the elastic repair needed, one physical value per link, and the
/// largest relative move `|required − trial| / max(1, box width)`.
struct SnapState
{
  std::vector<double> values {};
  double max_move {0.0};
};

/// The repaired incoming state of a solved elastic clone when every
/// link moves by at most `tol · max(1, source box width)` (relative),
/// clamped to the source box; `std::nullopt` when some link moves more,
/// or the clone did not solve, or no link moved at all (nothing to
/// snap).  `required = trial + (sdn − sup) · col_scale(dependent_col)`,
/// the point the feasibility-cut builders use.
[[nodiscard]] std::optional<SnapState> snap_repaired_state(
    ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    double tol);

/// Size of an elastic repair against the forward tolerance accept
/// (`sddp_options.forward_tolerance_factor` k and
/// `forward_roundoff_factor` c).
///
/// `v_unit` is V in the units of the aggregated feasibility cut the
/// repair would emit (the unit cut: clone objective ÷ κ,
/// `clone_price_scale`), `rhs_abs` the magnitude |Σ σ·v̂ + V| of that
/// cut's right-hand side, and `floor = max(c·eps·rhs_abs, k·feas_eps)`.
/// `within` when 0 ≤ v_unit ≤ floor: the trial is infeasible only by
/// roundoff of the cut itself (c) or by the solver's feasibility
/// tolerance (k), not for want of a reachable state.
struct ElasticToleranceGap
{
  double v_unit {0.0};  ///< V, unit-cut units
  double v_clone {0.0};  ///< Raw clone objective (obj − constant, κ-priced)
  double rhs_abs {0.0};  ///< |Σ σ·v̂ + V|, unit-cut units
  double floor {0.0};  ///< max(c·eps·rhs_abs, k·feas_eps)
  bool within {false};
};

/// The forward tolerance accept floor max(c·eps·rhs_abs, k·feas_eps)
/// and its test v_unit ≤ floor (false when the floor is 0, i.e. both
/// parts off, or v_unit is not finite).
[[nodiscard]] double tolerance_accept_floor(double rhs_abs,
                                            double roundoff_factor,
                                            double tolerance_factor,
                                            double feasible_eps) noexcept;
[[nodiscard]] bool within_tolerance_floor(double v_unit, double floor) noexcept;

/// V of a solved elastic clone in unit-cut units (clone objective minus
/// its constant, ÷ κ) — the V the feasibility-cut builders put in the
/// intercept.
[[nodiscard]] double elastic_unit_gap(const ElasticSolveResult& elastic);

/// Measure a solved elastic clone against the forward tolerance accept
/// floor (see `ElasticToleranceGap`).  Both factors 0, or an unsolved
/// clone, give `within = false`.
[[nodiscard]] ElasticToleranceGap elastic_tolerance_gap(
    ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    double roundoff_factor,
    double tolerance_factor,
    double feasible_eps);

/// A requirement row an accepted repair may relax
/// (`forward_accept_elastic`): an installed feasibility cut of the phase
/// (`σᵀx ≥ r` on its outgoing states, the next phase's requirement).
struct AcceptRowRelax
{
  RowIndex row {unknown_index};
  /// LP objective cost per PHYSICAL cut unit of relaxation: the price of
  /// the cheapest state that could have met it,
  /// min_i accept_cost_i / |σ_i|.
  double price {0.0};
  /// MWh per physical cut unit (energy factor of that state / |σ_i|).
  double mwh_per_unit {0.0};
  std::string name {};  ///< For the log
};

/// How much of one requirement row an accepted repair relaxed.
struct AcceptRowShort
{
  RowIndex row {unknown_index};
  double z_raw {0.0};  ///< Raw LP relaxation of the row's lower bound
  double z_phys {0.0};  ///< The same in physical cut units
  double mwh {0.0};
  double penalty {0.0};  ///< Physical objective units ($)
  std::string name {};
};

/// An accepted elastic repair (`sddp_options.forward_accept_elastic`).
struct ElasticAcceptRepair
{
  /// Repaired incoming state, one physical value per link, inside the
  /// source box: the phase is re-solved at it.
  std::vector<double> values {};
  /// Requirement rows left short (their bounds are relaxed by `z_raw`
  /// for the re-solve only).
  std::vector<AcceptRowShort> shorts {};
  /// Σ slack × price of the clone, physical objective units ($, with
  /// probability and discount folded like every objective term); the
  /// state-move part and the requirement-shortfall part.
  double penalty {0.0};
  double state_penalty {0.0};
  double short_penalty {0.0};
  /// Σ |Δx| in physical state units and in MWh (× energy factor).
  double moved_phys {0.0};
  double moved_energy {0.0};
  /// Σ shortfall of the requirement rows in MWh.
  double short_energy {0.0};
  /// Links whose state moved.
  int n_moved {0};
  /// Clone optimum, physical objective units: the priced repair alone
  /// (the clone carries no operating or future cost).
  double clone_value {0.0};
};

/// Cheapest repair of an infeasible phase (`forward_accept_elastic`).
/// The clone minimises the priced repair ALONE: its operating and future
/// cost are zeroed, because with them a state worth more than its slack
/// price is moved far beyond the shortfall; the caller re-solves the
/// phase at its own cost at the repaired state.  The incoming states
/// of @p links stay in their source box (as in every elastic clone),
/// relaxed with slacks priced at `link.accept_cost` (demand_fail_cost ×
/// energy factor × cost factor / scale_objective per physical unit;
/// `penalty` × col scale for a link with accept_cost 0); the requirement
/// rows @p rows (the installed fcuts of the phase, which may demand more
/// than the box holds) get a `+z` slack priced at `AcceptRowRelax::price` — the
/// shortfall no in-box state can cover lands on the requirement, never
/// on a state outside its box.  The clone of @p li is solved
/// (`elastic_value_solve` slacks, warm @p second_pass when set).
/// nullopt when no link is relaxable, the clone is not optimal, or
/// nothing moved.
[[nodiscard]] std::optional<ElasticAcceptRepair> elastic_accept_repair(
    const LinearInterface& li,
    std::span<const StateVarLink> links,
    double penalty,
    const SolverOptions& opts,
    std::optional<LPAlgo> second_pass = {},
    std::span<const AcceptRowRelax> rows = {});

/// Move the bounds of forward feasibility cuts inward by a tolerance-
/// sized margin (`sddp_options.fcut_inward_margin`).  The solver
/// satisfies a cut on p-1 only to its feasibility tolerance ε, in the
/// row's LP units: a physical shortfall up to ε·max(scale_objective,
/// max_i |π_i|·col_scale_i), and the state columns' own bound tolerance
/// adds up to ε·max_i |π_i|·col_scale_i.  Each row whose columns are all
/// state-link sources gets `lowb += m` / `uppb -= m` with
/// `m = margin_factor · ε · max(1, scale_objective, max_i |π_i| cs_i)`,
/// never past the row's maximum (minimum) over the source box, so the
/// cut stays satisfiable.  The tightened cut removes only states within
/// m of the original boundary.  @p li is the LP of p-1 (column scales).
/// Returns the number of rows moved.
int apply_fcut_inward_margin(std::span<SparseRow> rows,
                             std::span<const StateVarLink> links,
                             const LinearInterface& li,
                             double margin_factor,
                             double feas_eps) noexcept;

/// Outcome of `deepen_feasibility_cut`.
enum class DeepenStatus : std::uint8_t
{
  deepened,  ///< right-hand side raised to the supporting value
  unchanged,  ///< the elastic right-hand side was already supporting
  skipped,  ///< not an aggregated `>=` row over state sources
  failed,  ///< the support LP did not solve to optimality
};

/// Raise the right-hand side of an aggregated feasibility cut
/// `Σ a_i x_i >= r` (columns: the state links' source columns) to the
/// deepest valid value `r* = min Σ a_i x_i` over the infeasible phase's
/// feasible region with every incoming state free in its source box: a
/// copy of the elastic clone (`elastic.clone`, whose dependent columns
/// carry the source box) with zero slack costs and objective `a` on the
/// dependent columns.  Every incoming state that makes the phase
/// feasible satisfies the deepened row, so it stays valid; it supports
/// the feasible region instead of shaving only the elastic vertex.  A
/// solver-tolerance safety `fcut_no_progress_tol · max(1, Σ|a_i x_i|)` is
/// kept below `r*`; the row is never weakened.
///
/// Validity conditions (Fable cut-oracle review 2026-12-06): the minimum
/// runs with every elastic fixing row freed (so Chinneck-pinned states
/// range over their box too), over the LIVE source box from
/// @p source_li (the LP the cut goes on; nullptr = the box in the link),
/// as a proven-optimal vertex (crossover forced on); a MIP clone is
/// `skipped`, a non-optimal solve `failed` — the row is then unchanged.
[[nodiscard]] DeepenStatus deepen_feasibility_cut(
    const ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    SparseRow& cut,
    const SolverOptions& opts,
    const LinearInterface* source_li = nullptr);

/// Outcome counts of `project_multi_cuts`.
struct MultiCutProjectionStats
{
  int kept {0};  ///< per-state bounds that stay (projected value)
  int dropped {0};  ///< substitutable states: no valid per-state bound
  int failed {0};  ///< projection LP not optimal: cut dropped
};

/// Make the per-state bounds of `build_multi_cuts` valid
/// (`multi_cut_projection`).  A multi_cut row bounds ONE state at the
/// value the elastic repair picked for it, but when several states can
/// supply the same shortfall that bound cuts off states where another
/// state supplies it — an invalid feasibility cut (the 2026-12-06
/// CIPRESES chain: COLBUN's floor shortfall split into per-reservoir
/// bounds on LMAULE / CIPRESES / COLBUN).  For each row on link k this
/// solves, on a copy of the elastic clone (every incoming state free in
/// its source box, slacks free, zero objective), min x_k (row bounds
/// x_k from below) or max x_k (from above): the projection of p's
/// feasible region on x_k, so the bound is necessary for feasibility of
/// p whatever the other states do.  The row is rewritten to that bound
/// when it still cuts off the trial state (by more than
/// `fcut_no_progress_tol` relative to the box), and dropped otherwise —
/// the state is substitutable and only the aggregated cut is valid.
[[nodiscard]] std::vector<SparseRow> project_multi_cuts(
    const ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    std::vector<SparseRow> cuts,
    const SolverOptions& opts,
    MultiCutProjectionStats* stats = nullptr,
    const LinearInterface* source_li = nullptr);

/// Pin the dependent columns of @p links at the physical @p values
/// (a `SnapState::values` vector) and clear @p values (one-shot).
/// Returns false, and leaves the LP untouched, when @p values is empty
/// or its size does not match @p links.
bool apply_snap_state(std::span<const StateVarLink> links,
                      std::vector<double>& values,
                      LinearInterface& target_li);

// ─── PLP-exact feasibility cuts (`elastic_filter_mode = state_repair`) ──────

/// Return status of `build_plp_feasibility_cuts` — mirrors PLP's
/// `AgrElastici` outcome codes.
enum class PlpCutStatus : uint8_t
{
  /// ≥ 1 single-variable rows emitted (PLP: cut installed on t−1,
  /// caller backtracks and re-solves).
  cuts_added = 0,
  /// The elastic clone solved to optimality but EVERY ray/dx was
  /// zeroed by the FactEPS tolerances — the elastic repaired
  /// feasibility without moving any state (PLP `IStat = −1`
  /// "holguras").  PLP tolerates this in the dual (backward) phase
  /// only; the forward pass declares the scene infeasible.
  holguras = 1,
  /// The elastic clone itself was not proven optimal — the
  /// infeasibility is rooted in rows the elastic filter cannot relax.
  /// No cut exists; the caller declares infeasibility.
  fail = 2,
};

/// Result bundle of `build_plp_feasibility_cuts`.
struct PlpFeasibilityCuts
{
  PlpCutStatus status {PlpCutStatus::fail};
  /// One single-variable row per emitted link:
  /// `ray_i · x_src_i ≥ rhsi_i + fact_eps·|rhsi_i|` (physical space,
  /// ready for `LinearInterface::add_rows` on the previous phase LP).
  std::vector<SparseRow> cuts {};
};

/// PLP-exact per-link feasibility-cut builder — reproduces
/// `plp-agrespd.f::AgrElastici` + `osicallsc.cpp::
/// osi_lp_get_feasible_cut` under the default `FOneFeasRay = FALSE`
/// (the only branch PLP production runs exercise).
///
/// From the solved elastic Phase-1 clone (per-physical-unit slack
/// costs — pair with `ElasticCostPolicy::Model::plp_unit_rc_tilt`),
/// per link i with `eps = fact_eps + 2⁻³⁶`:
///
///   ray_i  = −dual(fixing_row_i);            |ray_i| < eps  → 0
///   dx_i   = sdn_i − sup_i  (LP-raw; = PLP's sp − sn);
///            |dx_i| < fact_eps·(|trial_i| + 1e-8) → dx_i = 0 ∧ ray_i = 0
///   nx_i   = v̂_phys_i + dx_i·dep_scale_i    (the minimally repaired
///            initial state — the `dep_clone_phys` convention)
///   rhsi_i = ray_i · nx_i
///
/// Emission: `deps = 1e-3·fact_eps·|Σ rhsi| + 2⁻³⁶`; every link with
/// `|ray_i| > deps` yields ONE single-variable row
/// `ray_i · x_i ≥ rhsi_i + fact_eps·|rhsi_i|`.
///
/// Deliberately ABSENT (PLP guarantees bound-consistency BY
/// CONSTRUCTION — the slack caps equal the previous phase's state
/// box, so `nx_i ∈ [source_low, source_upp]` always):
///   * no clamping of the RHS to the state box,
///   * no top-10 % saturation drop,
///   * no all-upper degenerate-family drop,
///   * no fallback aggregated cut.
///
/// Exception: when the clone optimum depends on a state the clone does
/// not relax (`PinnedLinkTerms::active`; PLP has no such state) a
/// single-variable row holds only at the trial of that state, so the one
/// aggregated cut of `build_elastic_recursive_cut` is returned instead.
///
/// @param elastic   Solved elastic clone + per-link slack info
///                  (non-const: reading duals may trigger
///                  `ensure_duals()`).  `elastic.solved == false`
///                  short-circuits to `PlpCutStatus::fail`.
/// @param links     Outgoing state-variable links (same order as
///                  `elastic.link_infos`).
/// @param context   LP context stamped on each emitted row; when it
///                  carries an `IterationContext` the 4th slot is
///                  made per-sibling-unique (same scheme as
///                  `build_multi_cuts`) so the StoredCut `CutKey`
///                  dedup keeps every sibling.
/// @param fact_eps  PLP FactEPS (`SDDPOptions::fact_eps`, default 1e-8).
[[nodiscard]] auto build_plp_feasibility_cuts(
    ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    const LpContext& context,
    double fact_eps) -> PlpFeasibilityCuts;

// ─── Recursive feasibility cut (`elastic_filter_mode = elastic_recursive`) ───

/// Füllner–Rebennack recursive feasibility cut (SIAM Review 67(3):415–539,
/// 2025, doi:10.1137/23M1575093, §17.1) — ONE aggregated cut per infeasibility
/// event, built from ORDINARY optimal duals of the elastic Phase-1 clone. Never
/// touches a solver infeasibility-ray API (CPLEX / Gurobi infeasibility-ray
/// calls) so the construction is identical across backends (solver-independence
/// directive, 2026-07-11).
///
/// The clone must come from `elastic_filter_solve` with
/// `ElasticCostPolicy::Model::unit` (the review's `eᵀy⁺ + eᵀy⁻`
/// objective) and with every INSTALLED feasibility-cut row passed as
/// `elastic_fcut_rows` (the §17.2 `+ I z` term: `a_rᵀx + z_r ≥ b_r`,
/// z_r ≥ 0, cost = row_scale(r), i.e. 1 per physical unit of
/// violation) — that is what makes the clone ALWAYS solvable
/// when a previously-installed cut is itself the unsatisfiable row.
///
/// **Mapping to the review's eq. (17.3)** `(σᵀT)x ≥ σᵀh_t + ωᵀα^f`:
///   * `h_t` ↔ the trial RHS of the state-fixing rows
///     `dep_i + sup_i − sdn_i = trial_i` (the only x-dependent RHS
///     entries in gtopt's bound-pin formulation; σ_i = −dual_i is the
///     `σᵀT` coefficient on the source column, same sign convention
///     as `build_feasibility_cut_physical`),
///   * `α^f_r` ↔ `b_r`, the installed cut row's lower bound, with
///     dual ω_r = dual(fcut_row_r) ≥ 0 at the min-slack optimum.
///
/// The intercept `σᵀh_t + ωᵀα^f` (plus gtopt's extra column-box dual
/// folds, absent from the review's y ≥ 0 canonical form) equals — by
/// STRONG DUALITY — the clone optimum V(v̂) rebased at the trial:
///
///     Σ_i σ_i·x_i  ≥  Σ_i σ_i·v̂_i + V(v̂),
///
/// which is what this builder emits (with the `fact_eps` relative
/// outward margin `rhs += fact_eps·|rhs|`, like state_repair).
/// V is read as `get_obj_value() − get_obj_constant()`: the LP's
/// objective CONSTANT (solver-native offset — demand-fail baseline,
/// boundary c̄) is NOT part of the feasibility gap.  The clone from
/// `elastic_filter_solve` already has the offset zeroed, so the
/// subtraction is normally a no-op; leaking it (pre-2026-07-11)
/// inflated every intercept by ~1.7e8/phase on the 2-yr case and
/// drove an additive p52→p0 RHS runaway through the z-fold.
/// When the unmargined intercept is satisfiable at the box top
/// (`Σ σ_i·edge_i`, edge = source_upp for σ>0 / source_low for σ<0),
/// the margined RHS is clamped to that box-top LHS so the outward
/// epsilon can never make an exactly-edge cut presolve-infeasible —
/// the aggregated mirror of state_repair's `bound_limit`.  An
/// intercept already above the box top BEFORE the margin is kept
/// verbatim (it is the exact unreachability proof; the master then
/// correctly backtracks another level) and WARN-logged.  The
/// downstream cut intercepts ω_r·b_r are FOLDED through V — the
/// poisoned rows' residual violation Σ ω_r·z*_r is exactly the
/// z-part of the unit-cost objective.  Note this deliberately does
/// NOT add ω_r·b_r on top of the σ·nx form: with unit costs
/// `Σ σ_i·nx_i = σᵀv̂ + V_slack`, so the literal sum would
/// double-count by `Σ ω_r·(a_rᵀx*) ≥ 0` and cut off feasible master
/// states.  Validity: V is convex in the fixing-row RHS and any
/// optimal dual is a subgradient — `V(x) ≥ V(v̂) + σ̃ᵀ(x − v̂)` with
/// `σ̃ = −σ`, and feasibility requires `V(x) ≤ 0` — so the cut is
/// valid even at degenerate vertices.
///
/// States the clone does not relax (`RelaxedVarInfo::pinned`) enter with
/// σ_i = −rc_i / κ, the reduced cost of their fixed column
/// (`pinned_link_terms`): V depends on their trial too.
///
/// σ zero-guard: `|σ| < fact_eps + 2⁻³⁶ → 0`; non-finite duals are
/// zeroed with a WARN.  Coefficients are emitted per-physical-unit
/// (`σ_view / col_scale(dep)`), exact under ruiz/var_scale scaling.
///
/// Status semantics mirror `build_plp_feasibility_cuts`:
///   * `cuts_added` — one aggregated row in `cuts`;
///   * `holguras`   — clone optimal but every σ zeroed (no state
///     sensitivity; no valid state cut exists);
///   * `fail`       — clone not proven optimal (infeasibility rooted
///     in rows the filter cannot relax).
///
/// @param elastic   Solved elastic clone + slack info (non-const:
///                  reading duals may trigger `ensure_duals()`).
/// @param links     Outgoing state-variable links (same order as
///                  `elastic.link_infos`).
/// @param context   LP context stamped on the emitted row.
/// @param fact_eps  Zero-guard + outward-margin tolerance
///                  (`SDDPOptions::fact_eps`, default 1e-8).
[[nodiscard]] auto build_elastic_recursive_cut(
    ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    const LpContext& context,
    double fact_eps) -> PlpFeasibilityCuts;

// ─── Cut averaging ──────────────────────────────────────────────────────────
//
// `average_benders_cut` / `accumulate_benders_cuts` were removed
// 2026-07-08 with the invalid `broadcast_mean` / `accumulate` sharing
// modes — a plain SUM of valid cuts asserts K·F(x) and is never a valid
// underestimator for K > 1 (`docs/formulation/sddp-cut-validity.md` §5).

/// Compute a probability-weighted average cut from a collection of cuts.
///
/// Each cut is weighted by the corresponding element in @p weights.
/// The weights are normalised internally so they need not sum to 1.
/// If all weights are zero the function returns an empty SparseRow.
///
/// @param cuts    Collection of Benders optimality cuts (SparseRow)
/// @param weights Per-cut probability weights (must be same size as cuts)
///
/// @note This RENORMALISES: weights that do not sum to 1 are rescaled to
///       do so, and a single cut is returned verbatim whatever its
///       weight.  An expected cut over a SUBSET of the outcomes (dropped
///       apertures) is then not a valid under-estimator of the full
///       expectation; use `probability_weighted_benders_cut` there.
[[nodiscard]] auto weighted_average_benders_cut(
    const std::vector<SparseRow>& cuts, const std::vector<double>& weights)
    -> SparseRow;

/// Probability-mass-preserving combination  Σₖ wₖ·cutₖ  (rhs and every
/// coefficient, α's included), with NO renormalisation and no single-cut
/// shortcut.  The caller owns the weights: for an expected cut they must
/// be the outcome probabilities over the FULL outcome set, so that α's
/// coefficient comes out as Σₖ wₖ = 1.  Rows of outcomes without a cut
/// (e.g. dropped apertures) can enter as bound rows `α ≥ Lₖ`.
///
/// Returns an empty SparseRow when @p cuts is empty or the sizes differ.
///
/// @param cuts    Benders optimality cuts (α coefficient 1 each)
/// @param weights Per-cut weights (same size as @p cuts)
[[nodiscard]] auto probability_weighted_benders_cut(
    const std::vector<SparseRow>& cuts, const std::vector<double>& weights)
    -> SparseRow;

// ─── BendersCut class ────────────────────────────────────────────────────────

/**
 * @class BendersCut
 * @brief Class-based interface for Benders cut construction with work-pool
 *        support and infeasibility monitoring.
 *
 * Wraps the free functions declared above as member functions and adds:
 * - An optional `AdaptiveWorkPool` used for LP solve/resolve operations.
 *   When a pool is provided, the elastic-filter clone LP solve is submitted
 *   to the pool (rather than run synchronously on the calling thread).
 *   This allows the solver's work pool to track and schedule elastic-filter
 *   solves alongside other LP subproblems.
 * - An infeasible-cut counter: every successful elastic-filter solve
 *   (i.e. every LP infeasibility event handled by the filter) increments
 *   the counter.  The counter can be reset per-iteration and queried for
 *   monitoring-API integration (e.g. logged to the SDDP JSON status file).
 *
 * ## Usage
 *
 * ```cpp
 * // In SDDPMethod::solve():
 * auto pool = make_solver_work_pool();
 * m_benders_cut_.set_pool(pool.get());
 *
 * // In elastic_solve():
 * auto result = m_benders_cut_.elastic_filter_solve(li, links, penalty, opts);
 *
 * // After each iteration:
 * ir.infeasible_cuts_added = m_benders_cut_.infeasible_cut_count();
 * m_benders_cut_.reset_infeasible_cut_count();
 * ```
 */
class BendersCut
{
public:
  /// Construct with an optional work pool for LP solve/resolve operations.
  /// If @p pool is nullptr, LP solves are performed synchronously on the
  /// calling thread (same behaviour as the standalone free functions).
  explicit BendersCut(AdaptiveWorkPool* pool = nullptr) noexcept
      : m_pool_(pool)
  {
  }

  BendersCut(const BendersCut&) = delete;
  BendersCut& operator=(const BendersCut&) = delete;
  BendersCut(BendersCut&&) = delete;
  BendersCut& operator=(BendersCut&&) = delete;
  ~BendersCut() = default;

  /// Update the work pool used for LP solves.
  /// Must be called from a single thread (e.g. before starting the parallel
  /// solve loop).  Not safe to call concurrently with elastic_filter_solve().
  void set_pool(AdaptiveWorkPool* pool) noexcept { m_pool_ = pool; }

  /// Access the current work pool (may be nullptr).
  [[nodiscard]] AdaptiveWorkPool* pool() const noexcept { return m_pool_; }

  /// Number of successful elastic-filter solves since construction (or last
  /// reset).  Each such solve corresponds to an LP infeasibility event; in
  /// the backward pass these become feasibility cuts.
  [[nodiscard]] int infeasible_cut_count() const noexcept
  {
    return m_infeasible_cut_count_.load(std::memory_order_relaxed);
  }

  /// Reset the infeasible-cut counter (typically called at the start of each
  /// SDDP iteration to obtain per-iteration counts).
  void reset_infeasible_cut_count() noexcept
  {
    m_infeasible_cut_count_.store(0, std::memory_order_relaxed);
  }

  /// Clone @p li, apply elastic relaxation on fixed state-variable columns,
  /// and solve the clone.  When a work pool is set, the LP solve is submitted
  /// to the pool (allowing the pool's scheduling and monitoring to observe it);
  /// otherwise the solve is performed synchronously.
  ///
  /// Increments the infeasible-cut counter on each successful solve.
  ///
  /// @param li          The LP to clone (not modified).
  /// @param links       Outgoing state-variable links to relax.
  /// @param penalty     Elastic penalty coefficient on the slacks.
  /// @param opts        Solver options for the clone solve.
  /// @param cost_policy Slack pricing model — see the free function.
  /// @param elastic_fcut_rows Installed feasibility-cut rows to relax
  ///        with a `+z_r` slack in the clone — see the free function.
  /// @return Solved elastic clone and per-link slack info, or nullopt if no
  ///         columns were fixed or the clone solve failed.
  [[nodiscard]] auto elastic_filter_solve(
      const LinearInterface& li,
      std::span<const StateVarLink> links,
      double penalty,
      const SolverOptions& opts,
      const ElasticCostPolicy& cost_policy = {},
      std::span<const RowIndex> elastic_fcut_rows = {})
      -> std::optional<ElasticSolveResult>;

  /// Build a Benders feasibility cut using this object's elastic_filter_solve.
  /// Equivalent to the free function `build_feasibility_cut()` but uses the
  /// work pool (if set) for the internal LP solve.
  ///
  /// @return A feasibility cut and the ElasticSolveResult, or nullopt if the
  ///         elastic solve fails.
  [[nodiscard]] auto build_feasibility_cut(const LinearInterface& li,
                                           ColIndex alpha_col,
                                           std::span<const StateVarLink> links,
                                           double penalty,
                                           const SolverOptions& opts,
                                           double scale_alpha = 1.0,
                                           double scale_objective = 1.0)
      -> std::optional<FeasibilityCutResult>;

private:
  AdaptiveWorkPool* m_pool_ {nullptr};
  std::atomic<int> m_infeasible_cut_count_ {0};
};

}  // namespace gtopt
