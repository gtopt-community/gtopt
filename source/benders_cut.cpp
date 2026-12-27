/**
 * @file      benders_cut.cpp
 * @brief     Modular Benders cut construction and handling – implementation
 * @date      2026-03-11
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the cut-creation building blocks declared in benders_cut.hpp.
 * The free functions moved here were originally part of sddp_solver.cpp.
 * The BendersCut class implementation is also here.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>

#include <gtopt/benders_cut.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/work_pool.hpp>

namespace gtopt
{

void BoxEdgeStats::tally(double clamped, const StateVarLink& link)
{
  // Decile band width — anything within 10 % of either edge of the
  // source box ``[source_low, source_upp]`` counts as "at the edge".
  // The fallback ``std::max(1.0, …)`` keeps the band well-defined
  // even when the source bounds collapse to a single point (zero
  // box_width) — typical in test fixtures that haven't populated
  // physical bounds.
  const double box_width = std::max(1.0, link.source_upp - link.source_low);
  const double tol = 0.10 * box_width;
  if (clamped >= link.source_upp - tol) {
    ++upper;
    if (!link.name.empty()) {
      if (!upper_names.empty()) {
        upper_names += ", ";
      }
      upper_names += link.name;
    }
  } else if (clamped <= link.source_low + tol) {
    ++lower;
  } else {
    ++inside;
  }
}

// ─── Optimality cut ─────────────────────────────────────────────────────────

void propagate_trial_values(std::span<StateVarLink> links,
                            std::span<const double> source_solution,
                            LinearInterface& target_li) noexcept
{
  // Collapse the per-link `set_col_low_raw + set_col_upp_raw` pair into a
  // single bulk dispatch.  Same N → 1 backend-round-trip motivation as
  // `apply_post_load_replay` — matters on cases with many forward-pass
  // dep_col pins (production the large hydrothermal case, RALCO/sini chains).
  // The bulk path applies the same validation, replay-buffer capture, and
  // cached-optimal invalidation as the per-element setters.
  const auto n = links.size();
  std::vector<ColIndex> idx;
  std::vector<char> lu;
  std::vector<double> values;
  idx.reserve(n);
  lu.reserve(n);
  values.reserve(n);
  for (auto& link : links) {
    link.trial_value = source_solution[link.source_col];
    idx.push_back(link.dependent_col);
    lu.push_back('B');  // pin both lower and upper to the trial value
    values.push_back(link.trial_value);
  }
  target_li.set_col_bounds_raw(idx, lu, values);
}

void propagate_trial_values(std::span<StateVarLink> links,
                            LinearInterface& target_li) noexcept
{
  // Cross-phase propagation must go through **physical space** because
  // the source phase's `var_scale` and the target phase's
  // `col_scale(dependent_col)` are not guaranteed to match.  Writing
  // `state_var->col_sol()` (which is `phys / var_scale_source`)
  // straight to `set_col_low_raw(dep)` silently pins the dependent
  // column at `phys / var_scale_source × col_scale_dep` — off by a
  // factor of `col_scale_dep / var_scale_source` whenever those two
  // scales disagree.  Diagnosed on the large hydrothermal case: RALCO
  // phase-2 sini ended up at 73.82 LP (= 233 phys / 3.162²) when the
  // correct raw bound was 73.82 LP = 233 phys / 3.162.
  //
  // The fix: read the physical trial value via `col_sol_physical()`
  // and pin the dependent bound via the physical setter, which
  // internally divides by the dependent column's own `col_scale`.
  //
  // Routed through the bulk `set_col_bounds` so the N per-link
  // (set_col_low + set_col_upp) pairs collapse to a single bulk
  // dispatch — same motivation as the raw overload above.  The phys
  // bulk path also passes ±DblMax / ±solver-infinity through
  // unchanged, which the singular `set_col_low/upp(phys)` could not.
  const auto n = links.size();
  std::vector<ColIndex> idx;
  std::vector<char> lu;
  std::vector<double> phys_values;
  idx.reserve(n);
  lu.reserve(n);
  phys_values.reserve(n);
  for (auto& link : links) {
    const double v_phys =
        (link.state_var != nullptr) ? link.state_var->col_sol_physical() : 0.0;
    idx.push_back(link.dependent_col);
    lu.push_back('B');
    phys_values.push_back(v_phys);
    // Keep `trial_value` in dependent-column raw LP units so
    // downstream cut-builders (which compare against the bound
    // snapshot in `StateVarLink::source_{low,upp}` also captured in
    // raw) see a self-consistent value.  Hoist the descale once —
    // `set_col_bounds(phys)` below also divides by `col_scale` but
    // does it internally on the cached vector, so a second division
    // here is unavoidable yet computed only once per link.
    link.trial_value = v_phys / target_li.get_col_scale(link.dependent_col);
  }
  target_li.set_col_bounds(idx, lu, phys_values);
}

auto build_benders_cut_physical(ColIndex alpha_col,
                                std::span<const StateVarLink> links,
                                std::span<const double> reduced_costs_physical,
                                std::span<const double> trial_values_physical,
                                double objective_value_physical,
                                double cut_coeff_eps) -> SparseRow
{
  // Physical-space Benders optimality cut:
  //   α_phys ≥ z_t_phys + Σ_i rc_phys_i · (x_{t-1,i}_phys − v̂_i_phys)
  //
  // α coefficient is 1.0; `LinearInterface::add_row` on an
  // equilibrated LP folds `col_scales[alpha]` automatically.  No
  // `scale_alpha` or `inv_scale_obj` arithmetic here — every input is
  // already in $ / physical-units, matching what `target_li.get_col_cost()`
  // and `target_li.get_obj_value()` return at the call site.
  auto row = SparseRow {
      .lowb = objective_value_physical,
      .uppb = LinearProblem::DblMax,
      .pivot_col = alpha_col,  // ← α-pivot equilibration in add_row step 3
  };
  row[alpha_col] = 1.0;

  for (const auto& [i, link] : gtopt::compat::enumerate(links)) {
    const auto rc_phys = reduced_costs_physical[link.dependent_col];
    if (std::abs(rc_phys) < cut_coeff_eps) {
      continue;
    }
    const auto v_hat_phys = trial_values_physical[static_cast<std::size_t>(i)];
    row[link.source_col] = -rc_phys;
    row.lowb -= rc_phys * v_hat_phys;
  }

  // `pivot_col = alpha_col` tells `add_row`'s step-3 equilibration to
  // normalize by α's coefficient instead of row-max.  Keeps α at 1.0
  // in LP-space and pushes the dynamic range into the state-link
  // coefficients (which don't drive κ when α is the basic pivot).
  return row;
}

auto build_benders_cut_physical(ColIndex alpha_col,
                                std::span<const StateVarLink> links,
                                double objective_value_physical,
                                double scale_objective,
                                double cut_coeff_eps) -> SparseRow
{
  // Physical-space Benders optimality cut, reading rc and trial from
  // each link's back-pointer StateVariable.  The forward pass mirrors
  // the target LP's solution onto every StateVariable via
  // `capture_state_variable_values`, so the live values are fresh at
  // backward-pass time without needing per-LP snapshots.
  auto row = SparseRow {
      .lowb = objective_value_physical,
      .uppb = LinearProblem::DblMax,
      .pivot_col = alpha_col,  // ← α-pivot equilibration in add_row step 3
  };
  row[alpha_col] = 1.0;

  // Hoist the trace-level check outside the link loop.  At the large
  // hydrothermal case scale this loop iterates ~50 times per cut × ~8 apertures
  // × ~50 phases × 16 scenes per backward pass — emitting a TRACE line per link
  // materialises ~320K `std::format` argument lists per iteration even when
  // trace is OFF (the common case).  spdlog's runtime gate happens AFTER
  // argument formatting, so guard explicitly.
  const bool trace_on = spdlog::should_log(spdlog::level::trace);
  double max_abs_coeff = 0.0;
  for (const auto& link : links) {
    if (link.state_var == nullptr) {
      continue;
    }
    const auto rc_phys = link.state_var->reduced_cost_physical(scale_objective);
    if (std::abs(rc_phys) < cut_coeff_eps) {
      continue;
    }
    const auto v_hat_phys = link.state_var->col_sol_physical();
    row[link.source_col] = -rc_phys;
    row.lowb -= rc_phys * v_hat_phys;
    max_abs_coeff = std::max(max_abs_coeff, std::abs(rc_phys));

    if (trace_on) {
      // (DIAG 2026-04-30) Cut-math instrumentation: print just the
      // physical values that actually enter the cut row.  rc_phys came
      // from `state_var->reduced_cost_physical(scale_obj)`; v_hat_phys
      // came from `state_var->col_sol_physical()`.  See the per-cut
      // summary line below for the loop-final aggregate.
      SPDLOG_TRACE(
          "build_benders_cut_physical[ovld1]: src_col={} dep_col={} "
          "rc_phys={:.6e} v_hat_phys={:.6e}",
          static_cast<int>(link.source_col),
          static_cast<int>(link.dependent_col),
          rc_phys,
          v_hat_phys);
    }
  }

  // Single per-cut summary line — emitted even when the per-link
  // detail is silenced (cheap: O(1) format args, fires O(cuts/iter)).
  if (trace_on) {
    SPDLOG_TRACE(
        "build_benders_cut_physical[ovld1]: alpha_col={} obj_phys={:.6e} "
        "→ row.lowb={:.6e} ({} links, max|coeff|={:.6e})",
        static_cast<int>(alpha_col),
        objective_value_physical,
        row.lowb,
        links.size(),
        max_abs_coeff);
  }

  return row;
}

auto build_benders_cut_physical(ColIndex alpha_col,
                                std::span<const StateVarLink> links,
                                const LinearInterface& rc_source,
                                double objective_value_physical,
                                double cut_coeff_eps) -> SparseRow
{
  // Physical-space Benders cut that takes rc from an arbitrary solved
  // LinearInterface (elastic clone / aperture clone) and trial from
  // each link's source StateVariable.  Used by the forward-pass
  // feasibility cut, the aperture per-aperture cut, and the aperture
  // fallback bcut — all paths where the reduced cost comes from a
  // local solve rather than the base forward pass mirror.
  auto row = SparseRow {
      .lowb = objective_value_physical,
      .uppb = LinearProblem::DblMax,
      .pivot_col = alpha_col,  // ← α-pivot equilibration in add_row step 3
  };
  row[alpha_col] = 1.0;

  // Hoist trace gate outside the per-link loop — see ovld1 for the
  // ~320K-line/iter rationale at the large hydrothermal case scale.
  const bool trace_on = spdlog::should_log(spdlog::level::trace);
  double max_abs_coeff = 0.0;
  const auto rc_view = rc_source.get_col_cost();
  for (const auto& link : links) {
    const auto rc_phys = rc_view[link.dependent_col];
    // Guard against a non-finite reduced cost (same rationale as the dual
    // guard in build_feasibility_cut_physical: `std::abs(NaN) < eps` is false,
    // so a NaN would otherwise flow into `row.lowb` and yield a poisoned cut).
    if (!std::isfinite(rc_phys) || std::abs(rc_phys) < cut_coeff_eps) {
      continue;
    }
    const auto v_hat_phys =
        (link.state_var != nullptr) ? link.state_var->col_sol_physical() : 0.0;
    row[link.source_col] = -rc_phys;
    row.lowb -= rc_phys * v_hat_phys;
    max_abs_coeff = std::max(max_abs_coeff, std::abs(rc_phys));

    if (trace_on) {
      // (DIAG 2026-04-30) rc_phys: from `rc_source.get_col_cost()[dep_col]`
      // (ScaledView, physical $/unit); v_hat_phys: state_var cache.
      SPDLOG_TRACE(
          "build_benders_cut_physical[ovld2]: src_col={} dep_col={} "
          "rc_phys={:.6e} v_hat_phys={:.6e}",
          static_cast<int>(link.source_col),
          static_cast<int>(link.dependent_col),
          rc_phys,
          v_hat_phys);
    }
  }

  if (trace_on) {
    SPDLOG_TRACE(
        "build_benders_cut_physical[ovld2]: alpha_col={} obj_phys={:.6e} "
        "→ row.lowb={:.6e} ({} links, max|coeff|={:.6e})",
        static_cast<int>(alpha_col),
        objective_value_physical,
        row.lowb,
        links.size(),
        max_abs_coeff);
  }

  return row;
}

namespace
{
/// κ of an elastic clone (`RelaxedVarInfo::price_scale`, shared by
/// every relaxed link): the ratio of its money slack price to the
/// legacy unit price; 1 when no link is relaxed or priced the legacy
/// way.
[[nodiscard]] double clone_price_scale(
    std::span<const RelaxedVarInfo> infos) noexcept
{
  for (const auto& info : infos) {
    if (info.relaxed && info.price_scale > 0.0
        && std::isfinite(info.price_scale))
    {
      return info.price_scale;
    }
  }
  return 1.0;
}

/// Floor of the zero test on the reduced cost of a fixed state column
/// (clone price ÷ κ, slack prices of order 1): PLP's absolute 2⁻³⁶.
constexpr double kPinnedCoeffFloor = 0x1p-36;
}  // namespace

auto build_feasibility_cut_physical(std::span<const StateVarLink> links,
                                    std::span<const RelaxedVarInfo> link_infos,
                                    LinearInterface& rc_source,
                                    double cut_coeff_eps,
                                    int niter,
                                    FeasibilityCutLinks link_rule) -> SparseRow
{
  // Classical Benders feasibility cut (PLP convention): no α column,
  // pure state-coupling built from **row duals** of the fixing
  // equations `dep + sup − sdn = v̂` in the elastic clone.  The
  // dual value π_i at the clone's Phase-1 optimum is the elastic-filter
  // dual component for state variable i — matches
  // `plp-agrespd.f::AgrElastici` which reads
  // `lp->getRowPrice()[row]`.  Column reduced costs (the old
  // implementation) are zero for basic state columns and produced
  // an empty `0 ≥ Z` row when the slack absorbed the gap.
  //
  // The RHS term per link is π_i · (v̂_i + slack_i) where
  // slack_i = x[sup_col] - x[sdn_col] is the net slack activation.
  // Matches PLP's `rhs[i] = (b[row] + dx) * ray[i]`.
  //
  // Crossover must be enabled on the elastic solve (see
  // `SDDPMethod::elastic_solve`) so `get_row_price()` returns vertex
  // duals rather than interior-point multipliers.
  auto row = SparseRow {
      .lowb = 0.0,
      .uppb = LinearProblem::DblMax,
  };

  const auto duals = rc_source.get_row_dual();
  const auto sol_raw = rc_source.get_col_sol_raw();

  // Box-edge degeneracy diagnostic.  See `BoxEdgeStats` for the
  // tally semantics: every active link is bucketed into upper / lower
  // / inside relative to its source box ``[source_low, source_upp]``,
  // and a WARN fires when every active link clamps at the upper
  // edge (= the cascade-infeasibility signature).
  BoxEdgeStats box_stats;

  // `views::zip` clamps to the shorter range automatically (same
  // semantics as the previous `std::min(links.size(), link_infos.size())`
  // loop bound), so no explicit `n` is needed.
  for (const auto& [link, info] : std::views::zip(links, link_infos)) {
    if (!info.relaxed || info.fixing_row == RowIndex {unknown_index}) {
      continue;
    }
    // Elastic-dual sign convention: PLP's `osi_lp_get_feasible_cut`
    // stores `ray[i] = -dual[row]`.  Our fixing equation is
    // `dep + sup − sdn = v̂` (gtopt's convention) vs PLP's
    // `dep − sp + sn = v̂`, so PLP's sp = our sdn, sn = our sup.
    // With `pi = -dual`, `dx = sdn − sup` (= PLP's `sp − sn`), the
    // resulting cut `pi·source ≥ pi·(v̂ + dx)` simplifies to
    // `source ≥ dep_clone` when sdn is active (clone chose
    // `dep_clone = v̂ + sdn` to meet downstream feasibility).  That
    // is the classical "master state must be at least the
    // clone-feasible dep value" Benders fcut.
    // ÷ κ: the duals of an absolutely priced clone in the legacy price
    // unit (`RelaxedVarInfo::price_scale`), so the row — and every
    // threshold applied to it — is the legacy one.
    const double pi = -duals[info.fixing_row] / info.price_scale;
    // NaN guard mirrors build_multi_cuts: a degenerate elastic re-solve
    // can return NaN duals under an optimal status, and `abs(NaN) < eps`
    // is false — without this the NaN lands in the fcut row and poisons the
    // LP (a NaN RHS is infeasible for every master value).
    if (!std::isfinite(pi)) {
      SPDLOG_WARN(
          "build_feasibility_cut_physical: non-finite dual pi={} at "
          "fixing row {} — link skipped",
          pi,
          static_cast<int>(info.fixing_row));
      continue;
    }
    if (std::abs(pi) < cut_coeff_eps) {
      continue;
    }

    const double sup_val =
        info.sup_col != ColIndex {unknown_index} ? sol_raw[info.sup_col] : 0.0;
    const double sdn_val =
        info.sdn_col != ColIndex {unknown_index} ? sol_raw[info.sdn_col] : 0.0;
    const double dx = sdn_val - sup_val;

    // Link selection.  `all` keeps every priced link: with
    // π the (sign-flipped) fixing-row dual, −π is a subgradient of the
    // convex Phase-1 value function w at v̂ and Σ πᵢ dxᵢ = w(v̂) by
    // complementary slackness, so  w(x) ≥ w(v̂) − πᵀ(x − v̂)  and every
    // feasible x (w(x) = 0) satisfies the full cut — the classical
    // L-shaped feasibility cut (Van Slyke & Wets 1969; Birge & Louveaux
    // 2011, §5.1).  `plp` (osicallsc.cpp:727-730) also drops the link when
    // the slack activation |dx| is below `(|trial| + 1e-8) × cut_coeff_eps`.
    // That is exact with one reservoir, but with several coupled ones a
    // degenerate repair routes all of Δ through one link while the dual
    // still prices the others; dropping their πⱼ(xⱼ − v̂ⱼ) terms turns
    // the cut into `x₁ ≥ v̂₁ + Δ`, which removes feasible states where a
    // larger xⱼ compensates a smaller x₁.  The aperture feasibility cut
    // (`try_build_aperture_feasibility_cut`) uses the `all` rule.
    if (link_rule == FeasibilityCutLinks::plp
        && (std::abs(link.trial_value) + 1e-8) * cut_coeff_eps > std::abs(dx))
    {
      continue;
    }

    // dx is in slack-col raw LP units (slacks added with col_scale=1);
    // lift to physical via the dep column's *effective* LP-to-physical
    // scale.  We use `rc_source.get_col_scale(dependent_col)` rather
    // than `link.var_scale` because equilibration (ruiz in particular)
    // applies an additional column scale ON TOP of the user's var_scale
    // — using var_scale alone silently miscomputes the cut RHS whenever
    // the LP is ruiz-equilibrated.  Under `row_max` / `none` the col
    // scale equals var_scale, so this is a no-op there.
    // `trial_nudge`: the clone's fixing row sits at the box-edge nudged
    // trial, so its duals and dx belong to v̂ + nudge.
    const double dep_scale_phys = rc_source.get_col_scale(link.dependent_col);
    const double v_hat_phys =
        ((link.state_var != nullptr) ? link.state_var->col_sol_physical() : 0.0)
        + (info.trial_nudge * dep_scale_phys);
    const double dep_clone_phys = v_hat_phys + (dx * dep_scale_phys);
    // NaN primal values from the same degenerate re-solve (see
    // build_multi_cuts): `abs(NaN)` passes the filter above.
    if (!std::isfinite(dep_clone_phys)) {
      SPDLOG_WARN(
          "build_feasibility_cut_physical: non-finite cut point (trial={}, "
          "dx={}) at fixing row {} — link skipped",
          v_hat_phys,
          dx,
          static_cast<int>(info.fixing_row));
      continue;
    }

    // Per-link defensive clamp — same role as the box-edge guard in
    // `build_multi_cuts`.  Without it, an aggregated cut whose RHS
    // depends on a `dep_clone_phys` slightly outside `[source_low,
    // source_upp]` (typical when the elastic relaxation pushed a
    // bound to fix infeasibility) becomes hard-infeasible because no
    // master value of `source_col` can satisfy `pi · source ≥ pi ·
    // (out-of-box value)`.  Clamping per link keeps each contribution
    // within the achievable max LHS of the aggregate.
    const double clamped =
        std::clamp(dep_clone_phys, link.source_low, link.source_upp);

    box_stats.tally(clamped, link);

    // Per-PHYSICAL-unit coefficient.  The fixing row is
    // LP-raw (`dep + sup − sdn = v̂_LP`, see `relax_fixed_state_variable`),
    // so π is ∂w/∂v̂_LP; per physical unit of the state it is
    // π / col_scale(dep).  With one link the factor cancels (the row is
    // homogeneous), but with several reservoirs on different energy
    // scales (auto_scale_reservoirs / variable_scales) the raw π weights
    // each link by its own scale, the aggregated row is no longer a
    // subgradient of w, and it can remove feasible states.  Same
    // convention as `build_elastic_recursive_cut` (σ_view / col_scale).
    const double pi_phys = (dep_scale_phys > 0.0) ? pi / dep_scale_phys : pi;
    row[link.source_col] = pi_phys;
    row.lowb += pi_phys * clamped;
  }

  // States the clone keeps fixed at the trial, under both link rules.
  const auto pinned = pinned_link_terms(rc_source,
                                        links,
                                        link_infos,
                                        clone_price_scale(link_infos),
                                        cut_coeff_eps + kPinnedCoeffFloor);
  if (!pinned.finite) {
    row.cmap.clear();
    row.lowb = 0.0;
    return row;
  }
  for (const auto& term : pinned.terms) {
    row[links[term.link_idx].source_col] += term.sigma;
  }
  row.lowb += pinned.rhs;

  if (box_stats.all_upper_degenerate()) {
    SPDLOG_WARN(
        "build_feasibility_cut_physical: degenerate cut — "
        "all {} contributing links clamp at source_upp; "
        "RHS floors every state at its physical max.  Likely "
        "cascade-infeasibility on next master retry. "
        "Reservoirs: [{}]",
        box_stats.total(),
        box_stats.upper_names);
  } else if (box_stats.total() > 0) {
    SPDLOG_DEBUG(
        "build_feasibility_cut_physical: cut box-edge stats — "
        "upper={} lower={} inside={} (of {} active links)",
        box_stats.upper,
        box_stats.lower,
        box_stats.inside,
        box_stats.total());
  }

  // PLP parity (plp-agrespd.f:722): flat FactEPS-relative outward
  // perturbation on the aggregated RHS.  PLP applies `rhs += FactEPS ·
  // |rhs|` unconditionally (same in multi-cut branch, :791); repeat
  // degenerate activations are caught by the dx filter above instead of
  // an niter-escalating ε.  `niter` is kept for signature stability.
  (void)niter;
  // PLP's FactEPS = 1e-8 (getopts.f:231) applied as `rhs += FactEPS·|rhs|`
  // (plp-agrespd.f:722, 791) is designed for PLP's unit ray magnitudes
  // where the resulting LP residual is ε·|rhs| = O(1e-6) — just within
  // typical solver tolerance.  gtopt's duals can be much larger (pi ≈
  // 210 on RALCO at the large hydrothermal case p11 because dep is coupled
  // through downstream constraints), so the same formula produces residuals ≈
  // ε·pi·|dep| that trip CPLEX's FeasibilityTol=1e-6.
  //
  // Set to 0 here: the per-link clamp below keeps `dep_clone_phys`
  // inside `[source_low, source_upp]`, so the cut sits AT the box edge
  // rather than slightly OUTSIDE it — LP solver tolerance absorbs any
  // residual numerical drift on the basis side.  If cycling on the
  // same cut becomes an issue in practice, re-introduce an ABSOLUTE
  // (not relative) 1e-8 bump scaled by 1/pi.
  constexpr double kFactEps = 0.0;
  row.lowb += kFactEps * std::abs(row.lowb);

  return row;
}

// ─── Strengthened Benders cut ───────────────────────────────────────────────

auto build_strengthened_benders_cut(ColIndex alpha_col,
                                    std::span<const StateVarLink> links,
                                    const LinearInterface& target_li,
                                    double cut_coeff_eps,
                                    const SolverOptions& lp_opts,
                                    const SolverOptions& mip_opts)
    -> std::optional<StrengthenedCutResult>
{
  // Clone route — same parallel-safe manual+replay gate as
  // `elastic_filter_solve` (see the long rationale there): the manual
  // path needs a decompressed snapshot AND an active replay buffer;
  // otherwise the native `clone()` (serialised by the process-global
  // clone mutex) is the correctness-safe fallback.
  //
  // TWO independent clones, one per solve:
  //
  //   * `lp_clone`  — integrality relaxed, state pins kept: the LP
  //     relaxation whose pinned reduced costs are the multipliers λ.
  //   * `mip_clone` — integrality INTACT (a fresh clone, so no
  //     `relax_integers` → `restore_integers` round-trip is needed),
  //     state pins relaxed to the box, objective charged −λ: the
  //     Lagrangian MIP.
  //
  // The two-clone split is deliberate: it avoids the
  // `relax_integers` → `restore_integers` round-trip on a live
  // backend (a problem-type flip plus per-column ctype rewrites whose
  // interaction with resident solve state differs per plugin) — the
  // fresh clone starts the Lagrangian MIP from clean solver state at
  // the cost of one extra clone, negligible next to the MIP solve.
  if (!target_li.has_integer_cols()) {
    // Callers gate on `has_integer_cols()`; defensive no-op (checked
    // BEFORE any clone is built) so a pure-LP cell silently falls back
    // to the legacy cut path without paying a clone.
    return std::nullopt;
  }

  const bool can_use_manual = target_li.has_decompressed_snapshot()
      && target_li.low_memory_mode() != LowMemoryMode::off;
  const auto make_clone = [&] -> LinearInterface
  {
    return can_use_manual
        ? target_li.clone_from_flat(LinearInterface::CloneKind::shallow)
        : target_li.clone(LinearInterface::CloneKind::shallow);
  };

  auto lp_clone = make_clone();

  // ── Step 1: LP relaxation at the pinned trial state v̂ ────────────
  //
  // This is where the sound duals come from: a MIP re-solve has no
  // reduced costs (the CPLEX backend's CPXgetdj error is silently
  // ignored, leaving zeros/stale values — investigation doc §1), so
  // the relaxation must be explicit.
  lp_clone.relax_integers();
  const auto r_lp = lp_clone.resolve(lp_opts);
  if (!r_lp.has_value() || !lp_clone.is_optimal()
      || !lp_clone.has_finite_reduced_costs())
  {
    SPDLOG_WARN(
        "build_strengthened_benders_cut: LP-relaxation solve failed "
        "(status {}) — caller falls back to the legacy cut path",
        lp_clone.get_status());
    return std::nullopt;
  }
  const double z_lp = lp_clone.get_obj_value();
  if (!std::isfinite(z_lp)) {
    SPDLOG_WARN(
        "build_strengthened_benders_cut: non-finite LP-relaxation "
        "objective ({}) — caller falls back to the legacy cut path",
        z_lp);
    return std::nullopt;
  }

  // ── Step 2: the certified Theorem-O1 cut off the relaxed clone ────
  //
  //   α + Σ(−λ_i)·x_i ≥ b_LP,   b_LP = z*_LP − ⟨λ, v̂⟩
  //
  // λ = pinned reduced costs read from the clone (ovld2 semantics);
  // the |λ| < cut_coeff_eps filter drops a link from BOTH the row and
  // the Lagrangian charge below, i.e. dropped links carry λ_i = 0
  // exactly — the strengthened intercept is exact for the emitted
  // slopes (no Theorem-O3 ε on the intercept itself).
  StrengthenedCutResult result;
  result.row = build_benders_cut_physical(
      alpha_col, links, lp_clone, z_lp, cut_coeff_eps);
  result.lp_rhs = result.row.lowb;
  result.mip_rhs = result.row.lowb;

  // The kept multipliers (keep-filter mirrors
  // build_benders_cut_physical[ovld2] exactly).
  struct Charge
  {
    ColIndex dep {};
    double rc_phys {};
  };
  std::vector<Charge> charges;
  charges.reserve(links.size());
  {
    const auto rc_view = lp_clone.get_col_cost();
    for (const auto& link : links) {
      const auto rc_phys = rc_view[link.dependent_col];
      if (!std::isfinite(rc_phys) || std::abs(rc_phys) < cut_coeff_eps) {
        continue;
      }
      charges.push_back(Charge {
          .dep = link.dependent_col,
          .rc_phys = rc_phys,
      });
    }
  }

  // ── Step 3: the Lagrangian MIP (fresh clone, integrality intact) ──
  //
  //   m* = min { c'u − ⟨λ, z⟩ : (u, z) ∈ X_MIP, z ∈ box }
  //      = L(λ) − ⟨λ, v̂⟩
  //
  // Every pinned dependent column is relaxed to its physical source
  // box (the same box `relax_fixed_state_variable` uses — the cut's
  // validity domain), including eps-dropped links (their λ_i = 0, so
  // the pin must not survive either: a surviving pin would make the
  // bound invalid away from v̂).  The kept links get the −λ objective
  // charge in physical units.
  auto mip_clone = make_clone();
  for (const auto& link : links) {
    const auto dep = link.dependent_col;
    const auto lo = mip_clone.get_col_low_raw()[dep];
    const auto hi = mip_clone.get_col_upp_raw()[dep];
    if (std::abs(lo - hi) >= kStatePinDetectEps) {
      continue;  // not pinned (mirror relax_fixed_state_variable)
    }
    // Physical setters descale by the dep column's own col_scale, so
    // cross-phase scale drift is absorbed (see the elastic path).
    mip_clone.set_col_low(dep, link.source_low);
    mip_clone.set_col_upp(dep, link.source_upp);
  }
  const auto scale_obj = mip_clone.scale_objective();
  for (const auto& [dep, rc_phys] : charges) {
    // obj_phys(dep) −= λ: read the current raw coefficient, lift to
    // physical (`raw × scale_obj / col_scale` — the inverse of the
    // flatten composition), subtract, write back via the physical
    // setter (which re-applies `× col_scale / scale_obj`).
    const double cs = mip_clone.get_col_scale(dep);
    const double old_raw = mip_clone.get_obj_coeff()[dep];
    const double old_phys = (cs != 0.0) ? old_raw * scale_obj / cs : 0.0;
    mip_clone.set_obj_coeff(dep, old_phys - rc_phys);
  }

  const auto r_mip = mip_clone.resolve(mip_opts);
  if (r_mip.has_value() && mip_clone.is_optimal()) {
    const double m_star = mip_clone.get_obj_value();
    // `max(b_LP, m*)`: Corollary SB2 guarantees m* ≥ b_LP for exact
    // solves; the guard keeps solver noise / a positive MIP gap on a
    // minimization stopped early from ever loosening the cut below
    // the certified LP baseline.
    if (std::isfinite(m_star) && m_star > result.row.lowb) {
      result.mip_rhs = m_star;
      result.row.lowb = m_star;
      result.tightened = true;
    }
  } else {
    // Aperture-timeout-style silent fallback: the LP-relaxation cut
    // (already in `result.row`) is valid on its own; the MIP was only
    // ever a tightening.
    SPDLOG_DEBUG(
        "build_strengthened_benders_cut: Lagrangian MIP solve failed / "
        "timed out (status {}) — emitting the LP-relaxation cut",
        mip_clone.get_status());
  }

  SPDLOG_DEBUG(
      "build_strengthened_benders_cut: b_LP={:.6e} m*={:.6e} "
      "tightened={} ({} charged link(s))",
      result.lp_rhs,
      result.mip_rhs,
      result.tightened,
      charges.size());

  return result;
}

// ─── Elastic filter ─────────────────────────────────────────────────────────

namespace
{
/// Whether @p link may be relaxed with elastic slacks: false for the
/// states registered without an energy meaning
/// (`StateVariable::elastic_relax`); links without a state (fixtures)
/// relax as before.
[[nodiscard]] bool link_elastic_relax(const StateVarLink& link) noexcept
{
  return link.state_var == nullptr || link.state_var->elastic_relax();
}
}  // namespace

PinnedLinkTerms pinned_link_terms(const LinearInterface& clone,
                                  std::span<const StateVarLink> links,
                                  std::span<const RelaxedVarInfo> link_infos,
                                  double kappa,
                                  double eps)
{
  PinnedLinkTerms out;
  if (std::ranges::none_of(link_infos, &RelaxedVarInfo::pinned)) {
    return out;
  }
  constexpr double kInfThreshold = 0.5 * LinearProblem::DblMax;
  // Physical reduced costs: raw × scale_objective / col_scale.
  const auto rc_phys = clone.get_col_cost();
  const auto n = std::min(links.size(), link_infos.size());
  for (const auto idx : std::views::iota(std::size_t {0}, n)) {
    if (!link_infos[idx].pinned) {
      continue;
    }
    const auto& link = links[idx];
    const double sigma = -rc_phys[link.dependent_col] / kappa;
    if (!std::isfinite(sigma)) {
      SPDLOG_WARN(
          "elastic clone: non-finite reduced cost of the fixed state column "
          "{} - no valid cut from this clone",
          static_cast<int>(link.dependent_col));
      out.finite = false;
      out.terms.clear();
      return out;
    }
    if (sigma == 0.0) {
      continue;
    }
    const double v_hat = link_trial_value(link);
    // Per LP unit of the fixed column, the unit of the fixing-row duals.
    const double sigma_view =
        sigma * std::abs(clone.get_col_scale(link.dependent_col));
    if (std::abs(sigma_view) < eps) {
      if (std::abs(link.source_upp) < kInfThreshold
          && std::abs(link.source_low) < kInfThreshold)
      {
        const double give_up = std::max({sigma * (link.source_upp - v_hat),
                                         sigma * (link.source_low - v_hat),
                                         0.0});
        if (give_up < eps) {
          out.rhs -= give_up;
          continue;
        }
      }
    } else {
      out.active = true;
    }
    out.terms.push_back({
        .link_idx = idx,
        .sigma = sigma,
    });
    out.rhs += sigma * v_hat;
  }
  return out;
}

RelaxedVarInfo relax_fixed_state_variable(
    LinearInterface& li,
    const StateVarLink& link,
    [[maybe_unused]] PhaseIndex phase_index,
    double penalty)
{
  const auto dep = link.dependent_col;
  const auto lo = li.get_col_low_raw()[dep];
  const auto hi = li.get_col_upp_raw()[dep];

  if (std::abs(lo - hi) >= kStatePinDetectEps) {
    return {};
  }
  if (!link_elastic_relax(link)) {
    return RelaxedVarInfo {
        .pinned = true,
    };
  }

  // Relax to the physical source-column bounds captured into
  // `StateVarLink` at SDDPMethod link-collection time.  Using the
  // physical setter `set_col_low` / `set_col_upp` makes this path
  // scale-agnostic: if `col_scale(source)` disagrees with
  // `col_scale(dependent)`, the physical setter divides by the
  // dependent column's own scale, pinning the correct raw LP
  // bound regardless of cross-phase scale drift.
  li.set_col_low(dep, link.source_low);
  li.set_col_upp(dep, link.source_upp);

  // Elastic slack variables (sup / sdn).  The caller
  // (`elastic_filter_solve`) has zeroed every original objective
  // coefficient on the clone, so the relaxed LP's optimum equals
  // `slack_cost × Σ(s⁺ + s⁻)` — a weighted feasibility gap.
  //
  // Slack cost = `penalty × link.var_scale`.  The caller
  // (`SDDPMethod::elastic_solve`) passes
  //   penalty = 100 × target_phase_discount / scale_objective
  // which is the LP-space per-unit cost of a physical-unit
  // violation at the target phase.  We multiply by `link.var_scale`
  // here because the fixing equation
  //   dep + sup − sdn = trial_value
  // has unit coefficients on sup/sdn while `dep` lives in LP
  // units = physical / var_scale.  So a unit of `sup` / `sdn`
  // represents one LP-unit of `dep`, which equals `var_scale`
  // physical units.  Pricing the slack at `penalty × var_scale`
  // keeps a consistent "per physical unit violated" cost across
  // state variables with different scales (e.g. RALCO energy at
  // √10 vs PEHUENCHE at 1.0).
  //
  // Empirical: on plp_2_years iter 0 the var_scale-aware price
  // pushes the forward pass ~6 phases deeper than a flat 1.0 price
  // before `forward_max_attempts=100` exhausts (p19 vs p15).
  //
  // PLP parity: slack obj = 1.0 flat for every relaxed state
  // (osicallsc.cpp:658; plp-agrespd.f:673 passes `objs = 0`).  The money
  // price of every SDDP elastic solve (`elastic_value_price`) lives in
  // `compute_relaxation_specs` (the bulk path); this single-link helper
  // keeps the legacy price.
  // For the D3 slack-bound computation below we use the dep column's
  // *effective* LP-to-physical scale (reused in the ruiz case).  Under
  // `row_max` / `none` this equals `var_scale`; under `ruiz` it
  // additionally carries the ruiz-added factor.
  const double dep_scale_phys_raw = li.get_col_scale(dep);
  const double dep_scale_phys =
      (dep_scale_phys_raw > 0.0 && dep_scale_phys_raw != 1.0)
      ? dep_scale_phys_raw
      : link.var_scale;
  // Slack cost is ``penalty × dep_scale_phys``.  ``penalty`` is the
  // PLP Phase-1 unit cost (1.0 by default — see PLP's
  // ``osicallsc.cpp:658``); the ``× dep_scale_phys`` factor makes the
  // cost-per-PHYSICAL-unit-of-dep-relaxed invariant under col_scale.
  // Without it the elastic clone over-relaxes by a factor of
  // ``col_scale`` whenever ``col_scale > 1`` (1 LP-unit of slack
  // moves dep by 1 LP-raw, which is ``col_scale`` physical units —
  // so a unit slack cost prices each LP unit but each LP unit equals
  // ``col_scale`` physical units, making the per-physical price
  // ``1/col_scale`` of the unit price).  Pricing slacks at
  // ``penalty × col_scale`` restores per-physical invariance — the
  // elastic optimum activates the same physical-unit gap regardless
  // of LP scaling.
  const double slack_cost = penalty * dep_scale_phys;

  // D3 — finite slack upper bounds matching PLP's
  // `osicallsc.cpp::osi_lp_get_feasible_cut` convention.
  //
  // PLP's fixing equation is  `dep − sp + sn = trial`  (osicallsc.cpp
  // :668,681 — sp has element −1.0, sn has element +1.0):
  //     sp lifts dep UP,  sp.upper = colUpp − trial
  //     sn pulls dep DOWN, sn.upper = trial − colLow
  //
  // gtopt's fixing equation is  `dep + sup − sdn = trial`:
  //     sdn lifts dep UP,  sdn.upper = colUpp_LP − trial
  //     sup pulls dep DOWN, sup.upper = trial − colLow_LP
  //
  // Note the NAMING is opposite between PLP (sp=up, sn=down) and
  // gtopt (sdn=up, sup=down).  What matters is the SIGN of the
  // coefficient on each slack in the fixing row.  The common
  // physical meaning is: the upward slack is bounded by how much
  // room there is to the column's upper bound; the downward
  // slack is bounded by how much room there is to the column's
  // lower bound.  `source_{low,upp}` are physical per 0a45e52b,
  // so we convert to LP units via `source / var_scale` before
  // subtracting the LP-space trial_value.
  //
  // Safety fallback: if `source_low == source_upp` (zero-width
  // box — typically when a fixture forgets to populate bounds)
  // OR `var_scale == 0`, the finite-bound math collapses.  In
  // that degenerate case revert to `DblMax`, matching the pre-D3
  // behaviour so unit-test scaffolds that haven't populated
  // bounds still exercise the filter.
  //
  // Use the dep column's *effective* LP-to-physical scale (reused
  // from the slack-cost computation above) when converting the
  // physical `source_{low,upp}` bounds into LP units.  Under
  // `row_max` / `none` this equals `var_scale`; under `ruiz` it
  // additionally carries the ruiz-added factor, without which the
  // slack bounds would be off by the ruiz factor and the elastic
  // clone would become spuriously infeasible.
  const bool have_finite_box =
      (dep_scale_phys > 0.0) && (link.source_upp > link.source_low);
  const double vs = have_finite_box ? dep_scale_phys : 1.0;
  const double src_upp_lp =
      have_finite_box ? link.source_upp / vs : LinearProblem::DblMax;
  const double src_low_lp =
      have_finite_box ? link.source_low / vs : -LinearProblem::DblMax;
  // sdn lifts dep UP (coeff −1 in the fixing row → dep = trial + sdn − sup)
  const double sdn_uppb = have_finite_box
      ? std::max(0.0, src_upp_lp - link.trial_value)
      : LinearProblem::DblMax;
  // sup pulls dep DOWN (coeff +1 in the fixing row)
  const double sup_uppb = have_finite_box
      ? std::max(0.0, link.trial_value - src_low_lp)
      : LinearProblem::DblMax;

  // Symmetric slack cost — PLP convention (``osicallsc.cpp:658``):
  // both ``sup`` and ``sdn`` are priced at the same ``slack_cost``
  // (= 1.0 by default in PLP, ``penalty`` here).  Asymmetric biasing
  // was tested on the large hydrothermal case (``kSdnUpwardBias = 1e-3`` aiming
  // to break the emax-pinning vertex) but did NOT change CPLEX's
  // vertex selection because the chosen optimum is structurally
  // determined by p28's tightness, not a tiebreak.  Reverted to
  // PLP-equivalent symmetric pricing so the elastic clone behaves
  // identically to PLP's ``osi_lp_get_feasible_cut`` modulo
  // gtopt's stricter row writer.
  // Slack columns are LP-space variables with col_scale = 1 (PLP /
  // Chinneck Phase-1 convention).  The fixing row goes through
  // ``add_row_raw`` (below) which skips col_scale composition, so
  // there is no scaling mismatch between dep and the slacks even
  // when ``col_scale(dep) != 1``.  Crucially,
  // ``build_feasibility_cut_physical`` reads ``sol_raw[sup/sdn]``
  // (slack-col LP-raw) and lifts ``dx = sdn − sup`` to physical via
  // ``dx × dep_scale_phys`` — that lift is correct ONLY when slack
  // col_scale = 1 (giving slack-LP-raw values that equal dep-LP-raw
  // values, since the fixing row sums them with unit coefficients).
  // Setting ``slack.scale = dep_scale_phys`` here would double-lift
  // and produce ``col_scale × col_scale``-too-large cut RHSs.
  //
  // Slack uppb / cost are expressed in dep's LP-raw basis:
  // ``sup_uppb`` / ``sdn_uppb`` are computed from
  // ``link.trial_value`` (already in dep-LP-raw units) and
  // ``src_{low,upp}_lp = source_{low,upp} / dep_scale_phys``
  // (also in dep-LP-raw).  ``slack_cost`` follows PLP's flat unit
  // cost regardless of scaling.
  //
  // Per-link ``variable_uid`` uses the dep column index (unique
  // within the clone) so multiple slacks don't trip the duplicate-
  // metadata detector when the link's element uid is shared (or
  // unknown_uid in test fixtures).  ColIndex is implicitly
  // convertible to Index (== Uid's underlying int32_t), so no cast.
  const Uid slack_uid {dep};
  // Disposable adds: the elastic clone is throw-away, so the slack
  // cols / fixing row don't need to enter the shared metadata
  // (`m_labels_.col_labels_meta`).  Their label metadata
  // is captured into a per-clone-local extras vector + dedup map and
  // synthesised on demand by `generate_labels_from_maps` if a bad-LP
  // dump is ever requested — gtopt-formatted output identical to the
  // production path's.  See `LinearInterface::add_col_disposable`.
  //
  // The `variable_name` constants (`sddp_elastic_sup_col_name` /
  // `sddp_elastic_sdn_col_name`) live in `sddp_types.hpp`; centralising
  // them avoids the no-magic-strings rule and lets a future tooling
  // pass grep for the exact label used by `CoinLpIO`.
  const auto sup = li.add_col_disposable(SparseCol {
      .uppb = sup_uppb,
      .cost = slack_cost,
      .class_name = sddp_alpha_class_name,
      .variable_name = sddp_elastic_sup_col_name,
      .variable_uid = slack_uid,
  });

  const auto sdn = li.add_col_disposable(SparseCol {
      .uppb = sdn_uppb,
      .cost = slack_cost,
      .class_name = sddp_alpha_class_name,
      .variable_name = sddp_elastic_sdn_col_name,
      .variable_uid = slack_uid,
  });

  // dep + sup − sdn = trial_value
  //
  // The fixing row is inherently in **LP-raw space**: ``trial_value``
  // is the post-flatten LP-raw value of dep, and the unit coefficients
  // refer directly to dep / sup / sdn LP-raw values (not physical).
  // Inserting via ``add_row`` would route through the post-flatten
  // physical-space transformation (col_scale × element, ÷scale_obj on
  // RHS, then row-max equilibration), producing a row equivalent to
  // ``col_scale × dep + col_scale × sup − col_scale × sdn =
  // trial_value / scale_obj`` — silently inconsistent with the slack
  // uppb computations (in dep-LP-raw units) whenever
  // ``col_scale(dep) != 1`` or ``scale_objective != 1``.  Using
  // ``add_row_raw`` skips those transforms so the LP solver sees the
  // intended unit-coefficient fixing equation verbatim.
  //
  // Fixing row gets labelable metadata so ``write_lp`` can synthesise
  // a name on the elastic clone (post-mortem dumps).  ``variable_uid``
  // matches the slack's ``variable_uid`` (= dep col index) so the row
  // is colocated with its slack pair in label output.
  //
  // NOTE on dual scaling: this row is intentionally LP-raw with unit
  // coefficients on dep / sup / sdn and LP-raw RHS = trial_value.
  // ``get_row_dual()[fixing_row]`` returns ``raw_dual × scale_obj``
  // (since ``row_scale = 1``), which is ``∂obj_phys/∂trial_LP`` — the
  // physical objective marginal w.r.t. an LP-raw change in dep.  To
  // obtain the marginal w.r.t. a PHYSICAL change in dep (needed by
  // ``build_feasibility_cut_physical`` since its ``dep_clone_phys``
  // is in physical units), the consumer divides by
  // ``col_scale(dep)``.  Setting ``row.scale = col_scale(dep)`` here
  // would NOT help — the resulting LP form ``(1/col_scale) × dep + …
  // = trial_LP/col_scale`` produces a solver dual ``col_scale`` times
  // larger, and ``get_row_dual()``'s ``× scale_obj / row_scale``
  // composition cancels exactly back to the same value.  The
  // col_scale division must happen in the cut consumer.
  auto elastic = SparseRow {
      .lowb = link.trial_value,
      .uppb = link.trial_value,
      .class_name = sddp_alpha_class_name,
      .constraint_name = elastic_fix_constraint_name,
      .variable_uid = slack_uid,
  };
  elastic[dep] = 1.0;
  elastic[sup] = 1.0;
  elastic[sdn] = -1.0;

  const auto fixing_row = li.add_row_disposable(elastic);

  SPDLOG_TRACE(
      "SDDP elastic: phase {} col {} relaxed to [{:.2f}, {:.2f}] "
      "(source bounds from phase {})",
      phase_index,
      dep,
      link.source_low,
      link.source_upp,
      link.source_phase_index);

  return RelaxedVarInfo {
      .relaxed = true,
      .sup_col = sup,
      .sdn_col = sdn,
      .fixing_row = fixing_row,
  };
}

namespace
{
// Per-link relaxation spec computed up-front so the cols / rows can be
// inserted in batches via `add_cols_disposable` / `add_rows_disposable`.
struct RelaxationSpec
{
  std::size_t link_idx {};  ///< Position in the original links span.
  ColIndex dep {};  ///< Dependent column (already re-bounded).
  Uid slack_uid {};  ///< Per-link unique id for slack metadata.
  /// Objective cost on the down-pull slack (sup).  Under the legacy
  /// `penalty_scaled` policy both directions carry
  /// `penalty × dep_scale_phys`; the PLP policy prices them
  /// per-direction (`1 − min(tilt, 0)` here).
  double sup_cost {};
  /// Objective cost on the up-lift slack (sdn) — PLP: `1 + max(tilt, 0)`.
  double sdn_cost {};
  double sup_uppb {};  ///< Upper bound on the down-pull slack.
  double sdn_uppb {};  ///< Upper bound on the up-lift slack.
  double trial_value {};  ///< LP-raw RHS for the fixing row.
  /// Inward box-edge nudge already folded into `trial_value`.
  double trial_nudge {};
  /// Absolute uniform price / legacy uniform price of this link (`κ`,
  /// see `RelaxedVarInfo::price_scale`); 0 = priced the legacy way.
  double price_scale {};
};

// Pre-pass: walk every link, run the singular relaxability check
// (`abs(lo - hi) >= kStatePinDetectEps`) plus the bound-pinning + slack-bound
// math from `relax_fixed_state_variable`, and accumulate relaxation specs for
// the relaxable subset.  No col / row mutations happen here — only
// `set_col_low` / `set_col_upp` on the dependent column, which is a backend
// bound write that doesn't touch shared metadata.
//
// Returns the per-link specs in iteration order; non-relaxable links
// are silently skipped (the caller knows their link_idx because the
// spec carries it).
/// Phase-1 slack weight of an energy-priced link: the convex blend
/// `max((1 − α) · base + α · |w|, ε · base)` of the uniform price
/// @p base and the normalised energy weight @p w
/// (`ElasticCostPolicy::energy_alpha`).  |w|: a negative energy factor
/// must never make a slack profitable; the floor ε · base
/// (`k_elastic_cost_floor`) keeps a zero-factor state strictly positive
/// at α = 1.  α = 1 returns exactly |w| and α = 0 exactly base whenever
/// the floor does not bind.
[[nodiscard]] constexpr double elastic_energy_weight(double w,
                                                     double alpha,
                                                     double base) noexcept
{
  return std::max(((1.0 - alpha) * base) + (alpha * std::abs(w)),
                  k_elastic_cost_floor * base);
}

/// −1 when @p trial sits on the lower edge of [@p low, @p upp] (LP
/// units, relative tolerance 1e-9), +1 on the upper edge, 0 inside.
[[nodiscard]] constexpr int trial_at_edge(double trial,
                                          double low,
                                          double upp) noexcept
{
  const double tol = 1e-9 * std::max(1.0, std::abs(trial));
  if (trial - low <= tol) {
    return -1;
  }
  if (upp - trial <= tol) {
    return 1;
  }
  return 0;
}

[[nodiscard]] std::vector<RelaxationSpec> compute_relaxation_specs(
    LinearInterface& li,
    std::span<const StateVarLink> links,
    double penalty,
    const ElasticCostPolicy& cost_policy)
{
  std::vector<RelaxationSpec> specs;
  specs.reserve(links.size());
  // The absolute price of the states without an energy conversion
  // (mean absolute energy price of the link set).
  const double value_fallback = elastic_value_fallback_cost(links);
  // Uniform weight b: the caller's `elastic_base_cost`, else the mean
  // energy factor of the link set (`mean_value_energy_weight`, 1 when no
  // link has one), so the uniform price b · ref is the mean money price.
  const double base = cost_policy.base_cost > 0.0
      ? cost_policy.base_cost
      : mean_value_energy_weight(links);
  // b of the legacy normalised weight (fixtures without value_cost_ref).
  const double legacy_base =
      cost_policy.base_cost > 0.0 ? cost_policy.base_cost : 1.0;

  for (const auto& [i, link] : enumerate(links)) {
    const auto dep = link.dependent_col;
    const auto lo = li.get_col_low_raw()[dep];
    const auto hi = li.get_col_upp_raw()[dep];
    // Non-energy states (`StateVariable::elastic_relax` false) stay
    // fixed at the trial, without a slack; the cuts carry them with the
    // reduced cost of the fixed column (`pinned_link_terms`).
    if (std::abs(lo - hi) >= kStatePinDetectEps || !link_elastic_relax(link)) {
      continue;
    }

    // Mirror `relax_fixed_state_variable`: pin the dependent column
    // to the source-physical box first.  Physical setter is
    // intentional — it descales by `col_scale(dep)` so cross-phase
    // scale drift is absorbed.
    li.set_col_low(dep, link.source_low);
    li.set_col_upp(dep, link.source_upp);

    const double dep_scale_phys_raw = li.get_col_scale(dep);
    const double dep_scale_phys =
        (dep_scale_phys_raw > 0.0 && dep_scale_phys_raw != 1.0)
        ? dep_scale_phys_raw
        : link.var_scale;

    // Per-direction slack costs.  Legacy policy: symmetric
    // `penalty × dep_scale_phys`.  PLP policy: unit costs with the
    // `0.01 × rc_prev` tilt (see `ElasticCostPolicy` docstring for the
    // sign mapping — gtopt sdn ≡ PLP sp raises the state and carries
    // `1 + max(tilt, 0)`; gtopt sup ≡ PLP sn lowers it and carries
    // `1 − min(tilt, 0)`; both are ≥ 1 by construction).
    //
    // ALL policies price per PHYSICAL unit (`× dep_scale_phys`).  One
    // raw slack unit moves `dep` by one LP-raw unit = `col_scale(dep)`
    // physical units, so a flat per-RAW price under-charges scaled
    // state columns by exactly `col_scale`.  PLP's LP is UNSCALED —
    // its flat unit costs ARE per-physical-unit prices — so the
    // `× dep_scale_phys` fold is what preserves PLP parity under
    // gtopt's auto scale_reservoir.  Without it (pre-2026-07-11) the
    // per-element energy scales (×10 on LMAULE/ELTORO/RALCO in the
    // 2-yr case) made scaled reservoirs 10× cheaper to repair: the
    // elastic optimum routed the whole repair through them, the
    // fixing-row duals came out at ±1 per RAW unit (⇒ σ_phys = 0.1
    // vs 1.0 across elements — the col_scale leaking into the cut
    // coefficients), and the Phase-1 objective V summed raw units of
    // mixed physical meaning (hm3/10 + hm3).
    double sup_cost = penalty * dep_scale_phys;
    double price_scale = 0.0;
    // One price definition for every `penalty_scaled` clone — the
    // Phase-1 filters (objective zeroed) and `elastic_value_solve`
    // (objective kept) alike: the absolute VOLL-equivalent energy price
    // `elastic_value_price` (α blend under `elastic_cost_model =
    // energy`, the uniform b · ref under `penalty`).
    //
    // Unit chain (one link):
    //   value_cost, value_cost_ref   [obj$ / physical unit]
    //       = VOLL [$/MWh] × |factor [MWh/unit]| × prob × discount
    //         (NOT ÷ scale_objective)
    //   price = elastic_value_price(...)       [obj$ / physical unit]
    //   SparseCol::cost = price × col_scale(dep)
    //                                          [obj$ / raw slack unit]
    //     (one raw slack unit moves dep by one LP-raw unit =
    //      col_scale(dep) physical units)
    //   raw LP coefficient = cost / scale_objective (add_col_disposable)
    //   get_row_dual()[fixing] = raw dual × scale_objective
    //                                          [obj$ / raw dep unit]
    //   σ_phys = dual / col_scale(dep)        [obj$ / physical unit]
    //     = price at an active slack: invariant to col_scale(dep) and
    //       to scale_objective.
    //   V = get_obj_value() = raw × scale_objective   [obj$]
    // The legacy price (`penalty × col_scale(dep)`, penalty =
    // elastic_penalty × discount, also obj$ per physical unit) differs
    // from the uniform absolute price by κ = b · ref / penalty (energy
    // model: ref / penalty, b cancels); the Phase-1 cut builders divide
    // the duals by κ (`RelaxedVarInfo::price_scale`).
    if (cost_policy.model == ElasticCostPolicy::Model::penalty_scaled) {
      const bool energy = link.elastic_cost_ref > 0.0;
      if (const auto price =
              elastic_value_price(link,
                                  energy ? cost_policy.energy_alpha : 0.0,
                                  base,
                                  value_fallback))
      {
        sup_cost = *price * dep_scale_phys;
        const double legacy_uniform = penalty * (energy ? base : 1.0);
        price_scale = legacy_uniform > 0.0
            ? (base * link.value_cost_ref) / legacy_uniform
            : 0.0;
      } else if (energy) {
        // Test fixtures without an absolute reference: the legacy
        // normalised energy weight.
        sup_cost = penalty
            * elastic_energy_weight(link.elastic_cost / link.elastic_cost_ref,
                                    cost_policy.energy_alpha,
                                    legacy_base)
            * dep_scale_phys;
      }
    }
    double sdn_cost = sup_cost;
    // Guard degenerate fixtures that explicitly zero var_scale — the
    // two unit-based policies must never emit a zero (free) slack.
    const double phys_per_raw = dep_scale_phys > 0.0 ? dep_scale_phys : 1.0;
    // PLP-parity modes on the same money scale (owner decision
    // 2026-12-09: ALL filters).  Their unit price per physical unit
    // becomes the money price m_i = `elastic_value_price` (uniform
    // b · ref under `penalty`, α-blended per state under `energy`), and
    // κ = b · ref / (energy ? b : 1) is the ratio to the legacy unit
    // price (1 per physical unit).  The clone is then a κ-multiple of
    // the legacy clone under `penalty` (installed-cut z slacks priced
    // at κ too, `elastic_filter_solve`), so σ, ω and V all scale by κ;
    // `build_plp_feasibility_cuts` / `build_farkas_recursive_cut` divide
    // them by κ and the rows equal the legacy rows (PLP parity).  Under
    // `energy` the per-state weights change the Phase-1 objective: a
    // different positive weighting, still a valid Farkas certificate.
    const auto unit_money = [&] -> std::optional<double>
    {
      const bool energy = link.elastic_cost_ref > 0.0;
      const auto price = elastic_value_price(
          link, energy ? cost_policy.energy_alpha : 0.0, base, value_fallback);
      if (!price) {
        return std::nullopt;
      }
      price_scale = energy ? link.value_cost_ref : base * link.value_cost_ref;
      // Relative to κ: 1 under `penalty` (uniform price), the energy
      // weight m_i / κ under `energy`.
      return price_scale > 0.0 ? *price / price_scale : 1.0;
    };
    if (cost_policy.model == ElasticCostPolicy::Model::plp_unit_rc_tilt) {
      double tilt = 0.0;
      if (link.state_var != nullptr) {
        const double vs = link.state_var->var_scale();
        tilt = cost_policy.rc_tilt_factor
            * link.state_var->source_reduced_cost()
            * cost_policy.scale_objective / (vs != 0.0 ? vs : 1.0);
      }
      sdn_cost = (1.0 + std::max(tilt, 0.0)) * phys_per_raw;
      sup_cost = (1.0 - std::min(tilt, 0.0)) * phys_per_raw;
      if (const auto w = unit_money()) {
        sdn_cost *= *w * price_scale;
        sup_cost *= *w * price_scale;
      }
    } else if (cost_policy.model == ElasticCostPolicy::Model::unit) {
      // Füllner–Rebennack §17.2 Phase-1 objective eᵀy⁺ + eᵀy⁻: flat
      // unit costs per PHYSICAL unit, no rc tilt, no penalty folding.
      // The physical pricing makes V (the §17.3 intercept) measure
      // physical repair and lands σ_phys = σ_view / col_scale(dep)
      // back at ±1 for every active link regardless of per-element
      // scaling.
      sup_cost = phys_per_raw;
      sdn_cost = phys_per_raw;
      // Energy pricing (`elastic_cost_model = energy`): the flat 1 per
      // physical unit becomes the dimensionless energy weight
      // svc_i·f_i / svc_global (MWh per physical unit at the global
      // price) — still a valid Phase-1 objective wᵀy⁺ + wᵀy⁻ (any
      // positive weights give a valid elastic-filter certificate), now
      // repairing the cheapest ENERGY first instead of the cheapest physical
      // unit.
      if (link.elastic_cost_ref > 0.0) {
        const double w =
            elastic_energy_weight(link.elastic_cost / link.elastic_cost_ref,
                                  cost_policy.energy_alpha,
                                  legacy_base);
        sup_cost = w * phys_per_raw;
        sdn_cost = w * phys_per_raw;
      }
      if (const auto w = unit_money()) {
        sup_cost = *w * price_scale * phys_per_raw;
        sdn_cost = sup_cost;
      }
    }

    const bool have_finite_box =
        (dep_scale_phys > 0.0) && (link.source_upp > link.source_low);
    const double vs = have_finite_box ? dep_scale_phys : 1.0;
    const double src_upp_lp =
        have_finite_box ? link.source_upp / vs : LinearProblem::DblMax;
    const double src_low_lp =
        have_finite_box ? link.source_low / vs : -LinearProblem::DblMax;
    // Box-edge nudge (`ElasticCostPolicy::edge_nudge`): a trial ON an
    // edge of the box gets a degenerate fixing-row dual; move it just
    // inside so the dual is the true sensitivity.
    double trial = link.trial_value;
    if (cost_policy.edge_nudge > 0.0 && have_finite_box) {
      const double width = src_upp_lp - src_low_lp;
      // `edge_nudge_abs` (consumed-nudge retry): one
      // uniform LP-unit nudge for every edge state, capped by the
      // relative one.  A width-relative nudge sinks below the solver's
      // feasibility tolerance on narrow boxes and their degenerate edge
      // duals come back.
      const double rel_delta = cost_policy.edge_nudge * std::max(1.0, width);
      const double delta = cost_policy.edge_nudge_abs > 0.0
          ? std::min(cost_policy.edge_nudge_abs, rel_delta)
          : rel_delta;
      const double tol = 1e-9 * std::max(1.0, std::abs(trial));
      // Gate on the RELATIVE nudge so the retry nudges the same states
      // whose back-slack cost `edge_cost_raw` counted (review G3).
      if (width > 4.0 * rel_delta) {
        if (trial - src_low_lp <= tol) {
          trial = src_low_lp + delta;
        } else if (src_upp_lp - trial <= tol) {
          trial = src_upp_lp - delta;
        }
      }
    }
    const bool capped = have_finite_box && !cost_policy.uncapped_slacks;
    double sdn_uppb =
        capped ? std::max(0.0, src_upp_lp - trial) : LinearProblem::DblMax;
    double sup_uppb =
        capped ? std::max(0.0, trial - src_low_lp) : LinearProblem::DblMax;
    // Box-edge free bound (`ElasticCostPolicy::edge_free_bound`,
    //): at a lower-edge trial the outward slack is capped
    // at 0, so `dep = trial + sdn ≥ low` already holds and dep's own
    // lower bound is redundant.  Its multiplier μ is what makes the
    // fixing-row dual degenerate (σ = aᵀλ + μ ∈ [aᵀλ, c]; solvers return
    // c).  Freeing the redundant bound leaves the primal set unchanged,
    // forces μ = 0 and σ = aᵀλ: the state enters the cut only when the
    // phase rows really depend on it.  Mirror for an upper-edge trial.
    if (cost_policy.edge_free_bound && have_finite_box
        && trial_at_edge(trial, src_low_lp, src_upp_lp) != 0)
    {
      if (trial_at_edge(trial, src_low_lp, src_upp_lp) < 0) {
        sup_uppb = 0.0;
        li.set_col_low_raw(dep, -LinearProblem::DblMax);
      } else {
        sdn_uppb = 0.0;
        li.set_col_upp_raw(dep, LinearProblem::DblMax);
      }
    }

    specs.push_back(RelaxationSpec {
        .link_idx = static_cast<std::size_t>(i),
        .dep = dep,
        .slack_uid = Uid {dep},
        .sup_cost = sup_cost,
        .sdn_cost = sdn_cost,
        .sup_uppb = sup_uppb,
        .sdn_uppb = sdn_uppb,
        .trial_value = trial,
        .trial_nudge = trial - link.trial_value,
        .price_scale = price_scale,
    });
  }

  return specs;
}

// Bulk equivalent of the per-link `relax_fixed_state_variable` loop:
// pre-compute specs, then issue exactly one `add_cols_disposable`
// (slacks) and one `add_rows_disposable` (fixing rows) call,
// regardless of the number of relaxable links.  On CEN-scale
// (~300 cuts × 8 links) this collapses 4800 backend round-trips per
// elastic solve into 2.
//
// Returns one `RelaxedVarInfo` per input link, in order; non-
// relaxable links get a default-constructed (`relaxed = false`)
// entry so callers can index by link position.
[[nodiscard]] std::vector<RelaxedVarInfo> apply_relaxations_bulk(
    LinearInterface& li,
    std::span<const StateVarLink> links,
    double penalty,
    const ElasticCostPolicy& cost_policy = {})
{
  std::vector<RelaxedVarInfo> infos(links.size());

  const auto specs = compute_relaxation_specs(li, links, penalty, cost_policy);
  if (specs.empty()) {
    return infos;
  }

  // Build slack column specs in stride-2 layout: [sup_0, sdn_0, sup_1,
  // sdn_1, ...].  Bulk insert returns indices in the same order, so
  // `cols_idx[2k]` is `sup` and `cols_idx[2k + 1]` is `sdn` for
  // spec k.
  std::vector<SparseCol> slack_cols;
  slack_cols.reserve(specs.size() * 2);
  for (const auto& s : specs) {
    slack_cols.push_back(SparseCol {
        .uppb = s.sup_uppb,
        .cost = s.sup_cost,
        .class_name = sddp_alpha_class_name,
        .variable_name = "elastic_sup",
        .variable_uid = s.slack_uid,
    });
    slack_cols.push_back(SparseCol {
        .uppb = s.sdn_uppb,
        .cost = s.sdn_cost,
        .class_name = sddp_alpha_class_name,
        .variable_name = "elastic_sdn",
        .variable_uid = s.slack_uid,
    });
  }
  const auto slack_indices = li.add_cols_disposable(slack_cols);

  // Build fixing rows now that slack indices are known.
  std::vector<SparseRow> fixing_rows;
  fixing_rows.reserve(specs.size());
  for (const auto& [k, s] : enumerate(specs)) {
    const auto sup = slack_indices[static_cast<std::size_t>(k) * 2];
    const auto sdn = slack_indices[(static_cast<std::size_t>(k) * 2) + 1];
    auto elastic = SparseRow {
        .lowb = s.trial_value,
        .uppb = s.trial_value,
        .class_name = sddp_alpha_class_name,
        .constraint_name = elastic_fix_constraint_name,
        .variable_uid = s.slack_uid,
    };
    elastic[s.dep] = 1.0;
    elastic[sup] = 1.0;
    elastic[sdn] = -1.0;
    fixing_rows.push_back(std::move(elastic));
  }
  const auto row_indices = li.add_rows_disposable(fixing_rows);

  // One κ per clone (a per-link κ would change the cut's direction):
  // the mean over the absolutely priced links — equal for all of them
  // when they share one probability and discount, as every link of one
  // (scene, phase) does.  1 when none is (legacy fixture pricing).
  double kappa_sum = 0.0;
  int kappa_n = 0;
  for (const auto& s : specs) {
    if (s.price_scale > 0.0 && std::isfinite(s.price_scale)) {
      kappa_sum += s.price_scale;
      ++kappa_n;
    }
  }
  const double kappa =
      kappa_n > 0 ? kappa_sum / static_cast<double>(kappa_n) : 1.0;

  // Fan out into per-link RelaxedVarInfo by the recorded link_idx.
  for (const auto& [k, s] : enumerate(specs)) {
    const auto kk = static_cast<std::size_t>(k);
    infos[s.link_idx] = RelaxedVarInfo {
        .relaxed = true,
        .sup_col = slack_indices[kk * 2],
        .sdn_col = slack_indices[(kk * 2) + 1],
        .fixing_row = row_indices[kk],
        .trial_nudge = s.trial_nudge,
        .price_scale = kappa,
    };
  }
  // States the clone does not relax, still fixed after the relaxation (a
  // dependent column shared with a relaxed link was freed above; its
  // fixing row carries the state).
  const auto low = li.get_col_low_raw();
  const auto upp = li.get_col_upp_raw();
  for (const auto& [link, info] : std::views::zip(links, infos)) {
    const auto dep = link.dependent_col;
    if (!info.relaxed && !link_elastic_relax(link)
        && std::abs(low[dep] - upp[dep]) < kStatePinDetectEps)
    {
      info.pinned = true;
      info.price_scale = kappa;
    }
  }
  return infos;
}

// Elasticize the installed feasibility-cut rows of the clone
// (`elastic_filter_mode = elastic_recursive`): for each row r with
// sense `a_rᵀx ≥ b_r`, add one slack column z_r ≥ 0 (unbounded above,
// unit cost — same physical-cost convention as the sup/sdn pair: the
// cost passes through `add_cols_disposable` which divides by
// `scale_objective`, and `get_row_dual()` multiplies it back) and
// insert the raw coefficient +1 into the existing row via
// `set_coeff_raw` — CLP's `modifyCoefficient` and CPLEX's `CPXchgcoef`
// both INSERT a new nonzero when the element is absent.  This is the
// Füllner–Rebennack §17.2 `+ I z` term: the relaxed clone can always
// satisfy a poisoned cut row by paying z_r, so "relaxed clone
// infeasible" can no longer be caused by an installed cut.
//
// Rows outside the clone's current row range are skipped with a WARN —
// a desynced StoredCut::row would otherwise corrupt an unrelated row.
[[nodiscard]] std::vector<FcutSlackInfo> apply_fcut_relaxations(
    LinearInterface& li, std::span<const RowIndex> rows, double z_factor = 1.0)
{
  std::vector<FcutSlackInfo> infos;
  if (rows.empty()) {
    return infos;
  }

  const auto numrows = li.numrows_as_index();
  std::vector<RowIndex> valid_rows;
  valid_rows.reserve(rows.size());
  std::vector<SparseCol> z_cols;
  z_cols.reserve(rows.size());
  for (const auto& row : rows) {
    if (row == RowIndex {unknown_index} || row >= numrows) {
      SPDLOG_WARN(
          "apply_fcut_relaxations: fcut row {} outside clone row range "
          "[0, {}) — skipped (stale cut-store row index?)",
          static_cast<int>(row),
          static_cast<int>(numrows));
      continue;
    }
    valid_rows.push_back(row);
    // z is priced per PHYSICAL unit of cut violation: the installed
    // cut row was composed by `add_row` (col_scale × row-max ×
    // scale_objective), so one raw z unit relaxes the PHYSICAL cut
    // LHS by `row_scale` (the stored composite).  Pricing z at
    // `row_scale` keeps the ω·z* part of the clone objective — the
    // §17.3 fold the elastic_recursive intercept reads through V — in the same
    // physical units as the state-slack costs (which are priced at
    // `col_scale(dep)` per raw unit).  Unit-scale rows (row_scale = 1,
    // every fixture) are unchanged.
    z_cols.push_back(SparseCol {
        .cost = li.get_row_scale(row) * z_factor,
        .class_name = sddp_alpha_class_name,
        .variable_name = sddp_elastic_zfc_col_name,
        .variable_uid = Uid {row},
    });
  }
  if (valid_rows.empty()) {
    return infos;
  }

  const auto z_indices = li.add_cols_disposable(z_cols);
  infos.reserve(valid_rows.size());
  for (const auto& [k, row] : enumerate(valid_rows)) {
    const auto z_col = z_indices[static_cast<std::size_t>(k)];
    li.set_coeff_raw(row, z_col, 1.0);
    infos.push_back(FcutSlackInfo {
        .row = row,
        .z_col = z_col,
    });
  }
  return infos;
}

/// Indices of the state links the elastic filter relaxed AND gave a
/// fixing row — the only links that can carry a feasibility-cut
/// coefficient.  `link_infos` and `links` are parallel arrays; pairs past
/// the shorter of the two are ignored.
[[nodiscard]] auto relaxed_fixing_link_indices(
    std::span<const RelaxedVarInfo> link_infos, std::size_t num_links)
{
  return std::views::iota(std::size_t {0},
                          std::min(link_infos.size(), num_links))
      | std::views::filter(
             [link_infos](std::size_t idx)
             {
               const auto& info = link_infos[idx];
               return info.relaxed
                   && info.fixing_row != RowIndex {unknown_index};
             });
}

/// `-dual(fixing_row)` of a relaxed link — the elastic-filter σ component
/// of its feasibility cut — or nullopt when the solver reported a
/// non-finite dual.  A degenerate re-solve can report optimal with NaN
/// duals, and `abs(NaN) < eps` is false, so magnitude filters alone do not
/// keep a NaN out of the emitted row.  The non-finite case is logged as
/// "<caller>: non-finite dual ... — <action>".
[[nodiscard]] std::optional<double> negated_fixing_row_dual(
    const auto& duals,
    const RelaxedVarInfo& info,
    std::string_view caller,
    std::string_view action)
{
  const double value = -duals[info.fixing_row];
  if (std::isfinite(value)) {
    return value;
  }
  SPDLOG_WARN("{}: non-finite dual {} at fixing row {} — {}",
              caller,
              value,
              static_cast<int>(info.fixing_row),
              action);
  return std::nullopt;
}
}  // namespace

namespace
{
/// Clone route of the elastic paths (see `elastic_filter_solve`).
[[nodiscard]] LinearInterface bc_elastic_clone(const LinearInterface& li)
{
  const bool can_use_manual = li.has_decompressed_snapshot()
      && li.low_memory_mode() != LowMemoryMode::off;
  return can_use_manual
      ? li.clone_from_flat(LinearInterface::CloneKind::shallow)
      : li.clone(LinearInterface::CloneKind::shallow);
}

/// Box-edge nudge consumed (`ElasticCostPolicy::edge_nudge`): the nudge
/// hands each edge state δ of free water (its fixing row sits δ inside
/// the box, the slack back to the edge costs).  When the whole repair V
/// of the solved clone costs no more than that water, the clone repaired
/// the phase AT THE NUDGED POINT, not at the trial: V(v̂+δ) is ~0 or is
/// the price of undoing the nudge, the σ are ~0 or point back to the
/// edge, and the cut — evaluated at v̂+δ — does not cut off v̂
/// (elastic_recursive HOLGURAS, "backtrack made no progress").  Such an
/// infeasibility is of the order of the nudge (the 2026-12-07 XM
/// 20-scene case: a deficit of a few 1e-6 after a backtrack met the
/// previous cut at equality); the caller re-solves with a smaller nudge
/// (`retry_consumed_nudge`).
struct EdgeNudgeWater
{
  double v_raw {0.0};  ///< Σ cost × value of the solved clone (V, raw).
  double nudge_raw {0.0};  ///< Σ back-slack cost × |nudge| (free water).
  double edge_cost_raw {0.0};  ///< Σ back-slack cost of the nudged links.

  [[nodiscard]] constexpr bool consumed() const noexcept
  {
    return nudge_raw > 0.0 && v_raw <= nudge_raw;
  }
};

/// Phase-1 repair of a solved clone in raw objective units, Σ c_j x_j
/// (the clone's objective constant is zeroed by the elastic paths).
[[nodiscard]] double elastic_repair_raw(const LinearInterface& clone)
{
  const auto obj = clone.get_obj_coeff();
  const auto sol = clone.get_col_sol_raw();
  double v_raw = 0.0;
  for (const auto& [c, x] : std::views::zip(obj, sol)) {
    v_raw += c * x;
  }
  return v_raw;
}

[[nodiscard]] EdgeNudgeWater edge_nudge_water(
    const LinearInterface& clone, std::span<const RelaxedVarInfo> infos)
{
  const auto obj = clone.get_obj_coeff();
  EdgeNudgeWater water {.v_raw = elastic_repair_raw(clone)};
  for (const auto& info : infos) {
    if (!info.relaxed || info.trial_nudge == 0.0) {
      continue;
    }
    // The slack back to the edge: sup for a low-edge trial (nudge > 0),
    // sdn for an upper-edge one.
    const auto back = info.trial_nudge > 0.0 ? info.sup_col : info.sdn_col;
    if (back != ColIndex {unknown_index}) {
      water.nudge_raw += obj[back] * std::abs(info.trial_nudge);
      water.edge_cost_raw += obj[back];
    }
  }
  if (water.consumed()) {
    SPDLOG_DEBUG(
        "elastic_filter_solve: repair V={:.3e} within the edge-nudge "
        "water {:.3e} — re-solving with a smaller nudge",
        water.v_raw,
        water.nudge_raw);
  }
  return water;
}

/// Second solve of the elastic clone (`ElasticCostPolicy::second_pass`,
/// `sddp_options.elastic_second_pass`): re-solve the
/// solved clone warm from its pass-1 basis with the pass-2 algorithm and
/// read V / duals from it.  A failed pass 2 falls back to re-running
/// pass 1, so the result is never worse than the legacy single solve.
/// Returns the solved flag of the clone as it is left.
///
/// No pass 2 when pass 1 was a cold barrier + crossover
/// (`elastic_first_pass_is_barrier_crossover`, owner decision
/// 2026-12-20): crossover already ends on a vertex, and pass 2 kept
/// `force_barrier_crossover` from @p opts, so it was another full cold
/// barrier + crossover of the same clone.  One rule for every caller.
[[nodiscard]] bool elastic_second_pass(LinearInterface& cloned,
                                       const SolverOptions& opts,
                                       const ElasticCostPolicy& policy,
                                       ElasticSolveResult& result)
{
  const auto second_pass =
      effective_elastic_second_pass(policy.second_pass, opts);
  if (!second_pass.has_value()) {
    if (policy.second_pass.has_value()) {
      SPDLOG_TRACE(
          "elastic_filter_solve: pass 1 was barrier + crossover; no "
          "second pass ({})",
          enum_name(*policy.second_pass));
    }
    return true;
  }
  result.v_first_pass = cloned.get_obj_value();
  auto pass2 = opts;
  pass2.algorithm = *second_pass;
  // After barrier WITHOUT crossover (or `automatic`, which may have run
  // barrier), a warm start keeps the interior point and its central
  // (dense) duals: re-solve cold for a simplex vertex (internal #1029).
  if (opts.algorithm == LPAlgo::barrier || opts.algorithm == LPAlgo::automatic)
  {
    pass2.advanced_basis = false;
  }
  const auto t0 = std::chrono::steady_clock::now();
  const auto r2 = cloned.resolve(pass2);
  result.second_pass_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  if (r2.has_value() && cloned.is_optimal() && cloned.has_finite_duals()) {
    return true;
  }
  SPDLOG_WARN(
      "elastic_filter_solve: second pass ({}) did not reach optimal; "
      "re-solving with the pass-1 algorithm",
      enum_name(*second_pass));
  const auto r1 = cloned.resolve(opts);
  return r1.has_value() && cloned.is_optimal() && cloned.has_finite_duals();
}

/// The consumed-nudge retries re-solve fresh clones: run them with the
/// pass-2 algorithm (dual simplex by default), never a cold barrier.
[[nodiscard]] SolverOptions elastic_retry_options(
    const SolverOptions& opts, const ElasticCostPolicy& policy)
{
  auto retry = opts;
  if (policy.second_pass.has_value()) {
    retry.algorithm = *policy.second_pass;
  }
  return retry;
}

/// Re-solve after a consumed box-edge nudge.
///
/// First at the trial itself (no nudge): its optimum V(v̂) is the true
/// repair, but its fixing-row duals are the degenerate EDGE duals —
/// every state parked at emin / emax gets the full slack price although
/// moving it repairs nothing, and the aggregated cut is met by raising
/// any of them (Colombia s3 p43: V = 1.2e-5 hm3 of Bogotá water, 23 of
/// 25 reservoirs at emin, cut Σ_24 x ≥ 2604 hm3 with a relative
/// violation of ~1e-8 at its own trial → forward_no_progress_stop).
///
/// Then, with `edge_nudge_shrink = κ > 0`, inside the box again with
/// ONE uniform LP-unit nudge δ = max(κ·V(v̂) / Σ c_k, floor) on every
/// edge state (c_k its back-slack price): the free water is κ·V(v̂)
/// unless the floor binds.  The floor, `kElasticNudgeTolFactor` × the
/// solver's primal feasibility tolerance (`feasible_eps`, 1e-6 when
/// unset), keeps δ visible to the solver: at δ ≈ tolerance the edge
/// duals come back (p43 offline, HiGHS: δ = 1e-7 prices 16 reservoirs,
/// δ ≥ 3e-7 only the 5 Bogotá ones).  Only coupled states can use the
/// water, so the repair stays positive even when Σ c_k δ exceeds V(v̂)
/// (p43, δ = 1e-5: V = 0.87·V(v̂)).  The inside clone is kept when it
/// still repairs at least half of V(v̂); its duals are the interior
/// sensitivities (0 for a state that repairs nothing), and the cut,
/// built at v̂ + δ, is valid and cuts v̂ off by V(v̂+δ) + σ·δ, which by
/// the Lipschitz bound |V(x) − V(x̃)| ≤ Σ c_k·|x_k − x̃_k| lies in
/// [(1 − 2κ)·V(v̂), V(v̂)] (κ < 0.5 required; the caller clamps it).
/// Otherwise (or κ = 0, legacy) the at-trial clone is returned.
template<typename SolveFn>
[[nodiscard]] auto retry_consumed_nudge(const ElasticCostPolicy& policy,
                                        const EdgeNudgeWater& water,
                                        const SolverOptions& opts,
                                        SolveFn&& solve)
    -> std::optional<ElasticSolveResult>
{
  auto plain = policy;
  plain.edge_nudge = 0.0;
  plain.edge_nudge_shrink = 0.0;
  plain.edge_nudge_abs = 0.0;
  auto at_trial = solve(plain);
  if (policy.edge_nudge_shrink <= 0.0 || !at_trial.has_value()
      || !at_trial->solved || !(water.edge_cost_raw > 0.0))
  {
    return at_trial;
  }
  const double v_trial = elastic_repair_raw(at_trial->clone);
  if (!(v_trial > 0.0)) {
    return at_trial;
  }
  const double floor =
      kElasticNudgeTolFactor * opts.feasible_eps.value_or(1e-6);
  auto shrunk = policy;
  shrunk.edge_nudge_abs =
      std::max(policy.edge_nudge_shrink * v_trial / water.edge_cost_raw, floor);
  // Final attempt: no consumed check, no further retry (no loop).
  shrunk.edge_nudge_shrink = 0.0;
  shrunk.edge_nudge_final = true;
  auto inside = std::forward<SolveFn>(solve)(shrunk);
  if (!inside.has_value() || !inside->solved) {
    return at_trial;
  }
  const double v_inside = elastic_repair_raw(inside->clone);
  const bool nudged = std::ranges::any_of(inside->link_infos,
                                          [](const RelaxedVarInfo& info)
                                          { return info.trial_nudge != 0.0; });
  SPDLOG_DEBUG(
      "elastic_filter_solve: consumed edge nudge re-solved with uniform "
      "nudge {:.3e} (V(trial)={:.3e}, V(inside)={:.3e})",
      shrunk.edge_nudge_abs,
      v_trial,
      v_inside);
  if (!nudged || v_inside < 0.5 * v_trial) {
    return at_trial;
  }
  return inside;
}

}  // namespace

auto elastic_value_solve(const LinearInterface& li,
                         std::span<const StateVarLink> links,
                         double penalty,
                         const SolverOptions& opts,
                         ElasticCostPolicy cost_policy)
    -> std::optional<ElasticSolveResult>
{
  // Same clone + slacks as `elastic_filter_solve`, but the ORIGINAL
  // objective (coefficients and constant) is kept: the optimum is the
  // aperture's cost plus the penalised state violation, a relaxation of
  // the aperture LP (Q_el(x) <= Q(x) wherever Q is finite).
  auto cloned = bc_elastic_clone(li);
  ElasticSolveResult result;
  // Objective kept: every state is priced at the absolute
  // VOLL-equivalent energy price (`elastic_value_price`, the same
  // definition as the Phase-1 clones), in the units of the rest of the
  // objective — never the flat `penalty`.  Only the energy blend
  // (α, base) of @p cost_policy is honoured (the model is always
  // `penalty_scaled`); @p penalty prices only links without a
  // `value_cost_ref` (test fixtures).  The duals are NOT divided by
  // `price_scale`: the value cut is in objective units.
  result.link_infos =
      apply_relaxations_bulk(cloned,
                             links,
                             penalty,
                             ElasticCostPolicy {
                                 .energy_alpha = cost_policy.energy_alpha,
                                 .base_cost = cost_policy.base_cost,
                             });
  if (std::ranges::none_of(result.link_infos,
                           [](const auto& info) { return info.relaxed; }))
  {
    return std::nullopt;
  }
  // The cuts read the duals of this clone: one with unusable duals is not
  // solved.
  const auto r = cloned.resolve(opts);
  result.solved =
      r.has_value() && cloned.is_optimal() && cloned.has_finite_duals();
  // `elastic_second_pass`: warm re-solve for vertex duals (aperture
  // elastic value cuts, accepted forward repairs).
  if (result.solved) {
    result.solved = elastic_second_pass(cloned, opts, cost_policy, result);
  }
  result.clone = std::move(cloned);
  return result;
}

namespace
{

/// Solve an elastic clone with the installed feasibility-cut rows HARD
///: they are part of the phase's feasible set, so only
/// the state links are elastic and V(x̂) measures the state repair.
/// Relaxing them up front let a z slack that is cheaper per unit of
/// violation than the state move (z = row_scale × factor, a cut row
/// whose coefficient on the incoming state is below 1/factor) absorb
/// the repair: V then underestimates, the state duals vanish and the
/// cut can miss its trial (Colombia s3 p35: repair by z only, cut
/// violation 0, forward_no_progress_stop).  Only when that clone is
/// infeasible — an installed cut no state of the box reaches — are the
/// rows relaxed with z (§17.2 `+ I z`, the kill-chain case) and the
/// clone solved again; logged.
[[nodiscard]] bool solve_elastic_clone_fcut_hard_first(
    LinearInterface& cloned,
    std::span<const RowIndex> fcut_rows,
    double z_factor,
    const SolverOptions& opts,
    ElasticSolveResult& result)
{
  const auto t1 = std::chrono::steady_clock::now();
  auto r = cloned.resolve(opts);
  bool solved =
      r.has_value() && cloned.is_optimal() && cloned.has_finite_duals();
  if (!solved && !fcut_rows.empty()) {
    result.fcut_infos = apply_fcut_relaxations(cloned, fcut_rows, z_factor);
    if (!result.fcut_infos.empty()) {
      SPDLOG_INFO(
          "elastic clone infeasible with its {} installed feasibility "
          "cut(s) hard: relaxing them with z (fallback)",
          result.fcut_infos.size());
      r = cloned.resolve(opts);
      solved =
          r.has_value() && cloned.is_optimal() && cloned.has_finite_duals();
    }
  }
  result.first_pass_seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t1)
          .count();
  return solved;
}

}  // namespace

auto elastic_filter_solve(const LinearInterface& li,
                          std::span<const StateVarLink> links,
                          double penalty,
                          const SolverOptions& opts,
                          const ElasticCostPolicy& cost_policy,
                          std::span<const RowIndex> elastic_fcut_rows)
    -> std::optional<ElasticSolveResult>
{
  // Shallow clone: the elastic path adds slacks and a fixing row via
  // the disposable APIs (`add_col_disposable`, `add_row_disposable`),
  // which write only per-clone-local extras and never touch the
  // shared metadata.  Bound mutations and obj-coeff zeroing happen
  // through the backend and don't touch shared state either.  COW
  // detach therefore stays dormant.
  //
  // Clone route — pick the parallel-safe manual+replay path when
  // both pre-conditions are met:
  //
  //   1. `has_snapshot_data()`: an uncompressed FlatLinearProblem
  //      snapshot is available for `load_flat` to rebuild from.
  //
  //   2. `low_memory_mode() != off`: the replay buffer
  //      (m_dynamic_cols_, m_dynamic_rows_, m_active_cuts_,
  //      m_pending_col_bounds_) has been populated by add_col /
  //      add_row / set_col_low_raw / set_col_upp_raw.  Those
  //      auto-record gates are CLOSED in off mode (see
  //      `linear_interface.cpp` line 1456 and the bound setters at
  //      2630/2653 — `m_low_memory_mode_ != LowMemoryMode::off` is
  //      the precondition for recording).  Off mode still saves a
  //      snapshot at build time (`system_lp.cpp:560`) for
  //      fingerprinting / future use, so `has_snapshot_data()` is
  //      true even there — but `m_replay_` is empty, and the
  //      manual+replay clone would silently miss α + cuts +
  //      forward-pass-pinned bounds (verified 2026-05-08 against the
  //      ElasticFilterMode comparison fixture: missing α col,
  //      missing α=0 bootstrap pin, missing reservoir trial-pin).
  //
  // When either gate fails we fall back to the native `clone()`,
  // which is itself serialised by a process-global mutex inside the
  // LinearInterface — correctness-safe even though it serialises N
  // concurrent elastic clones.
  // `has_decompressed_snapshot()` is the right gate (not just
  // `has_snapshot_data()`): under `LowMemoryMode::compress` the
  // snapshot is held compressed between iterations.  After
  // `reconstruct_backend` runs (lazy on first solve), the flat_lp
  // vectors are cleared and only the compressed buffer remains —
  // `clone_from_flat` would throw "source flat LP is not decompressed".
  // Falling back to native `clone()` here is correct: it reads from the
  // live backend, which has the full LP regardless of snapshot
  // compression state.
  auto cloned = bc_elastic_clone(li);

  // Chinneck Phase-1 feasibility LP: zero every original objective
  // coefficient so the relaxed LP becomes a pure feasibility problem.
  // Its optimum equals Σ(s⁺ + s⁻) = minimum total slack activation to
  // restore feasibility — independent of dispatch cost structure.
  // Matches PLP `plp-bc.f`, Chinneck (2008) § 4, Ruszczyński (1997).
  // Keeping the original obj would leak state-dependent opex into
  // the Benders feasibility-cut RHS and drive α to diverge under
  // SDDP iteration (observed on the large hydrothermal case).
  //
  // Bulk dispatch via `set_obj_coeffs_raw`: a single backend call
  // replaces the per-column loop.  CPLEX / HiGHS / OSI / MindOpt /
  // Gurobi all override the bulk virtual with their native batched
  // attribute-array setter, so the elastic clone's Phase-1 reset
  // becomes one C-API round-trip per infeasible cell instead of N.
  const auto ncols = static_cast<size_t>(cloned.get_numcols());
  const std::vector<double> zeros(ncols, 0.0);
  cloned.set_obj_coeffs_raw(zeros);

  // The Phase-1 reset must ALSO clear the LP's objective CONSTANT —
  // the solver-native offset accumulated by `add_obj_constant` (the
  // demand-failure Option-A baseline `+fail_cost·ecost·lmax`, the
  // boundary-cut α-rebase c̄, DecisionVariable obj_constant, …).
  // `set_obj_coeffs_raw(zeros)` only touches column coefficients; the
  // offset would otherwise leak verbatim into the clone's
  // `get_obj_value()`, which every feasibility-gap consumer reads
  // (the elastic_recursive intercept V, the α-bearing fcut RHS).
  // Observed on the 2-yr case (elastic_recursive, i1): each phase's
  // ~1.7e8 demand-fail baseline inflated the frcut RHS, and the §17.2
  // z-fold then re-folded the poisoned RHS plus the NEXT phase's
  // constant at every backtrack — an additive runaway to a 6.2e9 RHS
  // at p1 (unsatisfiable-by-construction cuts that turned one
  // recoverable p52 event into a full p52→p0 cascade).
  if (const double obj_c = cloned.get_obj_constant(); obj_c != 0.0) {
    cloned.add_obj_constant(-obj_c);
  }

  // α is intentionally NOT pinned / modified in the clone: leave it in
  // whatever bound state the original LP has (bootstrap `lowb=uppb=0`
  // on first iter, or `[-DblMax, +DblMax]` after `bound_alpha` has fired
  // from a prior optimality cut).  Pinning α at 0 here would make the
  // clone infeasible whenever the target phase has an installed
  // optimality cut `α + Σ rc·s ≥ Z` with positive Z at the current
  // state, hiding the true feasibility gap on the forward state
  // variables.  α is never added to `outgoing_links` (see
  // `collect_state_variable_links`), so no slack variables are ever
  // created for α — the filter treats α purely as a passive column
  // that keeps whatever value satisfies the installed cuts.

  ElasticSolveResult result;

  // One bulk pass: slack cols + fixing rows are inserted in two
  // backend calls total, instead of `2N + N` per-link calls.
  result.link_infos =
      apply_relaxations_bulk(cloned, links, penalty, cost_policy);

  const bool modified = std::ranges::any_of(
      result.link_infos, [](const auto& info) { return info.relaxed; });
  if (!modified) {
    return std::nullopt;
  }

  // Installed feasibility-cut rows hard; the §17.2 `+ I z` relaxation
  // only when the clone is infeasible with them.
  result.solved = solve_elastic_clone_fcut_hard_first(
      cloned,
      elastic_fcut_rows,
      cost_policy.fcut_z_factor * clone_price_scale(result.link_infos),
      opts,
      result);
  if (result.solved) {
    result.solved = elastic_second_pass(cloned, opts, cost_policy, result);
  }
  result.rc_strip = cost_policy.edge_rc_strip;

  // Box-edge nudge consumed (`ElasticCostPolicy::edge_nudge`): the
  // nudge hands each edge state δ of free water (its fixing row sits δ
  // inside the box, the outward slack back to the edge costs).  When
  // the whole repair costs no more than that free water, the clone
  // repaired the phase AT THE NUDGED POINT, not at the trial: V(v̂+δ)
  // is ~0, every σ is ~0, and the cut — evaluated at v̂+δ — does not
  // cut off v̂ (elastic_recursive HOLGURAS, "backtrack made no
  // progress").  The infeasibility is then of the order of the nudge
  // (the 2026-12-07 XM hist20 case: a deficit a few 1e-5 of the box
  // after a backtrack met the previous cut at equality).  Re-solve
  // WITHOUT the nudge: the legacy duals at the true trial (degenerate
  // edge duals included) are the only cut that removes it.
  if (result.solved && cost_policy.edge_nudge > 0.0
      && !cost_policy.edge_nudge_final)
  {
    if (const auto water = edge_nudge_water(cloned, result.link_infos);
        water.consumed())
    {
      return retry_consumed_nudge(cost_policy,
                                  water,
                                  opts,
                                  [&](const ElasticCostPolicy& policy)
                                  {
                                    return elastic_filter_solve(
                                        li,
                                        links,
                                        penalty,
                                        elastic_retry_options(opts, policy),
                                        policy,
                                        elastic_fcut_rows);
                                  });
    }
  }

  if (result.solved) {
    SPDLOG_TRACE("elastic_filter_solve: solved clone (obj={:.4f})",
                 cloned.get_obj_value());
  } else {
    SPDLOG_DEBUG(
        "elastic_filter_solve: clone did NOT reach optimal — "
        "returning with solved=false so callers can persist the "
        "clone for post-mortem diagnostics");
  }
  result.clone = std::move(cloned);
  return result;
}

auto chinneck_filter_solve(const LinearInterface& li,
                           std::span<const StateVarLink> links,
                           double penalty,
                           const SolverOptions& opts,
                           double slack_tol)
    -> std::optional<ElasticSolveResult>
{
  // Phase 1 — full elastic relaxation, identical to elastic_filter_solve()
  auto initial = elastic_filter_solve(li, links, penalty, opts);
  if (!initial.has_value()) {
    return std::nullopt;
  }
  // When the elastic clone itself is infeasible, propagate the
  // result verbatim (with solved=false) so the caller can persist
  // the unsolved clone for diagnostics.  Continuing into the
  // slack-classification phase would read `get_col_sol_raw()` off
  // an unsolved LP and return garbage.
  if (!initial->solved) {
    return initial;
  }

  auto& clone = initial->clone;
  auto& infos = initial->link_infos;
  const auto sol = clone.get_col_sol_raw();

  // Phase 2 — classify links by slack activity
  std::vector<std::size_t> non_essential;
  non_essential.reserve(infos.size());
  std::size_t n_active = 0;
  for (const auto& [i, info] : gtopt::compat::enumerate(infos)) {
    if (!info.relaxed) {
      continue;
    }
    const double sup_val =
        info.sup_col != ColIndex {unknown_index} ? sol[info.sup_col] : 0.0;
    const double sdn_val =
        info.sdn_col != ColIndex {unknown_index} ? sol[info.sdn_col] : 0.0;
    if (sup_val <= slack_tol && sdn_val <= slack_tol) {
      non_essential.push_back(static_cast<std::size_t>(i));
    } else {
      ++n_active;
    }
  }

  // No essential links → nothing to filter; return the full elastic result.
  if (n_active == 0) {
    SPDLOG_TRACE(
        "chinneck_filter_solve: all {} relaxed bounds inactive — returning "
        "full elastic result unchanged",
        infos.size());
    return initial;
  }
  if (non_essential.empty()) {
    SPDLOG_TRACE(
        "chinneck_filter_solve: all {} relaxed bounds essential — IIS == "
        "full set, no filtering needed",
        n_active);
    return initial;
  }

  // Phase 3 — re-fix non-essential links by zeroing their slack uppers,
  // forcing the elastic equation `dep + sup − sdn = trial_value` to
  // hold strictly (sup = sdn = 0 ⇒ dep = trial_value).
  for (const auto i : non_essential) {
    const auto& info = infos[i];
    if (info.sup_col != ColIndex {unknown_index}) {
      clone.set_col_upp_raw(info.sup_col, 0.0);
    }
    if (info.sdn_col != ColIndex {unknown_index}) {
      clone.set_col_upp_raw(info.sdn_col, 0.0);
    }
  }

  // Phase 4 — re-solve to confirm the IIS.
  const auto r = clone.resolve(opts);
  const bool refixed_ok =
      r.has_value() && clone.is_optimal() && clone.has_finite_duals();

  if (!refixed_ok) {
    // The supposedly non-essential links were essential after all (penalty
    // competition obscured the true IIS).  Undo the re-fix and fall back
    // to the conservative full-elastic result.
    SPDLOG_DEBUG(
        "chinneck_filter_solve: re-solve infeasible after re-fixing {} "
        "non-essential link(s) — falling back to full elastic IIS "
        "(status {})",
        non_essential.size(),
        clone.get_status());
    for (const auto i : non_essential) {
      const auto& info = infos[i];
      if (info.sup_col != ColIndex {unknown_index}) {
        clone.set_col_upp_raw(info.sup_col, LinearProblem::DblMax);
      }
      if (info.sdn_col != ColIndex {unknown_index}) {
        clone.set_col_upp_raw(info.sdn_col, LinearProblem::DblMax);
      }
    }
    // Re-solve once more to restore a consistent optimal basis for cut
    // construction.  If even this fails we propagate the failure.
    const auto r2 = clone.resolve(opts);
    if (!r2.has_value() || !clone.is_optimal() || !clone.has_finite_duals()) {
      return std::nullopt;
    }
    return initial;
  }

  // Phase 5 — IIS confirmed.  Mark non-essential links so downstream
  // `build_multi_cuts()` and any cut consumers treat them as inactive.
  for (const auto i : non_essential) {
    infos[i].sup_col = ColIndex {unknown_index};
    infos[i].sdn_col = ColIndex {unknown_index};
  }

  SPDLOG_INFO(
      "chinneck_filter_solve: IIS = {} essential / {} relaxed bounds "
      "(filtered {} non-essential, obj={:.4f})",
      n_active,
      n_active + non_essential.size(),
      non_essential.size(),
      clone.get_obj_value());
  return initial;
}

auto build_feasibility_cut(const LinearInterface& li,
                           ColIndex alpha_col,
                           std::span<const StateVarLink> links,
                           double penalty,
                           const SolverOptions& opts,
                           double /*scale_alpha*/,
                           double /*scale_objective*/)
    -> std::optional<FeasibilityCutResult>
{
  auto elastic = elastic_filter_solve(li, links, penalty, opts);
  if (!elastic.has_value()) {
    return std::nullopt;
  }

  // Physical-space cut: rc from elastic clone, trial from state_var.
  // The `scale_alpha` / `scale_objective` parameters are retained in
  // the signature for source compatibility but are now unused — the
  // physical builder lets `add_row` fold col_scales + row-max on the
  // caller's LP.
  auto cut = build_benders_cut_physical(
      alpha_col, links, elastic->clone, elastic->clone.get_obj_value());

  return FeasibilityCutResult {
      .cut = std::move(cut),
      .elastic = std::move(*elastic),
  };
}

double link_trial_value(const StateVarLink& link) noexcept
{
  return (link.state_var != nullptr) ? link.state_var->col_sol_physical()
                                     : link.trial_value;
}

double fcut_trial_violation(const SparseRow& row,
                            std::span<const StateVarLink> links) noexcept
{
  double lhs = 0.0;
  double scale = 1.0;
  double abs_sum = 0.0;
  for (const auto& [col, coef] : row.cmap) {
    const auto it = std::ranges::find(links, col, &StateVarLink::source_col);
    if (it == links.end()) {
      return std::numeric_limits<double>::infinity();
    }
    const double term = coef * link_trial_value(*it);
    lhs += term;
    abs_sum += std::abs(term);
  }
  scale = std::max(scale, abs_sum);
  constexpr double kInf = 0.5 * LinearProblem::DblMax;
  double violation = 0.0;
  if (row.lowb > -kInf) {
    violation = std::max(violation, row.lowb - lhs);
    scale = std::max(scale, std::abs(row.lowb));
  }
  if (row.uppb < kInf) {
    violation = std::max(violation, lhs - row.uppb);
    scale = std::max(scale, std::abs(row.uppb));
  }
  if (!std::isfinite(violation)) {
    return std::numeric_limits<double>::infinity();
  }
  return violation / scale;
}

int apply_fcut_inward_margin(std::span<SparseRow> rows,
                             std::span<const StateVarLink> links,
                             const LinearInterface& li,
                             double margin_factor,
                             double feas_eps) noexcept
{
  if (!(margin_factor > 0.0) || !(feas_eps > 0.0)) {
    return 0;
  }
  constexpr double kInf = 0.5 * LinearProblem::DblMax;
  const double scale_obj = std::max(1.0, std::abs(li.scale_objective()));
  int moved = 0;
  for (auto& row : rows) {
    double max_act = 0.0;
    double min_act = 0.0;
    double amax = 0.0;
    bool all_states = !row.cmap.empty();
    for (const auto& [col, coef] : row.cmap) {
      const auto it = std::ranges::find(links, col, &StateVarLink::source_col);
      if (it == links.end() || !std::isfinite(coef)
          || std::abs(it->source_low) >= kInf
          || std::abs(it->source_upp) >= kInf)
      {
        all_states = false;
        break;
      }
      const double t_lo = coef * it->source_low;
      const double t_hi = coef * it->source_upp;
      max_act += std::max(t_lo, t_hi);
      min_act += std::min(t_lo, t_hi);
      amax = std::max(amax, std::abs(coef) * std::abs(li.get_col_scale(col)));
    }
    if (!all_states) {
      continue;
    }
    const double margin =
        margin_factor * feas_eps * std::max({1.0, scale_obj, amax});
    bool changed = false;
    if (row.lowb > -kInf && row.lowb < max_act) {
      row.lowb = std::min(row.lowb + margin, max_act);
      changed = true;
    }
    if (row.uppb < kInf && row.uppb > min_act) {
      row.uppb = std::max(row.uppb - margin, min_act);
      changed = true;
    }
    moved += changed ? 1 : 0;
  }
  return moved;
}

double mean_elastic_energy_weight(std::span<const StateVarLink> links) noexcept
{
  double sum = 0.0;
  int n = 0;
  for (const auto& link : links) {
    if (link.elastic_cost != 0.0 && link.elastic_cost_ref > 0.0) {
      sum += std::abs(link.elastic_cost) / link.elastic_cost_ref;
      ++n;
    }
  }
  return (n > 0) ? sum / static_cast<double>(n) : 1.0;
}

double mean_value_energy_weight(std::span<const StateVarLink> links) noexcept
{
  double sum = 0.0;
  int n = 0;
  for (const auto& link : links) {
    if (!link.direct_price && link.value_cost > 0.0
        && link.value_cost_ref > 0.0)
    {
      sum += link.value_cost / link.value_cost_ref;
      ++n;
    }
  }
  return (n > 0) ? sum / static_cast<double>(n) : 1.0;
}

double elastic_value_fallback_cost(std::span<const StateVarLink> links) noexcept
{
  double sum = 0.0;
  int n = 0;
  for (const auto& link : links) {
    if (!link.direct_price && link.value_cost > 0.0
        && link.value_cost_ref > 0.0)
    {
      sum += link.value_cost;
      ++n;
    }
  }
  return (n > 0) ? sum / static_cast<double>(n) : 0.0;
}

std::optional<double> elastic_value_price(const StateVarLink& link,
                                          double alpha,
                                          double base,
                                          double fallback) noexcept
{
  const double ref = link.value_cost_ref;
  if (!(ref > 0.0) || !std::isfinite(ref)) {
    return std::nullopt;
  }
  double cost = std::abs(link.value_cost);
  // A direct money price (capacity investment cost) is the price itself:
  // no VOLL blend, no floor.
  if (link.direct_price && cost > 0.0 && std::isfinite(cost)) {
    return cost;
  }
  if (!(cost > 0.0) || !std::isfinite(cost)) {
    cost = (fallback > 0.0 && std::isfinite(fallback)) ? fallback : ref;
  }
  const double b = (base > 0.0 && std::isfinite(base)) ? base : 1.0;
  const double uniform = b * ref;
  return std::max(((1.0 - alpha) * uniform) + (alpha * cost),
                  k_elastic_cost_floor * uniform);
}

FcutBoxClip fcut_box_clip(std::span<SparseRow> rows,
                          std::span<const SparseRow> installed,
                          std::span<const StateVarLink> links,
                          const SolverOptions& opts,
                          double tol)
{
  constexpr double kInf = 0.5 * LinearProblem::DblMax;
  FcutBoxClip out;
  const auto link_of = [&](ColIndex col) -> const StateVarLink*
  {
    const auto it = std::ranges::find(links, col, &StateVarLink::source_col);
    return it == links.end() ? nullptr : &*it;
  };
  const auto energy_factor = [](const StateVarLink* link)
  {
    return (link != nullptr && !link->direct_price && link->value_cost > 0.0
            && link->value_cost_ref > 0.0)
        ? link->value_cost / link->value_cost_ref
        : 1.0;
  };
  const auto slack = [&](double a, double b)
  { return tol * std::max({1.0, std::abs(a), std::abs(b)}); };

  // (1) Per row, coordinate-wise.
  for (auto& row : rows) {
    double hi = 0.0;
    double lo = 0.0;
    bool hi_finite = true;
    bool lo_finite = true;
    double norm1 = 0.0;
    double energy_w = 0.0;
    for (const auto& [col, coef] : row.cmap) {
      const auto* link = link_of(col);
      const double upp = link != nullptr ? link->source_upp : 2.0 * kInf;
      const double low = link != nullptr ? link->source_low : -2.0 * kInf;
      const double up_end = coef > 0.0 ? upp : low;
      const double dn_end = coef > 0.0 ? low : upp;
      if (std::abs(up_end) >= kInf) {
        hi_finite = false;
      } else {
        hi += coef * up_end;
      }
      if (std::abs(dn_end) >= kInf) {
        lo_finite = false;
      } else {
        lo += coef * dn_end;
      }
      norm1 += std::abs(coef);
      energy_w += std::abs(coef) * energy_factor(link);
    }
    double excess = 0.0;
    if (row.lowb > -kInf && hi_finite && hi < row.lowb - slack(hi, row.lowb)) {
      excess = row.lowb - hi;
      row.lowb = hi;
    } else if (row.uppb < kInf && lo_finite
               && lo > row.uppb + slack(lo, row.uppb))
    {
      excess = lo - row.uppb;
      row.uppb = lo;
    }
    if (excess > 0.0) {
      ++out.n_clipped;
      out.residual += excess;
      if (norm1 > 0.0) {
        out.residual_phys += excess / norm1;
        out.residual_energy += excess * energy_w / (norm1 * norm1);
      }
    }
  }

  // (2) Jointly over the box.
  if (rows.empty() || rows.size() + installed.size() < 2) {
    return out;
  }
  LinearProblem lp("fcut_box_clip");
  std::vector<std::pair<ColIndex, ColIndex>> cols;  // (source col, lp col)
  const auto lp_col = [&](ColIndex src) -> ColIndex
  {
    if (const auto it =
            std::ranges::find(cols, src, &std::pair<ColIndex, ColIndex>::first);
        it != cols.end())
    {
      return it->second;
    }
    const auto* link = link_of(src);
    const auto c = lp.add_col(SparseCol {
        .lowb = link != nullptr ? link->source_low : -LinearProblem::DblMax,
        .uppb = link != nullptr ? link->source_upp : LinearProblem::DblMax,
    });
    cols.emplace_back(src, c);
    return c;
  };
  const auto make_row = [&](const SparseRow& row)
  {
    SparseRow r {
        .lowb = row.lowb,
        .uppb = row.uppb,
    };
    for (const auto& [col, coef] : row.cmap) {
      r[lp_col(col)] = coef;
    }
    return r;
  };
  // One violation column v_k ≥ 0 per new `≥` / `≤` side.
  std::vector<std::pair<std::size_t, ColIndex>> vcols;  // (row k, v col)
  for (const auto& [k, row] : enumerate(rows)) {
    if (row.cmap.empty()) {
      continue;
    }
    auto r = make_row(row);
    double norm1 = 0.0;
    for (const auto& [col, coef] : row.cmap) {
      norm1 += std::abs(coef);
    }
    const auto v = lp.add_col(SparseCol {
        .cost = 1.0 / std::max(norm1, 1e-12),
    });
    // ≥ side: σᵀx + v ≥ r; ≤ side: σᵀx − v ≤ u.  A row with both sides
    // (never emitted for fcuts) is shifted on its `≥` side only.
    r[v] = row.lowb > -kInf ? 1.0 : -1.0;
    std::ignore = lp.add_row(std::move(r));
    vcols.emplace_back(static_cast<std::size_t>(k), v);
  }
  for (const auto& row : installed) {
    if (!row.cmap.empty()) {
      std::ignore = lp.add_row(make_row(row));
    }
  }
  LpMatrixOptions mopts;
  mopts.scale_objective = 1.0;
  mopts.equilibration_method = LpEquilibrationMethod::none;
  LinearInterface li("", lp.flatten(mopts));
  auto box_opts = opts;
  box_opts.threads = 1;
  box_opts.presolve = false;
  std::ignore = li.initial_solve(box_opts);
  if (!li.is_optimal()) {
    // Only the hard installed rows can make it infeasible; a solver
    // failure leaves the rows as they are.
    out.joint_failed = li.is_prim_infeasible();
    return out;
  }
  const auto sol = li.get_col_sol();
  for (const auto& [k, v] : vcols) {
    const double shift = sol[v];
    auto& row = rows[k];
    if (shift <= slack(shift, row.lowb > -kInf ? row.lowb : row.uppb)) {
      continue;
    }
    if (row.lowb > -kInf) {
      row.lowb -= shift;
    } else {
      row.uppb += shift;
    }
    ++out.n_shifted;
    out.joint_shift += shift;
  }
  return out;
}

bool fcut_row_implied(const SparseRow& row,
                      std::span<const std::pair<ColIndex, double>> inst_coefs,
                      double inst_lowb) noexcept
{
  constexpr double kInf = 0.5 * LinearProblem::DblMax;
  if (row.cmap.empty() || row.cmap.size() != inst_coefs.size()
      || !(row.lowb > -kInf) || row.uppb < kInf || !(inst_lowb > -kInf)
      || !std::isfinite(row.lowb) || !std::isfinite(inst_lowb))
  {
    return false;
  }
  double ratio = 0.0;
  for (const auto& [col, inst] : inst_coefs) {
    const auto it = row.cmap.find(col);
    if (it == row.cmap.end() || inst == 0.0 || !std::isfinite(inst)
        || !std::isfinite(it->second))
    {
      return false;
    }
    const double r = it->second / inst;
    if (!(r > 0.0)) {
      return false;
    }
    if (ratio == 0.0) {
      ratio = r;
    } else if (std::abs(r - ratio) > fcut_no_progress_tol * ratio) {
      return false;
    }
  }
  const double implied = ratio * inst_lowb;
  return row.lowb
      <= implied + (fcut_no_progress_tol * std::max(1.0, std::abs(row.lowb)));
}

bool same_trial_state(std::span<const double> a,
                      std::span<const double> b) noexcept
{
  if (a.size() != b.size()) {
    return false;
  }
  const auto pairs = std::views::zip(a, b);
  return std::ranges::all_of(pairs,
                             [](const auto& xy)
                             {
                               const auto& [x, y] = xy;
                               return std::abs(x - y) <= fcut_no_progress_tol
                                   * std::max(1.0, std::abs(x));
                             });
}

std::optional<SnapState> snap_repaired_state(
    ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    double tol)
{
  if (!elastic.solved || elastic.link_infos.size() != links.size()) {
    return std::nullopt;
  }
  const auto sol_raw = elastic.clone.get_col_sol_raw();
  SnapState snap;
  snap.values.reserve(links.size());
  bool moved_any = false;
  for (const auto& [link, info] : std::views::zip(links, elastic.link_infos)) {
    const double trial = link_trial_value(link);
    double required = trial;
    if (info.relaxed) {
      const double sup = info.sup_col != ColIndex {unknown_index}
          ? sol_raw[info.sup_col]
          : 0.0;
      const double sdn = info.sdn_col != ColIndex {unknown_index}
          ? sol_raw[info.sdn_col]
          : 0.0;
      const double dx = sdn - sup;
      if (dx != 0.0) {
        required = std::clamp(
            trial
                + ((info.trial_nudge + dx)
                   * elastic.clone.get_col_scale(link.dependent_col)),
            std::min(link.source_low, link.source_upp),
            std::max(link.source_low, link.source_upp));
      }
    }
    const double width = link.source_upp - link.source_low;
    const double move = std::abs(required - trial)
        / std::max(1.0,
                   std::isfinite(width) ? std::abs(width) : std::abs(trial));
    if (move > tol) {
      return std::nullopt;
    }
    moved_any = moved_any || required != trial;
    snap.max_move = std::max(snap.max_move, move);
    snap.values.push_back(required);
  }
  if (!moved_any) {
    return std::nullopt;
  }
  return snap;
}

double tolerance_accept_floor(double rhs_abs,
                              double roundoff_factor,
                              double tolerance_factor,
                              double feasible_eps) noexcept
{
  return std::max(
      roundoff_factor * std::numeric_limits<double>::epsilon() * rhs_abs,
      tolerance_factor * feasible_eps);
}

bool within_tolerance_floor(double v_unit, double floor) noexcept
{
  return floor > 0.0 && std::isfinite(v_unit) && v_unit <= floor;
}

double elastic_unit_gap(const ElasticSolveResult& elastic)
{
  return (elastic.clone.get_obj_value() - elastic.clone.get_obj_constant())
      / clone_price_scale(elastic.link_infos);
}

ElasticToleranceGap elastic_tolerance_gap(ElasticSolveResult& elastic,
                                          std::span<const StateVarLink> links,
                                          double roundoff_factor,
                                          double tolerance_factor,
                                          double feasible_eps)
{
  ElasticToleranceGap gap;
  if (!elastic.solved) {
    return gap;
  }
  const double kappa = clone_price_scale(elastic.link_infos);
  gap.v_clone =
      elastic.clone.get_obj_value() - elastic.clone.get_obj_constant();
  gap.v_unit = gap.v_clone / kappa;
  // |rhs| of the unit cut, as `build_elastic_recursive_cut` forms it
  // (before its zero-guard and margin): V + Σ σ_phys · v̂_phys.
  const auto duals = elastic.clone.get_row_dual();
  double rhs = gap.v_unit;
  for (const auto idx :
       relaxed_fixing_link_indices(elastic.link_infos, links.size()))
  {
    const auto& info = elastic.link_infos[idx];
    const auto& link = links[idx];
    const double sigma_view = -duals[info.fixing_row] / kappa;
    const double dep_scale = elastic.clone.get_col_scale(link.dependent_col);
    if (!std::isfinite(sigma_view) || dep_scale == 0.0) {
      continue;
    }
    const double v_hat_phys =
        ((link.state_var != nullptr) ? link.state_var->col_sol_physical()
                                     : link.trial_value * dep_scale)
        + (info.trial_nudge * dep_scale);
    rhs += (sigma_view / dep_scale) * v_hat_phys;
  }
  rhs += pinned_link_terms(
             elastic.clone, links, elastic.link_infos, kappa, kPinnedCoeffFloor)
             .rhs;
  gap.rhs_abs = std::abs(rhs);
  gap.floor = tolerance_accept_floor(
      gap.rhs_abs, roundoff_factor, tolerance_factor, feasible_eps);
  gap.within = within_tolerance_floor(gap.v_unit, gap.floor);
  return gap;
}

bool apply_snap_state(std::span<const StateVarLink> links,
                      std::vector<double>& values,
                      LinearInterface& target_li)
{
  if (values.empty() || values.size() != links.size()) {
    values.clear();
    return false;
  }
  std::vector<ColIndex> idx;
  idx.reserve(links.size());
  for (const auto& link : links) {
    idx.push_back(link.dependent_col);
  }
  const std::vector<char> lu(links.size(), 'B');
  target_li.set_col_bounds(idx, lu, values);
  values.clear();
  return true;
}

std::optional<ElasticAcceptRepair> elastic_accept_repair(
    const LinearInterface& li,
    std::span<const StateVarLink> links,
    double penalty,
    const SolverOptions& opts,
    std::optional<LPAlgo> second_pass,
    std::span<const AcceptRowRelax> rows)
{
  // State slacks priced as unserved energy: the money price
  // `elastic_value_price` with α = 1 is |value_cost| (VOLL × |energy
  // factor| × cost_factor, physical objective units) × col_scale(dep).
  // The dependent columns keep their source box.
  std::vector<StateVarLink> priced(links.begin(), links.end());
  for (auto& link : priced) {
    link.elastic_cost = link.value_cost;
    link.elastic_cost_ref = link.value_cost_ref;
  }
  const ElasticCostPolicy policy {
      .energy_alpha = 1.0,
      .base_cost = mean_value_energy_weight(priced),
      .second_pass = second_pass,
  };
  auto cloned = bc_elastic_clone(li);
  // The cheapest repair alone, without the operating and future cost:
  // with them, a state worth more than its slack price is moved far
  // beyond the shortfall.  The phase is re-solved at its
  // own cost at the repaired state.
  cloned.set_obj_coeffs_raw(
      std::vector<double>(static_cast<std::size_t>(cloned.get_numcols()), 0.0));
  if (const double obj_c = cloned.get_obj_constant(); obj_c != 0.0) {
    cloned.add_obj_constant(-obj_c);
  }
  ElasticSolveResult result;
  result.link_infos = apply_relaxations_bulk(cloned, priced, penalty, policy);
  // Requirement rows: `+z` on each, priced per physical cut unit.
  std::vector<RowIndex> row_idx;
  row_idx.reserve(rows.size());
  for (const auto& r : rows) {
    row_idx.push_back(r.row);
  }
  result.fcut_infos = apply_fcut_relaxations(cloned, row_idx, 1.0);
  for (const auto& fi : result.fcut_infos) {
    const auto it = std::ranges::find(rows, fi.row, &AcceptRowRelax::row);
    const double price = it != rows.end() ? it->price : 0.0;
    // Never free: a zero price would let the clone drop the requirement
    // instead of moving an in-box state.
    cloned.set_obj_coeff_raw(
        fi.z_col,
        cloned.get_row_scale(fi.row)
            * std::max(price, k_elastic_cost_floor * penalty));
  }
  const bool any_relaxed = std::ranges::any_of(
      result.link_infos, [](const auto& info) { return info.relaxed; });
  if (!any_relaxed && result.fcut_infos.empty()) {
    return std::nullopt;
  }
  const auto r = cloned.resolve(opts);
  bool solved =
      r.has_value() && cloned.is_optimal() && cloned.has_finite_duals();
  if (solved) {
    solved = elastic_second_pass(cloned, opts, policy, result);
  }
  if (!solved) {
    return std::nullopt;
  }
  const auto sol_raw = cloned.get_col_sol_raw();
  // Objective coefficients (NOT `get_col_cost_raw`, the reduced costs).
  const auto cost_raw = cloned.get_obj_coeff();
  const double scale_obj = cloned.scale_objective();
  ElasticAcceptRepair rep;
  rep.clone_value = cloned.get_obj_value();
  rep.values.reserve(links.size());
  for (const auto& [link, info] : std::views::zip(priced, result.link_infos)) {
    const double trial = link_trial_value(link);
    double required = trial;
    if (info.relaxed) {
      // Slacks are >= 0: a solver may return -1e-7 within its
      // feasibility tolerance (CPLEX), which would price a phantom move
      // with a negative penalty.
      const auto slack = [&](ColIndex col)
      {
        return col != ColIndex {unknown_index} ? std::max(sol_raw[col], 0.0)
                                               : 0.0;
      };
      const double sup = slack(info.sup_col);
      const double sdn = slack(info.sdn_col);
      if (info.sup_col != ColIndex {unknown_index}) {
        rep.state_penalty += sup * cost_raw[info.sup_col] * scale_obj;
      }
      if (info.sdn_col != ColIndex {unknown_index}) {
        rep.state_penalty += sdn * cost_raw[info.sdn_col] * scale_obj;
      }
      // The clone's dependent column is boxed: clamp only the solver's
      // tolerance-sized excursions.
      required = std::clamp(
          trial + ((sdn - sup) * cloned.get_col_scale(link.dependent_col)),
          std::min(link.source_low, link.source_upp),
          std::max(link.source_low, link.source_upp));
    }
    const double move = std::abs(required - trial);
    if (move > 0.0) {
      ++rep.n_moved;
      rep.moved_phys += move;
      if (link.state_var != nullptr) {
        rep.moved_energy +=
            move * std::abs(link.state_var->energy_equivalent_factor());
      }
    }
    rep.values.push_back(required);
  }
  for (const auto& fi : result.fcut_infos) {
    const double z_raw = sol_raw[fi.z_col];
    if (!(z_raw > 0.0)) {
      continue;
    }
    const auto it = std::ranges::find(rows, fi.row, &AcceptRowRelax::row);
    const double z_phys = z_raw * cloned.get_row_scale(fi.row);
    AcceptRowShort sh {
        .row = fi.row,
        .z_raw = z_raw,
        .z_phys = z_phys,
        .mwh = it != rows.end() ? z_phys * it->mwh_per_unit : 0.0,
        .penalty = z_raw * cost_raw[fi.z_col] * scale_obj,
        .name = it != rows.end() ? it->name : std::string {},
    };
    rep.short_penalty += sh.penalty;
    rep.short_energy += sh.mwh;
    rep.shorts.push_back(std::move(sh));
  }
  rep.penalty = rep.state_penalty + rep.short_penalty;
  if (rep.n_moved == 0 && rep.shorts.empty()) {
    return std::nullopt;
  }
  return rep;
}

namespace
{

/// The LP whose minima give valid feasibility-cut right-hand sides
/// (`deepen_feasibility_cut`, `project_multi_cuts`): a copy of the
/// solved elastic clone in which every incoming state ranges over its
/// whole box, i.e. the phase's feasible region projected on the states.
///  - Every elastic fixing row `dep + sup − sdn = trial` is freed: the
///    Chinneck filter pins its non-essential states at the trial by
///    zeroing their slack uppers (`chinneck_filter_solve`, Phase 3), and
///    a minimum over that subset exceeds the true one (an invalid cut;
///    Fable cut-oracle review 2026-12-06, x1 >= 5 over [0, 8]^2, trial
///    (0, 5): 10 instead of 5).
///  - Every relaxed dependent column gets the LIVE box of its source
///    column in @p source_li (the phase the cut is installed on) when
///    given, else the box captured in the link: a box that widened
///    after link collection would otherwise exclude feasible states.
///  - A state the elastic clone keeps fixed (`RelaxedVarInfo::pinned`)
///    ranges over its box as well: a minimum taken at its trial value is
///    no bound for the other values.
///  - Integer columns: nullopt (the minimum of a MIP solved to a gap is
///    not a valid bound; the caller keeps the elastic cut).
/// The clone is a full copy of the phase LP, so penalised (soft)
/// bounds keep their slack columns; with the objective replaced those
/// slacks are free, which only enlarges the region (still valid).
[[nodiscard]] std::optional<LinearInterface> make_state_projection_clone(
    const ElasticSolveResult& elastic,
    std::span<const StateVarLink> links,
    const LinearInterface* source_li)
{
  auto proj = elastic.clone.clone(LinearInterface::CloneKind::shallow);
  if (proj.has_integer_cols()) {
    return std::nullopt;
  }
  const auto nrows = static_cast<std::size_t>(proj.get_numrows());
  const auto ncols = static_cast<std::size_t>(proj.get_numcols());
  for (const auto& [link, info] : std::views::zip(links, elastic.link_infos)) {
    if (!info.relaxed && !info.pinned) {
      continue;
    }
    if (info.fixing_row != RowIndex {unknown_index}
        && std::cmp_less(static_cast<std::size_t>(info.fixing_row), nrows))
    {
      proj.set_row_bounds_raw(
          info.fixing_row, -LinearProblem::DblMax, LinearProblem::DblMax);
    }
    if (std::cmp_greater_equal(static_cast<std::size_t>(link.dependent_col),
                               ncols))
    {
      return std::nullopt;
    }
    double lo = link.source_low;
    double hi = link.source_upp;
    if (source_li != nullptr) {
      const auto src = static_cast<std::size_t>(link.source_col);
      const auto low_raw = source_li->get_col_low_raw();
      const auto upp_raw = source_li->get_col_upp_raw();
      if (src >= low_raw.size() || src >= upp_raw.size()) {
        return std::nullopt;
      }
      lo = source_li->is_neg_inf(low_raw[src])
          ? -LinearProblem::DblMax
          : source_li->get_col_low()[link.source_col];
      hi = source_li->is_pos_inf(upp_raw[src])
          ? LinearProblem::DblMax
          : source_li->get_col_upp()[link.source_col];
    }
    proj.set_col_low(link.dependent_col, lo);
    proj.set_col_upp(link.dependent_col, hi);
  }
  return proj;
}

/// Support solves need a proven-optimal VERTEX: an interior (barrier,
/// no crossover) primal can exceed the minimum by more than the safety.
[[nodiscard]] SolverOptions projection_solve_options(SolverOptions opts)
{
  if (opts.crossover == CrossoverMode::none) {
    opts.crossover = CrossoverMode::automatic;
  }
  return opts;
}

}  // namespace

DeepenStatus deepen_feasibility_cut(const ElasticSolveResult& elastic,
                                    std::span<const StateVarLink> links,
                                    SparseRow& cut,
                                    const SolverOptions& opts,
                                    const LinearInterface* source_li)
{
  constexpr double kInf = 0.5 * LinearProblem::DblMax;
  if (!elastic.solved) {
    return DeepenStatus::failed;
  }
  if (cut.cmap.empty() || !(cut.lowb > -kInf) || cut.uppb < kInf) {
    return DeepenStatus::skipped;
  }
  auto proj_opt = make_state_projection_clone(elastic, links, source_li);
  if (!proj_opt.has_value()) {
    return DeepenStatus::skipped;
  }
  auto& proj = *proj_opt;
  const auto ncols = static_cast<std::size_t>(proj.get_numcols());
  std::vector<double> obj(ncols, 0.0);
  std::vector<std::pair<ColIndex, double>> terms;
  terms.reserve(cut.cmap.size());
  for (const auto& [col, coef] : cut.cmap) {
    const auto it = std::ranges::find(links, col, &StateVarLink::source_col);
    if (it == links.end() || !std::isfinite(coef)) {
      return DeepenStatus::skipped;
    }
    const auto dep = static_cast<std::size_t>(it->dependent_col);
    if (dep >= ncols) {
      return DeepenStatus::skipped;
    }
    // Objective in LP units: a_i · x_phys = a_i · col_scale · x_LP.
    obj[dep] = coef * proj.get_col_scale(it->dependent_col);
    terms.emplace_back(it->dependent_col, coef);
  }
  proj.set_obj_coeffs_raw(obj);
  const auto r = proj.resolve(projection_solve_options(opts));
  if (!r.has_value() || !proj.is_optimal()) {
    return DeepenStatus::failed;
  }
  const auto sol = proj.get_col_sol();
  double support = 0.0;
  double scale = 0.0;
  for (const auto& [dep, coef] : terms) {
    const double term = coef * sol[dep];
    support += term;
    scale += std::abs(term);
  }
  const double safety = fcut_no_progress_tol * std::max(1.0, scale);
  const double deep = support - safety;
  if (!(deep > cut.lowb)) {
    return DeepenStatus::unchanged;
  }
  cut.lowb = deep;
  return DeepenStatus::deepened;
}

std::vector<SparseRow> project_multi_cuts(const ElasticSolveResult& elastic,
                                          std::span<const StateVarLink> links,
                                          std::vector<SparseRow> cuts,
                                          const SolverOptions& opts,
                                          MultiCutProjectionStats* stats,
                                          const LinearInterface* source_li)
{
  MultiCutProjectionStats local;
  auto& st = (stats != nullptr) ? *stats : local;
  if (cuts.empty()) {
    return cuts;
  }
  if (!elastic.solved) {
    st.failed += static_cast<int>(cuts.size());
    return {};
  }

  // Copy of the clone: the caller still reads the clone's duals (the
  // aggregated fallback).  Phase-1 slack costs are zeroed so only the
  // projected state is priced; every state ranges over its live box
  // with the elastic fixing rows freed (`make_state_projection_clone`).
  auto proj_opt = make_state_projection_clone(elastic, links, source_li);
  if (!proj_opt.has_value()) {
    st.failed += static_cast<int>(cuts.size());
    return {};
  }
  auto& proj = *proj_opt;
  const auto proj_opts = projection_solve_options(opts);
  const auto ncols = static_cast<std::size_t>(proj.get_numcols());
  std::vector<double> obj(ncols, 0.0);

  std::vector<SparseRow> kept;
  kept.reserve(cuts.size());
  for (auto& cut : cuts) {
    if (cut.cmap.size() != 1) {
      kept.push_back(std::move(cut));  // not a per-state bound
      continue;
    }
    const auto [col, coef] = *cut.cmap.begin();
    const auto it = std::ranges::find(links, col, &StateVarLink::source_col);
    if (it == links.end() || coef == 0.0) {
      ++st.failed;
      continue;
    }
    const auto& link = *it;
    // coef > 0: the row bounds x from below (min x); < 0: from above.
    const bool lower = coef > 0.0;
    obj.assign(ncols, 0.0);
    obj[static_cast<std::size_t>(link.dependent_col)] = lower ? 1.0 : -1.0;
    proj.set_obj_coeffs_raw(obj);
    const auto r = proj.resolve(proj_opts);
    if (!r.has_value() || !proj.is_optimal()) {
      ++st.failed;
      continue;
    }
    const double bound = proj.get_col_sol()[link.dependent_col];
    const double trial = link_trial_value(link);
    const double width = link.source_upp - link.source_low;
    const double tol = fcut_no_progress_tol
        * std::max(1.0,
                   std::isfinite(width) ? std::abs(width) : std::abs(trial));
    const bool cuts_trial =
        lower ? (bound > trial + tol) : (bound < trial - tol);
    if (!cuts_trial) {
      ++st.dropped;
      continue;
    }
    // coef · x ≥ coef · bound  ⇔  x ≥ bound (coef > 0) / x ≤ bound.
    cut.lowb = coef * bound;
    cut.uppb = LinearProblem::DblMax;
    ++st.kept;
    kept.push_back(std::move(cut));
  }
  return kept;
}

auto build_multi_cuts(ElasticSolveResult& elastic,
                      std::span<const StateVarLink> links,
                      const LpContext& context,
                      double cut_coeff_eps,
                      int niter) -> std::vector<SparseRow>
{
  std::vector<SparseRow> cuts;

  // A per-state bound is a statement about one state for every value of
  // the others; when the clone optimum depends on a state it keeps fixed
  // at the trial, the bound holds only there.  No bound cuts then: the
  // caller falls back to the aggregated cut, which carries that state.
  if (const auto pinned =
          pinned_link_terms(elastic.clone,
                            links,
                            elastic.link_infos,
                            clone_price_scale(elastic.link_infos),
                            cut_coeff_eps + kPinnedCoeffFloor);
      pinned.active || !pinned.finite)
  {
    SPDLOG_DEBUG(
        "build_multi_cuts: the infeasibility depends on {} state(s) the "
        "elastic clone keeps fixed - no per-state bounds, aggregated cut",
        pinned.terms.size());
    return cuts;
  }

  // PLP `plp-agrespd.f::AgrElastici` + `osicallsc.cpp::osi_lp_get_feasible_cut`
  // Birge-Louveaux sensitivity-cut convention — per-link signed
  // feasibility cut:
  //
  //   π · source_col ≥ π · (trial + sup_val − sdn_val)
  //                                       + FactEPS · |RHS|
  //
  //   π = −row_dual[fixing_row]   (signed sensitivity dual from the
  //                                elastic clone's optimal basis)
  //
  // `π` is the row dual on the fixing equation `dep + sup − sdn =
  // trial` at the elastic clone's optimum.  The name `ray` inherited
  // from the legacy PLP `osi_lp_get_feasible_cut` routine is a
  // misnomer here — this is NOT a solver infeasibility ray extracted
  // from an infeasible-status solver state, but rather a
  // sensitivity dual from an optimal solution of the relaxed clone.
  // (PLP's legacy code dates back to an attempt to extract a solver-
  // provided infeasibility ray; the current form uses the optimal dual on
  // the fixing row, which plays an analogous role in the cut.)
  //
  // A single cut per relaxed link (D6).  The cut's DIRECTION is
  // determined by the sign of `π`:
  //   π > 0  ⟹  source_col ≥ trial_extended  (tightening lower)
  //   π < 0  ⟹  source_col ≤ trial_extended  (tightening upper)
  // We express the cut in the LP as `π · source_col ≥ rhs` with
  // signed coefficient; the solver interprets the direction from
  // the sign.  Replaces the previous two-cuts-per-link
  // `1.0 · source_col ≥ dep_val_phys` / `… ≤ dep_val_phys` form
  // (D1 + D2 + D6).
  //
  // `trial + sup − sdn` is the LP value of `dep` at the elastic
  // optimum (directly from the fixing equation).  All duals are
  // read after a crossover solve (`elastic_opts.crossover = true`
  // in `SDDPMethod::elastic_solve`) so they are vertex-quality.
  //
  // Outward epsilon perturbation (D8), scaled by `niter` — the number
  // of times this (scene, phase) has already emitted a feasibility cut
  // in the current iteration.  `kFactEps = 1e-10 · niter` starts at 0
  // on the first emission (raw RHS) and escalates on each repeat so
  // the master escapes a degenerate LP vertex that keeps regenerating
  // the same cut.  Pathological cases (the large hydrothermal case) used to
  // emit the same cut hundreds of times with a fixed small ε; the niter-scaled
  // form lets the perturbation grow until the master moves.  Matches PLP's
  // escalating retry strategy.
  //
  // A cut whose |π| falls below `cut_coeff_eps` is dropped — tiny
  // coefficients pollute the LP with near-zero rows.
  const double kFactEps = 0.01 * cut_coeff_eps * static_cast<double>(niter);

  // Use the same conventions as `build_feasibility_cut_physical`
  // above: physical-space row duals (`get_row_dual()`) and
  // physical trial values (`state_var->col_sol_physical()`), so
  // `add_row` on the prev-phase LP can fold col_scales + row-max
  // equilibration uniformly.
  const auto duals = elastic.clone.get_row_dual();
  const auto sol_raw = elastic.clone.get_col_sol_raw();
  // Per-column raw objective coefficients on the elastic clone.
  // The slack columns ``info.sup_col`` / ``info.sdn_col`` were
  // priced at relaxation time by ``relax_fixed_state_variable``
  // (``slack_cost_sup = penalty`` and
  // ``slack_cost_sdn = penalty × (1 + kSdnUpwardBias)``), so reading
  // the cost back from the clone is the canonical source of truth —
  // it captures the actual per-direction asymmetric bias plus any
  // future per-link variation, with no plumbing through the call
  // chain.  Only the global ``penalty`` parameter is still passed
  // in (used as a sanity baseline); per-link costs override it
  // below.
  const auto col_costs = elastic.clone.get_col_cost_raw();
  const auto& link_infos = elastic.link_infos;

  // Box-edge degeneracy diagnostic + drop-degenerate guard.  See
  // `BoxEdgeStats` for the per-link tally semantics.  When every
  // emitted cut clamps at the upper edge (top 10 % of each
  // ``[source_low, source_upp]`` box), the family is degenerate —
  // it floors every state at emax, which the master cannot reach
  // in one phase if the predecessor's solved efin sits anywhere
  // meaningfully below.  We DROP that family at the end of this
  // function (see post-loop guard) so the caller can declare
  // infeasibility cleanly instead of installing rows that will
  // cascade-fail on the next forward attempt.
  BoxEdgeStats box_stats;

  // Per-cut counter used to make each multi-cut sibling's `extra`
  // unique within this (scene, phase, iter) call.  All siblings share
  // the same 3-tuple (scene, phase, iter) from ``context``; without a
  // per-cut discriminator the StoredCut dedup ``CutKey`` would
  // collapse them.  The caller's original ``extra = infeas_count``
  // (carried in the ``IterationContext`` 4th slot when ``context``
  // holds one) is folded into the high bits so this still
  // distinguishes cuts emitted on different attempts of the same iter.
  // ``context`` may also be a non-iteration variant (e.g. monostate
  // for unit tests that build cuts directly without setting it) — in
  // that case fall back to ``niter`` as the base and a fresh
  // ``IterationContext`` cannot be assembled; we leave ``context``
  // unchanged for those callers and only stamp ``extra`` when an
  // IterationContext is present.
  const bool has_iter_ctx = std::holds_alternative<IterationContext>(context);
  const int base_extra =
      has_iter_ctx ? std::get<3>(std::get<IterationContext>(context)) : niter;
  constexpr int kExtraStride = 4096;  // > max plausible links per cell
  int link_idx = 0;
  for (const auto& [info, link] : std::views::zip(link_infos, links)) {
    if (!info.relaxed) {
      continue;
    }
    if (info.fixing_row == RowIndex {unknown_index}) {
      continue;
    }
    // ÷ κ: legacy price unit (`RelaxedVarInfo::price_scale`); the
    // slack-cost filter below is divided by the same κ.
    const double pi = -duals[info.fixing_row] / info.price_scale;

    // A degenerate basis at the elastic feasibility boundary can make
    // the Phase-4 re-solve report optimal while returning NaN duals
    // (observed 2026-07-02, ~1-in-3 on the ElasticFilterMode fixture).
    // The magnitude filter below does NOT exclude NaN — IEEE 754 makes
    // `abs(NaN) < eps` false — so guard explicitly or the NaN lands in
    // the fcut row and wedges the solver.  Skipping the link only
    // weakens this fcut, exactly like the eps filter.
    if (!std::isfinite(pi)) {
      SPDLOG_WARN(
          "build_multi_cuts: non-finite dual pi={} at fixing row {} — "
          "link {} skipped",
          pi,
          static_cast<int>(info.fixing_row),
          link_idx);
      continue;
    }

    // Per-link slack cost — read from the clone's slack columns so
    // the filter threshold automatically picks up whatever
    // ``relax_fixed_state_variable`` set, including the asymmetric
    // ``sdn`` upward bias (``slack_cost_sdn = penalty × (1 + 1e-3)``)
    // and any future ``var_scale``-aware pricing (e.g.
    // ``penalty × var_scale`` for per-physical-unit cost).
    //
    // **Unit alignment with ``pi``**: ``pi = -duals[fixing_row]`` is
    // returned by ``get_row_dual()`` which delivers *physical* duals
    // (raw_dual × row_scale × … — see LinearInterface).
    // ``get_col_cost_raw()`` returns raw-LP-space costs.  We promote
    // the raw cost to physical via ``cost_phys = raw_cost ×
    // get_col_scale(col)``.  For the slack columns this is a no-op
    // today (they were added with the default ``col_scale = 1``),
    // but writing the conversion explicitly keeps the comparison
    // dimensionally consistent and robust if a future change ever
    // assigns a non-unit scale to slack columns (e.g. ruiz
    // equilibration).
    //
    // The dual ``pi`` is bounded by ``[-slack_cost_sdn_phys,
    // +slack_cost_sup_phys]`` at the elastic optimum, so a
    // meaningful "non-trivial pi" threshold scales with the larger
    // of the two physical slack costs.  ``default_penalty = 1.0``
    // matches the PLP convention (``osicallsc.cpp:658``: ``obj=1.0``
    // flat) and is the fallback when either slack column is absent
    // (defensive — normally both slacks are added by
    // ``relax_fixed_state_variable``).
    constexpr double default_penalty = 1.0;
    const auto slack_cost_phys =
        [&col_costs, &elastic](ColIndex slack_col) noexcept -> double
    {
      if (slack_col == ColIndex {unknown_index}) {
        return default_penalty;
      }
      const double col_scale = elastic.clone.get_col_scale(slack_col);
      return std::abs(col_costs[slack_col]) * col_scale;
    };
    const double slack_cost_sup = slack_cost_phys(info.sup_col);
    const double slack_cost_sdn = slack_cost_phys(info.sdn_col);
    const double slack_cost_max =
        std::max(slack_cost_sup, slack_cost_sdn) / info.price_scale;

    // `pi == 0` must be dropped explicitly: with `cut_coeff_eps = 0` (or a
    // zero slack cost) the magnitude filter is `0 < 0`, false, and the
    // implied bound `rhs / pi` below is 0/0 = NaN — a NaN cut RHS.
    if (pi == 0.0 || std::abs(pi) < cut_coeff_eps * slack_cost_max) {
      continue;
    }

    // dx = sdn_val - sup_val in slack-col raw LP units (slacks are
    // added with col_scale = 1, so raw == physical for the slack
    // itself).  Our fixing equation is `dep + sup − sdn = v̂`, so
    // at the elastic optimum `dep_clone_lp = v̂_lp + dx` where
    // `dx = sdn − sup`.  To lift `dep_clone` into physical units
    // we multiply by the state variable's var_scale (source-col
    // scale, equal to dep-col scale for shared state variables):
    //     dep_clone_phys = v̂_phys + dx · var_scale
    // Prior to 2026-04-22 this code used `v̂_phys + dx` directly,
    // silently miscomputing the cut RHS when var_scale ≠ 1 (e.g.
    // RALCO / ELTORO at √10).
    const double sup_val =
        info.sup_col != ColIndex {unknown_index} ? sol_raw[info.sup_col] : 0.0;
    const double sdn_val =
        info.sdn_col != ColIndex {unknown_index} ? sol_raw[info.sdn_col] : 0.0;
    const double dx = sdn_val - sup_val;

    // PLP-style additive low-activation filter
    // (``osicallsc.cpp:727-730``):
    //
    //   if |dx| < (|trial| + 1e-8) × cut_coeff_eps  ⇒  drop
    //
    // Filter form copied verbatim from PLP's
    // ``osi_lp_get_feasible_cut`` to preserve cut-emission parity
    // with PLP's reference implementation.  The threshold operates
    // on the slack activation ``|dx|`` directly (NOT on the cut RHS
    // contribution ``|π·dx|``), so its scale matches what PLP
    // measures and the same per-link cuts are dropped.  Replaces
    // the previous gtopt-local relative form
    // ``|π·dx| < 0.1 × cut_coeff_eps × (|π·v̂| + cut_coeff_eps)``
    // which over-filtered when ``|π|`` was small (the dual is
    // dimensioned with the slack cost; tiny ``|π|`` could survive
    // PLP's filter but be killed by the relative form).  ``+1e-8``
    // offset keeps the bound finite at ``trial = 0``.
    if (std::abs(dx) < (std::abs(link.trial_value) + 1e-8) * cut_coeff_eps) {
      continue;
    }

    // Lift dx (slack-col raw LP units) to physical via the dep column's
    // *effective* LP-to-physical scale, which includes any ruiz-added
    // factor on top of the user's `var_scale`.  Using `link.var_scale`
    // alone silently miscomputes the cut RHS under ruiz equilibration
    // (observed on the large hydrothermal case: elastic clone declared
    // infeasible because the lifted `dep_clone_phys` was off by the ruiz
    // factor).
    const double dep_scale_phys =
        elastic.clone.get_col_scale(link.dependent_col);
    const double v_hat_phys =
        ((link.state_var != nullptr) ? link.state_var->col_sol_physical() : 0.0)
        + (info.trial_nudge * dep_scale_phys);
    const double dep_clone_phys = v_hat_phys + (dx * dep_scale_phys);

    // Same degenerate re-solve can also leave NaN primal values (slack
    // activations or the trial value), and the low-activation filter above
    // does not exclude NaN either.  A NaN RHS would make the next solve of
    // the previous phase refuse the LP (validation.non_finite_fatal) or
    // wedge the solver, so skip the link like the non-finite `pi` above.
    if (!std::isfinite(dep_clone_phys)) {
      SPDLOG_WARN(
          "build_multi_cuts: non-finite cut point (trial={}, dx={}) at "
          "fixing row {} — link {} skipped",
          v_hat_phys,
          dx,
          static_cast<int>(info.fixing_row),
          link_idx);
      continue;
    }

    // Cut: pi · source_col ≥ pi · dep_clone_phys + outward ε · |rhs|
    // (signed so the perturbation is always *outward* in the cut's
    // direction — for π > 0 the cut tightens lower so add +ε, for
    // π < 0 it tightens upper so subtract ε).
    const double rhs_base = pi * dep_clone_phys;
    const double eps_term = kFactEps * std::abs(rhs_base);
    const double rhs = rhs_base + ((pi > 0.0) ? eps_term : -eps_term);

    // Defensive clamp on the IMPLIED BOUND (`rhs / pi`), not on
    // `dep_clone_phys` directly — keeps the cut feasible against the
    // source column's physical box without collapsing the cut to the
    // box edge when the elastic clone hit the bound.  Concretely:
    //   - `clamped_bound = clamp(rhs/pi, source_low, source_upp)`
    //     bounds the implied source value to the achievable range.
    //   - `clamped_rhs = pi · clamped_bound` reconstructs the RHS
    //     after clamp.
    //
    // The previous form `clamp(dep_clone_phys, …)` collapsed the cut
    // to `source ≥ source_upp` (emax-pinning) when `dx ≈ 0` and
    // `dep_clone_phys ≈ source_upp`.  The relative low-activation
    // filter above drops those degenerate cases first; with that
    // filter in place the clamp here only bites when
    // `dep_clone_phys` *legitimately* exceeds the box (e.g. ULP
    // drift from LP roundoff on the elastic side), preserving cut
    // information instead of forcing emax equality.  PLP's analogous
    // clamp is commented out (osicallsc.cpp:744-751); gtopt keeps a
    // tighter form because the LP writer is stricter about row-LHS
    // vs column-box residuals at solver tolerance.
    const double implied_bound = rhs / pi;
    const double clamped_bound =
        std::clamp(implied_bound, link.source_low, link.source_upp);
    const double clamped_rhs = pi * clamped_bound;

    // Per-cut saturation drop.  When the clamp had to bite — i.e.
    // ``implied_bound`` exited the source column's physical
    // ``[source_low, source_upp]`` box — the resulting cut is
    // mathematically equivalent to ``state >= source_upp`` (or
    // ``state <= source_low``).  Cascading that bound through the
    // master LP at the previous phase usually pins storage at emax,
    // which the upstream forward pass cannot reach with a single
    // stage of inflows + the predecessor trial — guaranteed
    // cascade-infeasibility on the next master retry.
    //
    // Drop the individual saturated cut here (not just the whole
    // family at the end of the loop).  The family-level guard
    // ``box_stats.all_upper_degenerate()`` below remains as a
    // diagnostic + cleanup for the rare case where *every* link
    // saturates; this per-cut filter handles the *partial* degeneracy
    // that currently leaks through (e.g. the large hydrothermal case single-bus
    // run with multi_cut elastic mode: 5 of 8 links saturate at emax, 3 at
    // inside-box, family kept, 5 emax-pins force infeasibility).
    //
    // Tolerance is relative to the box width to absorb LP solver
    // ULP drift on the elastic side without false-dropping legitimate
    // cuts that happen to sit close to (but inside) the box edge.
    //
    // **Unbounded side handling**: ``source_upp`` and ``source_low``
    // can carry sentinel values for "no bound" — typically
    // ``+DblMax`` / ``-DblMax`` (= 1e308 in this build's solver
    // infinity) or smaller-but-still-huge numbers like ``1e30`` that
    // bypass the LP scaler.  A naive ``box_width = source_upp -
    // source_low`` then evaluates to ~2e308, and ``1e-9 × box_width``
    // dwarfs every realistic ``implied_bound``, so the saturation
    // check would fire on *every* cut and silently disable the entire
    // multi-cut path.  Two guards:
    //
    //   1. ``kInfThreshold = 0.5 × DblMax`` — anything past this on
    //      either side is effectively unbounded; skip the saturation
    //      check on that side (a cut with ``implied_bound`` headed to
    //      ±inf is genuinely degenerate, but the clamp-then-rebuild
    //      path already produces nonsense for it; the family-level
    //      diagnostic still catches the all-degenerate case).
    //   2. ``box_width`` is capped at 1e15 before scaling so the
    //      tolerance stays sensible even when one side is bounded
    //      and the other is at ±DblMax (one-sided box).
    constexpr double kInfThreshold = 0.5 * LinearProblem::DblMax;
    const bool upper_bounded = link.source_upp < kInfThreshold;
    const bool lower_bounded = link.source_low > -kInfThreshold;
    const double raw_width = link.source_upp - link.source_low;
    const double bounded_width = std::min(raw_width, 1e15);
    const double box_width = std::max(1.0, bounded_width);
    // Tolerance kept very tight — first-backtrack cuts (niter=1, the
    // common case) carry FactEps perturbation
    // ``eps_factor = 1e-10`` so ``implied_bound`` exceeds
    // ``source_upp`` by ``eps_factor × source_upp ≈ 1e-7`` for
    // typical LP-space values (~1e3).  A 1e-9 relative tolerance was
    // too lax and missed those near-saturation cases — observed on
    // the large hydrothermal case single-bus where the multi_cut path emitted
    // 7/8 cuts pinning ELTORO/RAPEL/CIPRESES/PEHUENCHE/PANGUE/RALCO/COLBUN at
    // their LP-space ``source_upp`` exactly post-clamp, but pre-clamp
    // ``implied_bound`` only edged past the bound by 1e-7 — below
    // ``box_eps = 1.766e-6`` for a 1766-wide ELTORO box.  1e-12 keeps
    // the filter firmly above LP solver ULP drift (~1e-15) without
    // letting saturated cuts through.
    const double box_eps = 1e-12 * box_width;
    // Only drop when the clamp *actually bit* — i.e.
    // ``implied_bound`` was STRICTLY outside the box.  An
    // ``implied_bound`` that lands exactly on (or within ``box_eps``
    // of) ``source_upp`` is a legitimate signal that the elastic
    // optimum walked the source up to its physical max without
    // pushing past it; that cut still contributes useful information
    // (regression test
    // ``test_sddp_benders_cut.cpp::"cut RHS is not clamped to
    // source_upp"`` enforces this).  The cascade-infeasibility we
    // want to suppress is the case where ``rhs/pi`` was, say,
    // ``2 × source_upp`` pre-clamp and got pulled in by ``std::clamp``
    // — the resulting cut is mathematically equivalent to fixing
    // ``state = source_upp`` even though the elastic clone only said
    // "the LP would have liked state to grow further".  Strict ``>``
    // (not ``>=``) preserves the regression test while still cutting
    // off saturated cuts on the large hydrothermal case single-bus.
    if ((upper_bounded && implied_bound > link.source_upp + box_eps)
        || (lower_bounded && implied_bound < link.source_low - box_eps))
    {
      box_stats.tally(clamped_bound, link);
      continue;
    }

    // Per-cut unique `extra`: combine the caller's base_extra
    // (typically infeas_count) with a per-link counter so each sibling
    // multi-cut row carries a distinct ``extra`` in its context.
    // Without this, every mcut sibling shares the same CutKey and the
    // StoredCut dedup view collapses them — observed as
    // ``test_sddp_fcut_audit`` failures after the name-removal switch
    // to CutKey-based identity.
    auto sibling_context = context;
    if (has_iter_ctx) {
      auto& it_ctx = std::get<IterationContext>(sibling_context);
      std::get<3>(it_ctx) = (base_extra * kExtraStride) + link_idx;
    }

    auto cut = SparseRow {
        .lowb = clamped_rhs,
        .uppb = LinearProblem::DblMax,
        .class_name = link.class_name,
        .constraint_name = sddp_mcut_constraint_name,
        .variable_uid = link.uid,
        .context = sibling_context,
    };
    cut[link.source_col] = pi;
    cuts.push_back(std::move(cut));
    ++link_idx;

    box_stats.tally(clamped_bound, link);
  }

  if (box_stats.all_upper_degenerate()) {
    // Drop the entire family.  PLP's analogous path
    // (``osicallsc.cpp::osi_lp_get_feasible_cut``) silently emits
    // the same emax-pinning shape, but in gtopt the downstream
    // multi-cut install + retry chain cascades through every
    // upstream phase before the forward-pass attempt budget
    // exhausts (the large hydrothermal case: 28 backtracks p28→p1).  Clearing
    // ``cuts`` lets the caller in
    // ``sddp_forward_pass.cpp::forward_pass`` see "no feasibility
    // cut produced" and declare the scene infeasible immediately,
    // skipping the wasted retries.
    SPDLOG_WARN(
        "build_multi_cuts: degenerate cut family — all {} per-link "
        "cuts clamp at source_upp (top 10 %% of each box).  RHS "
        "would floor every state at its physical max; cascade-"
        "infeasibility on next master retry guaranteed.  DROPPING "
        "the family so the caller declares infeasibility cleanly. "
        "Reservoirs: [{}]",
        box_stats.total(),
        box_stats.upper_names);
    cuts.clear();
  } else if (box_stats.total() > 0 && box_stats.upper > 0) {
    SPDLOG_DEBUG(
        "build_multi_cuts: cut box-edge stats — upper={} lower={} "
        "inside={} (of {} active links) — partial degeneracy",
        box_stats.upper,
        box_stats.lower,
        box_stats.inside,
        box_stats.total());
  }

  return cuts;
}

// ─── PLP-exact feasibility cuts (`elastic_filter_mode = state_repair`) ──────

auto build_plp_feasibility_cuts(ElasticSolveResult& elastic,
                                std::span<const StateVarLink> links,
                                const LpContext& context,
                                double fact_eps) -> PlpFeasibilityCuts
{
  // PLP `plp-agrespd.f::AgrElastici` (FOneFeasRay = FALSE branch, the
  // production default) reproduced step-for-step.  See the header
  // docstring for the formula; the numbered comments below cite the
  // matching PLP routines.
  PlpFeasibilityCuts out;

  // (0) plp-fasedual.f:698-780 / plp-faseprim.f:656-714: a clone not
  // proven optimal (infeasible / unbounded / limit) means the
  // infeasibility is rooted in rows the elastic filter cannot relax —
  // no cut exists, the caller declares infeasibility.
  if (!elastic.solved) {
    out.status = PlpCutStatus::fail;
    return out;
  }

  // PLP's absolute floor 2^-36 added to every FactEPS-derived
  // tolerance (plp-agrespd.f: `eps = FactEPS + 2.0**(-36)`).
  constexpr double kTwoPowM36 = 0x1p-36;
  const double ray_eps = fact_eps + kTwoPowM36;

  const auto& link_infos = elastic.link_infos;
  const double kappa = clone_price_scale(link_infos);

  // A single-variable row is not valid when the clone optimum depends on
  // a state the clone keeps fixed at the trial (PLP has none): one
  // aggregated cut that carries it.
  if (const auto pinned =
          pinned_link_terms(elastic.clone, links, link_infos, kappa, ray_eps);
      pinned.active || !pinned.finite)
  {
    return build_elastic_recursive_cut(elastic, links, context, fact_eps);
  }

  const auto duals = elastic.clone.get_row_dual();
  const auto sol_raw = elastic.clone.get_col_sol_raw();

  // (1) Extraction pass — one (ray, rhsi) pair per relaxed link.
  struct PlpExtract
  {
    std::size_t link_idx {};
    double ray {};
    double rhsi {};
  };
  std::vector<PlpExtract> extracts;
  extracts.reserve(links.size());
  double rhs_total = 0.0;

  for (const auto idx : relaxed_fixing_link_indices(link_infos, links.size())) {
    const auto& info = link_infos[idx];
    const auto& link = links[idx];

    // ray_i = −dual(fixing_row_i).  PLP never sees NaN (its LP is
    // always solved to a simplex vertex); gtopt guards anyway — a NaN
    // dual would poison the emitted row.  Treated as ray = 0 (link
    // dropped).
    // ÷ κ: the money-priced clone is a κ-multiple of PLP's unit-cost
    // LP, so the ray (and the ray-zero threshold) stay in PLP units.
    double ray = negated_fixing_row_dual(
                     duals, info, "build_plp_feasibility_cuts", "ray zeroed")
                     .value_or(0.0)
        / kappa;
    // Ray-zero threshold (osicallsc.cpp:723): |ray| < FactEPS + 2^-36.
    if (std::abs(ray) < ray_eps) {
      ray = 0.0;
    }

    // dx = sdn − sup: the minimal RHS repair in dep-LP-raw units
    // (gtopt fixing row `dep + sup − sdn = trial` ⇒ dep_clone =
    // trial + dx; equals PLP's `sp − sn` under its row
    // `dep − sp + sn = vini` — see the sign-mapping note in the
    // ElasticCostPolicy docstring).
    const double sup_val =
        info.sup_col != ColIndex {unknown_index} ? sol_raw[info.sup_col] : 0.0;
    const double sdn_val =
        info.sdn_col != ColIndex {unknown_index} ? sol_raw[info.sdn_col] : 0.0;
    double dx = sdn_val - sup_val;

    // dx activation filter (osicallsc.cpp:727-730): a sub-tolerance
    // slack activation zeroes BOTH dx and ray — a fixing-row dual can
    // be nonzero at a degenerate vertex even when the elastic did not
    // move this state at all (the demand-row dual leaks through the
    // basic dep column), so the dx filter is what keeps untouched
    // links out of the cut set.
    if (std::abs(dx) < fact_eps * (std::abs(link.trial_value) + 1e-8)) {
      dx = 0.0;
      ray = 0.0;
    }
    if (ray == 0.0) {
      continue;
    }

    // nx_i = the minimally repaired initial state, physical space —
    // the `dep_clone_phys` convention shared with build_multi_cuts.
    // dep_scale lifts the LP-raw dx through any ruiz factor on top of
    // var_scale.  Fixture fallback (null state_var): the trial value
    // itself lifted to physical — exact for the fixtures' unit-scale
    // LPs (production always carries state_var).
    const double dep_scale = elastic.clone.get_col_scale(link.dependent_col);
    const double v_hat_phys =
        ((link.state_var != nullptr) ? link.state_var->col_sol_physical()
                                     : link.trial_value * dep_scale)
        + (info.trial_nudge * dep_scale);
    const double nx = v_hat_phys + (dx * dep_scale);
    const double rhsi = ray * nx;
    rhs_total += rhsi;

    extracts.push_back(PlpExtract {
        .link_idx = idx,
        .ray = ray,
        .rhsi = rhsi,
    });
  }

  // (2) Emission pass (plp-agrespd.f:770-815, FOneFeasRay = FALSE):
  // one single-variable row per link whose ray survives the
  // rhs_total-relative skip.  NO clamping to the state box, NO
  // saturation / degenerate-family drops, NO aggregated fallback —
  // the RHS is bound-consistent BY CONSTRUCTION (slack caps = the
  // previous phase's state box, so nx ∈ [source_low, source_upp]).
  const double deps = (1e-3 * fact_eps * std::abs(rhs_total)) + kTwoPowM36;

  // Per-sibling `extra` stamping — same CutKey-dedup scheme as
  // build_multi_cuts (all siblings share (scene, phase, iter); the
  // 4th IterationContext slot disambiguates them).
  const bool has_iter_ctx = std::holds_alternative<IterationContext>(context);
  const int base_extra =
      has_iter_ctx ? std::get<3>(std::get<IterationContext>(context)) : 0;
  constexpr int kExtraStride = 4096;  // > max plausible links per cell
  int sibling_idx = 0;

  for (const auto& ex : extracts) {
    if (std::abs(ex.ray) <= deps) {
      continue;
    }
    const auto& link = links[ex.link_idx];

    // Outward FactEPS margin (plp-agrespd.f:791): rhs += FactEPS·|rhs|
    // — unconditional (not signed by ray), exactly as PLP applies it.
    // Then clamp to the bound-level satisfiability limit: PLP's cut is
    // satisfiable at bound level BY CONSTRUCTION (slack caps = the
    // previous phase's state box ⇒ nx ∈ [source_low, source_upp]), but
    // when the repair lands exactly ON the box edge the margin would
    // push the RHS an epsilon PAST it (ray>0: above ray·source_upp;
    // ray<0: above ray·source_low) — presolve then declares the row
    // bound-infeasible (observed on the 2y case: repaired state at the
    // box top). min() restores the invariant without weakening any
    // interior cut.
    const double bound_limit =
        ex.ray > 0.0 ? ex.ray * link.source_upp : ex.ray * link.source_low;
    const double rhs =
        std::min(ex.rhsi + (fact_eps * std::abs(ex.rhsi)), bound_limit);

    auto sibling_context = context;
    if (has_iter_ctx) {
      auto& it_ctx = std::get<IterationContext>(sibling_context);
      std::get<3>(it_ctx) = (base_extra * kExtraStride) + sibling_idx;
    }

    auto cut = SparseRow {
        .lowb = rhs,
        .uppb = LinearProblem::DblMax,
        .class_name = link.class_name,
        .constraint_name = sddp_plpcut_constraint_name,
        .variable_uid = link.uid,
        .context = sibling_context,
    };
    cut[link.source_col] = ex.ray;
    out.cuts.push_back(std::move(cut));
    ++sibling_idx;
  }

  // (3) Status: clone optimal + zero rows ⇒ HOLGURAS (PLP IStat = −1
  // — the elastic repaired feasibility without moving any state).
  out.status =
      out.cuts.empty() ? PlpCutStatus::holguras : PlpCutStatus::cuts_added;

  SPDLOG_DEBUG(
      "build_plp_feasibility_cuts: {} link(s) extracted, {} cut(s) "
      "emitted (rhs_total={:.6e}, deps={:.3e}, fact_eps={:.1e}) — {}",
      extracts.size(),
      out.cuts.size(),
      rhs_total,
      deps,
      fact_eps,
      out.status == PlpCutStatus::cuts_added ? "CUTS_ADDED" : "HOLGURAS");

  return out;
}

// ─── Recursive feasibility cut (`elastic_filter_mode = elastic_recursive`) ───

auto build_elastic_recursive_cut(ElasticSolveResult& elastic,
                                 std::span<const StateVarLink> links,
                                 const LpContext& context,
                                 double fact_eps) -> PlpFeasibilityCuts
{
  // Füllner & Rebennack (SIAM Review 67(3), 2025, doi:10.1137/23M1575093) §17.1
  // — see the header docstring for the full mapping (h_t ↔ trial RHS of the
  // fixing rows, α^f_r ↔ b_r of the elasticized cut rows) and the
  // strong-duality argument that the eq. (17.3) intercept
  // `σᵀh_t + ωᵀα^f` (+ gtopt's column-box folds) equals the clone
  // optimum V(v̂) rebased at the trial:
  //
  //     Σ_i σ_i·x_i ≥ Σ_i σ_i·v̂_i + V(v̂)
  //
  // Solver-independent by construction: ordinary optimal duals +
  // objective value only, never an infeasibility-ray API.
  PlpFeasibilityCuts out;

  // (0) Clone not proven optimal ⇒ the infeasibility is rooted in
  // rows the filter cannot relax (a HARD non-cut row) — no cut
  // exists; the caller declares the scene infeasible.  With the
  // §17.2 `+ I z` term in place this can no longer be caused by an
  // installed feasibility-cut row.
  if (!elastic.solved) {
    out.status = PlpCutStatus::fail;
    return out;
  }

  // Same absolute floor as the PLP-exact builder: 2⁻³⁶ added to the
  // FactEPS-derived zero-guard.
  constexpr double kTwoPowM36 = 0x1p-36;
  const double dual_eps = fact_eps + kTwoPowM36;

  const auto duals = elastic.clone.get_row_dual();
  const auto sol_raw = elastic.clone.get_col_sol_raw();
  const auto& link_infos = elastic.link_infos;
  // rc_strip (Theorem 2 of the review): raw reduced
  // costs of the dependent columns and their clone bounds.  The fixing
  // row is LP-raw with unit coefficients and row scale 1, so
  // rc_raw(dep)·scale_objective is in the σ_view units:
  // rc = σ − aᵀλ = μˡ − μᵘ.
  const auto rc_raw = elastic.rc_strip ? elastic.clone.get_col_cost_raw()
                                       : std::span<const double> {};
  const auto dep_low_raw = elastic.rc_strip ? elastic.clone.get_col_low_raw()
                                            : std::span<const double> {};
  const auto dep_upp_raw = elastic.rc_strip ? elastic.clone.get_col_upp_raw()
                                            : std::span<const double> {};
  const double rc_view_factor = elastic.clone.scale_objective();

  // V(v̂): the Phase-1 optimum (original objective zeroed; physical
  // sup/sdn/z costs) — the minimum total PHYSICAL violation needed to
  // restore feasibility at the trial.  `get_obj_value()` returns the
  // same scale_objective-folded convention as the `get_row_dual()`
  // view, so σ·v̂ and V compose consistently.
  //
  // `− get_obj_constant()`: defense-in-depth against the objective
  // CONSTANT leaking into the intercept.  `elastic_filter_solve`
  // already zeroes the clone's offset alongside the column
  // coefficients (so this subtraction is a no-op on every production
  // path), but the intercept formula is only correct for the
  // pure-slack objective — a live offset (e.g. the demand-fail
  // baseline, ~1.7e8/phase on the 2-yr case) would inflate every frcut
  // RHS by that constant and compound additively from phase to phase.
  // ÷ κ (`clone_price_scale`): the clone is priced in money, κ × the
  // §17.2 unit objective; σ, ω and V all carry κ, the cut is the unit
  // cut (the installed cuts the z slacks relax are in that form).
  const double kappa = clone_price_scale(link_infos);
  const double v_gap =
      (elastic.clone.get_obj_value() - elastic.clone.get_obj_constant())
      / kappa;

  auto cut = SparseRow {
      .lowb = 0.0,
      .uppb = LinearProblem::DblMax,
      .class_name = sddp_alpha_class_name,
      .constraint_name = sddp_frcut_constraint_name,
      .context = context,
  };

  double rhs = v_gap;
  int n_coeffs = 0;
  // Maximum achievable LHS of the emitted cut over the previous
  // phase's PHYSICAL state box — accumulated per emitted link for the
  // post-margin satisfiability clamp below.  A link unbounded in the
  // cut's tightening direction disables the clamp (the box max is
  // +inf, so any finite RHS is satisfiable).
  double box_top_lhs = 0.0;
  bool box_top_bounded = true;
  constexpr double kInfThreshold = 0.5 * LinearProblem::DblMax;
  for (const auto idx : relaxed_fixing_link_indices(link_infos, links.size())) {
    const auto& info = link_infos[idx];
    const auto& link = links[idx];

    // σ_i = −dual(fixing_row_i) — same sign convention as
    // `build_feasibility_cut_physical` (σ > 0 ⇔ the clone wants the
    // state to INCREASE).  A non-finite dual skips the link.
    const auto sigma = negated_fixing_row_dual(
        duals, info, "build_elastic_recursive_cut", "link skipped");
    if (!sigma) {
      continue;
    }
    // ÷ κ (`clone_price_scale`): the unit-cut view, like V and ω.
    double sigma_view = *sigma / kappa;
    // rc_strip: σ' = σ − rc(dep), intercept + μˡ·(v̂ − l) + μᵘ·(u − v̂)
    // (LP-raw state units; zero for an edge state).  The stripped cut
    // is valid on the phase rows alone; the dense one is it plus
    // μ·(box rows), so it is never weaker.  A side without a finite
    // bound has no multiplier to strip.
    double rc_rhs_view = 0.0;
    if (elastic.rc_strip) {
      const auto dep = link.dependent_col;
      const double rc = rc_raw[dep] * rc_view_factor / kappa;
      const double trial_lp = link.trial_value + info.trial_nudge;
      if (rc > 0.0 && !elastic.clone.is_neg_inf(dep_low_raw[dep])) {
        rc_rhs_view = rc * (trial_lp - dep_low_raw[dep]);
        sigma_view -= rc;
      } else if (rc < 0.0 && !elastic.clone.is_pos_inf(dep_upp_raw[dep])) {
        rc_rhs_view = -rc * (dep_upp_raw[dep] - trial_lp);
        sigma_view -= rc;
      }
    }
    if (sigma_view == 0.0) {
      rhs += rc_rhs_view;
      continue;
    }

    // σ_view is ∂obj/∂trial_LP (the fixing row is LP-raw).  Emit the
    // per-PHYSICAL-unit coefficient σ_view / col_scale(dep) so that
    // `σ_phys·x_phys` chains exactly (σ_view·Δtrial_LP ≡
    // σ_phys·Δtrial_phys); the paired RHS term uses
    // σ_phys·v̂_phys = σ_view·trial_LP.  Under unit scale (every
    // fixture) this equals the incumbent view-dual convention.
    const double dep_scale = elastic.clone.get_col_scale(link.dependent_col);
    const double sigma_phys =
        (dep_scale != 0.0) ? sigma_view / dep_scale : sigma_view;
    const double v_hat_phys =
        ((link.state_var != nullptr) ? link.state_var->col_sol_physical()
                                     : link.trial_value * dep_scale)
        + (info.trial_nudge * dep_scale);

    // Zero-guard drop (review G5 of): removing the term
    // σ_i·(x_i − v̂_i) from `Σ σ·(x − v̂) ≥ V` stays valid only when the
    // RHS gives up the term's maximum over the source box,
    // max(σ_i·(upp − v̂), σ_i·(low − v̂)) ≥ 0.  An unbounded side keeps
    // the coefficient instead.
    if (std::abs(sigma_view) < dual_eps) {
      const double hi = sigma_phys * (link.source_upp - v_hat_phys);
      const double lo = sigma_phys * (link.source_low - v_hat_phys);
      if (std::abs(link.source_upp) < kInfThreshold
          && std::abs(link.source_low) < kInfThreshold)
      {
        rhs += rc_rhs_view - std::max({hi, lo, 0.0});
        continue;
      }
    }

    cut[link.source_col] = sigma_phys;
    rhs += (sigma_phys * v_hat_phys) + rc_rhs_view;
    ++n_coeffs;

    // Track the box-top LHS of the growing cut (physical units): for
    // σ > 0 the maximising state sits at source_upp, for σ < 0 at
    // source_low.
    const double edge = sigma_phys > 0.0 ? link.source_upp : link.source_low;
    if (std::abs(edge) >= kInfThreshold) {
      box_top_bounded = false;
    } else {
      box_top_lhs += sigma_phys * edge;
    }
  }

  // States the clone keeps fixed at the trial: σ = −rc / κ.
  const auto pinned =
      pinned_link_terms(elastic.clone, links, link_infos, kappa, dual_eps);
  if (!pinned.finite) {
    out.status = PlpCutStatus::holguras;
    return out;
  }
  for (const auto& term : pinned.terms) {
    const auto& link = links[term.link_idx];
    cut[link.source_col] += term.sigma;
    ++n_coeffs;
    const double edge = term.sigma > 0.0 ? link.source_upp : link.source_low;
    if (std::abs(edge) >= kInfThreshold) {
      box_top_bounded = false;
    } else {
      box_top_lhs += term.sigma * edge;
    }
  }
  rhs += pinned.rhs;

  // ω_r diagnostics on the elasticized cut rows.  The ω_r·b_r fold is
  // already CONTAINED in V (strong duality — the poisoned rows'
  // residual violation Σ ω_r·z*_r is the z-part of the objective), so
  // ω is NOT added to the RHS again; it is surfaced here so operators
  // can see how much of the gap came from relaxing installed cuts.
  double omega_fold = 0.0;
  int n_omega = 0;
  for (const auto& fi : elastic.fcut_infos) {
    if (fi.row == RowIndex {unknown_index}
        || fi.z_col == ColIndex {unknown_index})
    {
      continue;
    }
    const double omega = duals[fi.row] / kappa;
    if (!std::isfinite(omega)) {
      SPDLOG_WARN(
          "build_elastic_recursive_cut: non-finite dual {} at "
          "elasticized fcut row {} — ignored (fold is carried by V)",
          omega,
          static_cast<int>(fi.row));
      continue;
    }
    const double z_val = sol_raw[fi.z_col];
    if (std::abs(omega) >= dual_eps && z_val > 0.0) {
      omega_fold += omega * z_val;
      ++n_omega;
    }
  }

  // Clone optimal but no state sensitivity survives the zero-guard ⇒
  // no valid state cut exists (PLP "holguras" semantics — the elastic
  // repaired feasibility without implicating any state variable).
  if (n_coeffs == 0) {
    // σ = 0 with V > 0 is not slack noise: the cut would read 0 ≥ V, a
    // certificate that the phase is infeasible for EVERY incoming state
    // with the installed cuts (review of).
    if (v_gap > dual_eps) {
      SPDLOG_WARN(
          "build_elastic_recursive_cut: no state sensitivity but V={:.6e} "
          "> 0 — the phase is infeasible for every incoming state "
          "(certificate 0 >= V)",
          v_gap);
    }
    out.status = PlpCutStatus::holguras;
    return out;
  }

  // Outward FactEPS-relative margin — same convention as the
  // state_repair builder (plp-agrespd.f:791) — followed by the
  // aggregated mirror of state_repair's `bound_limit` min(): when the
  // UNmargined intercept was satisfiable at the box top, the margin
  // must not push it past the edge (presolve would then declare the
  // master row bound-infeasible and force a guaranteed deeper
  // backtrack).  The clamp deliberately does NOT touch an intercept
  // that already exceeds the box-top LHS BEFORE the margin — that is
  // the exact §17.3 unreachability proof (e.g. a folded downstream
  // cut whose requirement no box state can meet; see the kill-chain
  // pin in test_elastic_recursive_cuts.cpp) and weakening it would
  // discard the recursion's information.  Diagnosed as a WARN so
  // operators can see genuinely box-unreachable events.
  //
  // The margin is relative to V, the cut's own violation at the trial,
  // not to |rhs| = |σ·v̂ + V| (review G4 of): on Colombia
  // s3 p43 fact_eps·|rhs| = 2.6e-5 hm3 exceeded V = 1.2e-5 hm3, so most
  // of the "violation" was margin cutting feasible states.
  const double rhs_margin = rhs + (fact_eps * std::abs(v_gap));
  if (box_top_bounded && rhs <= box_top_lhs) {
    rhs = std::min(rhs_margin, box_top_lhs);
  } else {
    if (box_top_bounded) {
      SPDLOG_WARN(
          "build_elastic_recursive_cut: intercept {:.6e} exceeds the "
          "box-top LHS {:.6e} ({} coeff(s), V={:.6e}) — downstream "
          "unreachable from every previous-phase state; the master "
          "re-solve will backtrack another level",
          rhs,
          box_top_lhs,
          n_coeffs,
          v_gap);
    }
    rhs = rhs_margin;
  }
  cut.lowb = rhs;

  out.cuts.push_back(std::move(cut));
  out.status = PlpCutStatus::cuts_added;

  SPDLOG_DEBUG(
      "build_elastic_recursive_cut: 1 aggregated cut ({} sigma coeff(s), "
      "rhs={:.6e}, V={:.6e}, omega-fold={:.6e} over {} active z row(s), "
      "fact_eps={:.1e})",
      n_coeffs,
      rhs,
      v_gap,
      omega_fold,
      n_omega,
      fact_eps);

  return out;
}

// ─── Cut averaging ──────────────────────────────────────────────────────────
//
// `average_benders_cut` and `accumulate_benders_cuts` were removed
// 2026-07-08 together with the invalid `broadcast_mean` / `accumulate`
// cut-sharing modes (their only production callers).  The aperture
// expected-cut path keeps `weighted_average_benders_cut` below.

auto weighted_average_benders_cut(const std::vector<SparseRow>& cuts,
                                  const std::vector<double>& weights)
    -> SparseRow
{
  if (cuts.empty()) {
    return {};
  }
  if (cuts.size() != weights.size()) {
    SPDLOG_WARN(
        "weighted_average_benders_cut: cuts.size()={} != weights.size()={}, "
        "returning empty cut",
        cuts.size(),
        weights.size());
    return {};
  }

  // Compute the total weight for normalisation
  double total_weight = 0.0;
  for (const double w : weights) {
    total_weight += w;
  }

  if (total_weight <= 0.0) {
    return {};
  }

  // Single-cut shortcut (avoid unnecessary work)
  if (cuts.size() == 1) {
    return cuts.front();
  }

  flat_map<ColIndex, double> avg_coeffs;
  map_reserve(avg_coeffs, cuts.front().cmap.size());
  double avg_rhs = 0.0;

  for (const auto& [cut, weight] : std::views::zip(cuts, weights)) {
    const double w = weight / total_weight;
    avg_rhs += w * cut.lowb;
    for (const auto& [col, coeff] : cut.cmap) {
      avg_coeffs[col] += w * coeff;
    }
  }

  auto result = SparseRow {
      .lowb = avg_rhs,
      .uppb = LinearProblem::DblMax,
      .scale = cuts.front().scale,
  };

  for (const auto& [col, coeff] : avg_coeffs) {
    result[col] = coeff;
  }

  return result;
}

auto probability_weighted_benders_cut(const std::vector<SparseRow>& cuts,
                                      const std::vector<double>& weights)
    -> SparseRow
{
  if (cuts.empty()) {
    return {};
  }
  if (cuts.size() != weights.size()) {
    SPDLOG_WARN(
        "probability_weighted_benders_cut: cuts.size()={} != "
        "weights.size()={}, returning empty cut",
        cuts.size(),
        weights.size());
    return {};
  }

  flat_map<ColIndex, double> sum_coeffs;
  map_reserve(sum_coeffs, cuts.front().cmap.size());
  double sum_rhs = 0.0;
  for (const auto& [cut, weight] : std::views::zip(cuts, weights)) {
    sum_rhs += weight * cut.lowb;
    for (const auto& [col, coeff] : cut.cmap) {
      sum_coeffs[col] += weight * coeff;
    }
  }

  auto result = SparseRow {
      .lowb = sum_rhs,
      .uppb = LinearProblem::DblMax,
      .scale = cuts.front().scale,
  };
  for (const auto& [col, coeff] : sum_coeffs) {
    result[col] = coeff;
  }
  return result;
}

// ─── BendersCut class ────────────────────────────────────────────────────────

auto BendersCut::elastic_filter_solve(
    const LinearInterface& li,
    std::span<const StateVarLink> links,
    double penalty,
    const SolverOptions& opts,
    const ElasticCostPolicy& cost_policy,
    std::span<const RowIndex> elastic_fcut_rows)
    -> std::optional<ElasticSolveResult>
{
  if (m_pool_ == nullptr) {
    // No pool available: delegate directly to the free function.
    auto result = gtopt::elastic_filter_solve(
        li, links, penalty, opts, cost_policy, elastic_fcut_rows);
    if (result.has_value()) {
      m_infeasible_cut_count_.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
  }

  // Clone route — mirror the free `elastic_filter_solve` gating so
  // both elastic paths (single/multi via this method, chinneck via
  // the free function) pick up the parallel-safe manual+replay route
  // under the same conditions.  See the free function for the full
  // rationale; in short: when a snapshot is hydrated AND the replay
  // buffer is being populated (low_memory != off), `clone_from_flat`
  // builds the clone via `CPXcreateprob` + `CPXaddrows` on a freshly-
  // opened solver env (no `CPXcloneprob`, no global mutex, parallel-
  // safe across N forward-pass workers), then replays α + cuts +
  // pinned bounds onto the clone.  Falls back to native `clone()` —
  // itself process-globally serialised since `fe2ed42d` — when
  // either pre-condition fails.
  // `has_decompressed_snapshot()` is the right gate (not just
  // `has_snapshot_data()`): under `LowMemoryMode::compress` the
  // snapshot is held compressed between iterations.  After
  // `reconstruct_backend` runs (lazy on first solve), the flat_lp
  // vectors are cleared and only the compressed buffer remains —
  // `clone_from_flat` would throw "source flat LP is not decompressed".
  // Falling back to native `clone()` here is correct: it reads from the
  // live backend, which has the full LP regardless of snapshot
  // compression state.
  const bool can_use_manual = li.has_decompressed_snapshot()
      && li.low_memory_mode() != LowMemoryMode::off;
  auto cloned = can_use_manual
      ? li.clone_from_flat(LinearInterface::CloneKind::shallow)
      : li.clone(LinearInterface::CloneKind::shallow);

  // Chinneck Phase-1 feasibility LP — zero every original objective
  // coefficient, exactly like the free `elastic_filter_solve` (see the
  // long rationale there).  This pooled path historically SKIPPED the
  // zeroing, silently leaking dispatch opex into the clone objective
  // and the fixing-row duals whenever a work pool was set (production
  // SDDP always sets one) — divergent from both the free function and
  // every consumer's documented contract ("the clone carries a
  // Chinneck Phase-1 objective", sddp_forward_pass.cpp).  The
  // elastic_recursive intercept additionally reads the clone OPTIMUM as
  // the feasibility gap V, which requires the pure-slack objective.
  const auto ncols = static_cast<size_t>(cloned.get_numcols());
  const std::vector<double> zeros(ncols, 0.0);
  cloned.set_obj_coeffs_raw(zeros);

  // Clear the objective CONSTANT too — mirrors the free
  // `elastic_filter_solve` (see the long rationale there): the
  // solver-native offset (demand-fail Option-A baseline, boundary-cut
  // c̄, …) is part of the original objective and would otherwise leak
  // into `get_obj_value()`, inflating the elastic_recursive intercept V
  // by ~1.7e8/phase on the 2-yr case (the p52→p0 RHS runaway).
  if (const double obj_c = cloned.get_obj_constant(); obj_c != 0.0) {
    cloned.add_obj_constant(-obj_c);
  }

  ElasticSolveResult result;

  // One bulk pass: see the free `elastic_filter_solve` for the
  // backend-call-count rationale.
  result.link_infos =
      apply_relaxations_bulk(cloned, links, penalty, cost_policy);

  const bool modified = std::ranges::any_of(
      result.link_infos, [](const auto& info) { return info.relaxed; });
  if (!modified) {
    return std::nullopt;
  }

  // Resolve the clone IN-THREAD — this method is itself called from a
  // forward-pass pool task (`sddp_forward_pass.cpp` → `elastic_solve` →
  // here), so submitting the clone-resolve back into the same pool would
  // create a recursive-submit deadlock: the parent forward-pass worker
  // would block on `fut.get()` for a child the pool's memory-throttle
  // gate cannot dispatch, so all parent workers wedge on their nested
  // futures, no `tasks_active_` decrement ever happens, and the pool
  // never recovers (the plain-variant hydrothermal case hang fingerprint, gdb
  // thread dump 2026-05-08: 13/96 workers parked in `__atomic_futex_wait_until`
  // two frames below `BendersCut::elastic_filter_solve`).
  //
  // Running the resolve in-thread costs nothing in parallelism — the
  // forward-pass worker would have been blocked on `fut.get()` for the
  // duration of the solve anyway.  It removes the deadlock class
  // entirely: the parent task simply executes the LP solve as part of
  // its own body and returns normally, decrementing `tasks_active_` as
  // expected, freeing the slot for other work, releasing memory.  Pool-
  // level CPU/active-worker monitoring no longer sees the elastic solve
  // as a discrete task — that's an acceptable trade-off (the elastic
  // path is rare, ~1 in 100+ forward solves on convergent runs).
  // Installed feasibility-cut rows hard, z only as the fallback (see
  // the free function).
  bool solved = solve_elastic_clone_fcut_hard_first(
      cloned,
      elastic_fcut_rows,
      cost_policy.fcut_z_factor * clone_price_scale(result.link_infos),
      opts,
      result);
  if (solved) {
    solved = elastic_second_pass(cloned, opts, cost_policy, result);
  }
  result.rc_strip = cost_policy.edge_rc_strip;

  if (solved && cost_policy.edge_nudge > 0.0 && !cost_policy.edge_nudge_final) {
    if (const auto water = edge_nudge_water(cloned, result.link_infos);
        water.consumed())
    {
      return retry_consumed_nudge(cost_policy,
                                  water,
                                  opts,
                                  [&](const ElasticCostPolicy& policy)
                                  {
                                    return this->elastic_filter_solve(
                                        li,
                                        links,
                                        penalty,
                                        elastic_retry_options(opts, policy),
                                        policy,
                                        elastic_fcut_rows);
                                  });
    }
  }

  if (solved) {
    m_infeasible_cut_count_.fetch_add(1, std::memory_order_relaxed);
    SPDLOG_TRACE(
        "BendersCut::elastic_filter_solve: solved clone in-thread "
        "(obj={:.4f}), total_infeasible_cuts={}",
        cloned.get_obj_value(),
        m_infeasible_cut_count_.load(std::memory_order_relaxed));
    result.clone = std::move(cloned);
    return result;
  }

  // Preserve the unsolved clone so the caller can persist it for
  // post-mortem diagnostics — mirrors the free-function path which
  // always returns ``result`` (with ``solved=false``) on failure.
  // The earlier ``return std::nullopt`` here masked the elastic LP
  // from the saved-error-LP machinery in
  // ``sddp_forward_pass.cpp:641``, which made debugging
  // ``relaxed clone infeasible`` warnings impossible.
  result.solved = false;
  result.clone = std::move(cloned);
  return result;
}

auto BendersCut::build_feasibility_cut(const LinearInterface& li,
                                       ColIndex alpha_col,
                                       std::span<const StateVarLink> links,
                                       double penalty,
                                       const SolverOptions& opts,
                                       double /*scale_alpha*/,
                                       double /*scale_objective*/)
    -> std::optional<FeasibilityCutResult>
{
  auto elastic = this->elastic_filter_solve(li, links, penalty, opts);
  if (!elastic.has_value()) {
    return std::nullopt;
  }

  // See the free-function `build_feasibility_cut` above for rationale.
  auto cut = build_benders_cut_physical(
      alpha_col, links, elastic->clone, elastic->clone.get_obj_value());

  return FeasibilityCutResult {
      .cut = std::move(cut),
      .elastic = std::move(*elastic),
  };
}

}  // namespace gtopt
