/**
 * @file      capacity_object_lp.cpp
 * @brief     Implementation of capacity-constrained object LP formulation
 * @date      Sat May 31 09:00:14 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the linear programming formulation for objects
 * with capacity constraints, including capacity expansion, cost tracking,
 * and output generation.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <stdexcept>

#include <gtopt/annual_discount_rate.hpp>
#include <gtopt/build_lifetime.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/capital_recovery.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>  // sc.system().scene() needs the full definition

namespace gtopt
{

namespace
{

/// Share of a build left after @p hours at the yearly derating @p rate.
[[nodiscard]] double capacity_retention(double rate, double hours)
{
  return rate == 0.0
      ? 1.0
      : std::pow(std::max(0.0, 1.0 - rate), hours / hours_per_year);
}

}  // namespace

double CapacityObjectBase::annual_capcost_at(StageUid stage_uid,
                                             double social_rate) const
{
  if (const auto annual = m_annual_capcost_.at(stage_uid)) {
    return *annual;
  }
  const auto overnight = m_overnight_capcost_.at(stage_uid);
  if (!overnight) {
    return 0.0;
  }
  return annuity_from_overnight(*overnight,
                                m_wacc_.at(stage_uid).value_or(social_rate),
                                m_economic_life_.at(stage_uid));
}

bool CapacityObjectBase::add_to_lp(SystemContext& sc,
                                   std::string_view ampl_class,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   LinearProblem& lp)
{
  if (!scenario.is_first()) {
    return true;
  }

  const auto stage_uid = stage.uid();

  // Per-scene probability weight for the capacity carrying-cost (CAPEX)
  // coefficients.  Capacity columns are added ONCE per scene (the
  // `scenario.is_first()` guard above), but the objective must still fold
  // the SAME probability mass the dispatch/OPEX coefficients carry, or the
  // carrying charge is mis-weighted relative to dispatch.
  //
  //   * Monolithic LP: `scene_array` is empty → a single synthetic scene
  //     (`count_scenario = dynamic_extent`) holds EVERY scenario, whose
  //     `probability_factor` values sum to 1.0 → `scene_prob = 1.0`.  This
  //     reproduces the previous `stage_ecost(stage, 1.0)` behaviour exactly.
  //   * Per-scene SDDP LP: each scene holds its own scenario(s) carrying the
  //     GLOBALLY-normalized weight p_s (one scenario per scene → p_s, e.g.
  //     0.5), so dispatch folds by p_s via `block_ecost`; folding CAPEX by
  //     the same `scene_prob = p_s` keeps carrying cost and dispatch on the
  //     same probability footing.  Summed across scenes
  //     (`compute_iteration_bounds` is a plain sum) the carrying charge
  //     reconstitutes exactly once — matching the extensive form.
  //
  // `SceneLP::probability_factor()` sums the (active) scenarios in the
  // scene; the bound `SystemLP` exposes the scene for the current
  // (scene, phase) cell.
  const auto scene_prob = sc.system().scene().probability_factor();

  const auto stage_expcap = m_expcap_.at(stage_uid).value_or(0.0);
  const auto stage_expmod = m_expmod_.at(stage_uid).value_or(0.0);
  const auto stage_maxexpcap = stage_expcap * stage_expmod;
  // An unset `capacity` means "unbounded" for a fixed element.  On an
  // element MARKED for expansion (expcap·expmod > 0 in any stage) it
  // means no fixed capacity: what the element has is only what its
  // expansion builds (capainst = expcap·expmod, ≤ capmax), so the base
  // is 0 in every stage — before the first expansion stage too, where
  // the element has nothing yet (`capacity_and_col` reports 0 there).
  // An unbounded base would put the capainst lower bound at +inf.
  m_expansion_marked_ =
      std::ranges::any_of(sc.simulation().stages(),
                          [&](const auto& s)
                          {
                            return m_expcap_.at(s.uid()).value_or(0.0)
                                * m_expmod_.at(s.uid()).value_or(0.0)
                                > 0.0;
                          });
  const auto stage_capacity = capacity_at(
      stage, m_expansion_marked_ ? 0.0 : std::numeric_limits<double>::max());
  // Default ceiling of the installed capacity (no `capmax`): the existing
  // capacity plus the LARGEST expansion `expcap·expmod` offered in this
  // stage or any earlier one (global stage order, across phases).  It is
  // the documented `C + M·m̄` of a scalar `expmod` (identical LP there and
  // for any non-decreasing schedule), but a stage that offers less
  // (`expmod: [100, 0]`) no longer caps the capacity carried from the
  // earlier build: with this stage's `expcap·expmod` alone the column
  // was bounded to 0 and the carry-forward row forced the earlier build
  // to 0 too (#1152).
  const auto max_offered_expcap = [&]
  {
    double offered = stage_maxexpcap;
    for (const auto& s : sc.simulation().stages()) {
      if (s.stage_index() > stage.stage_index()) {
        break;
      }
      offered = std::max(offered,
                         m_expcap_.at(s.uid()).value_or(0.0)
                             * m_expmod_.at(s.uid()).value_or(0.0));
    }
    return offered;
  }();
  const auto stage_capmax =
      m_capmax_.at(stage_uid).value_or(max_offered_expcap + stage_capacity);

  // Social rate: the one the stage discount factors use (simulation
  // first, then options) — the `wacc` fallback of an overnight cost.
  const auto social_rate = effective_annual_discount_rate(
      sc.simulation().simulation(), sc.options());
  // Annuity plus, when set, the fixed O&M of the expansion capacity:
  // both are yearly costs of each MW built (an unset fixed O&M leaves
  // the coefficient bit-identical).
  auto stage_annual_cost = annual_capcost_at(stage_uid, social_rate);
  if (const auto fixed_om = fixed_om_cost_at(stage_uid)) {
    stage_annual_cost += *fixed_om;
  }
  const auto stage_hour_capcost = stage_annual_cost / hours_per_year;
  auto prev_stage_capacity = stage_capacity;
  auto prev_capainst_col = std::optional<ColIndex> {};
  auto prev_capacost_col = std::optional<ColIndex> {};

  const auto [prev_stage, prev_phase] = sc.simulation().prev_stage(stage);
  if (prev_phase == nullptr) {
    if (prev_stage != nullptr) {
      prev_stage_capacity = capacity_at(*prev_stage, stage_capacity);
      prev_capainst_col = get_optvalue(capainst_cols, prev_stage->uid());
      prev_capacost_col = get_optvalue(capacost_cols, prev_stage->uid());
    }
  } else {
    if (prev_stage != nullptr) {
      // Cross-phase boundary.  Under parallel phase construction within
      // a scene, the producer-side `StateVariable` in the previous
      // phase may not yet exist when this phase runs, so we cannot
      // call `get_state_variable(prev_key)` here.  Instead we
      // determine deterministically — from this element's own
      // expansion schedules — whether the previous phase will publish
      // capainst/capacost StateVariables (publishing is sticky from
      // the first stage where `stage_maxexpcap > 0`).  When yes, we
      // allocate the dependent columns up-front and queue the
      // producer-side `add_dependent_variable` link to be resolved
      // later by `PlanningLP::tighten_scene_phase_links`.
      //
      // The scan runs over the GLOBAL stage list up to and including
      // `prev_stage`, compared by GLOBAL position (`stage_index()`).  It
      // used to compare with `prev_stage`'s position inside ITS phase,
      // which stopped the scan too early for every phase after the
      // second (an expansion stage of an intermediate phase was missed
      // and the built capacity was dropped at the boundary).
      bool prev_phase_publishes = false;
      for (const auto& s : sc.simulation().stages()) {
        if (s.stage_index() > prev_stage->stage_index()) {
          break;
        }
        const auto suid = s.uid();
        const auto se_expcap = m_expcap_.at(suid).value_or(0.0);
        const auto se_expmod = m_expmod_.at(suid).value_or(0.0);
        if (se_expcap * se_expmod > 0) {
          prev_phase_publishes = true;
          break;
        }
        if (suid == prev_stage->uid()) {
          break;
        }
      }

      // Exogenous capacity change across the phase boundary (dated
      // commissioning / retirement on an expandable element): the
      // previous stage's schedule value, exactly as within a phase.
      prev_stage_capacity = capacity_at(*prev_stage, stage_capacity);

      if (prev_phase_publishes) {
        const auto stg_ctx = make_stage_context(scenario.uid(), stage.uid());
        const auto make_dependent_col =
            [&](const std::string_view state_name,
                const std::string_view dep_name) -> ColIndex
        {
          // Dependent state column: mirrors a state variable from the
          // previous phase.  Marked is_state for SDDP cut I/O; column
          // names are available at LpNamesLevel::all, but
          // state variable I/O uses the StateVariable map (ColIndex-based)
          // directly.  The producer-side link is queued via
          // `defer_state_link` and resolved in
          // `PlanningLP::tighten_scene_phase_links` after parallel phase
          // construction joins.
          //
          // `dep_name` carries a "_prev" suffix so the LP metadata
          // differs from the stage's own capainst/capacost (added
          // below); `state_name` is the un-suffixed name used to
          // look up the publisher state variable in the previous
          // phase.
          auto col = lp.add_col({
              .is_state = true,
              .class_name = m_class_name_,
              .variable_name = dep_name,
              .variable_uid = uid(),
              .context = stg_ctx,
          });
          sc.defer_state_link(sv_key_p(scenario, *prev_stage, state_name), col);
          return col;
        };

        prev_capainst_col = make_dependent_col(CapainstName, CapainstPrevName);
        prev_capacost_col = make_dependent_col(CapacostName, CapacostPrevName);
      }
    }
  }

  if (!prev_capainst_col && stage_maxexpcap <= 0) {
    return true;
  }

  // Share of the capacity built before this stage that is still there:
  // (1 − annual_derating)^(years since the PREVIOUS stage start), this
  // stage's rate.  The carried `capainst` already holds the derating of
  // the earlier intervals, so only the last one is applied here.
  const double retention = prev_stage == nullptr
      ? 1.0
      : capacity_retention(m_annual_derating_.at(stage_uid).value_or(0.0),
                           stage.timeinit() - prev_stage->timeinit());

  const auto stg_ctx = make_stage_context(scenario.uid(), stage.uid());
  // SDDP elastic price of the installed capacity (owner decision
  // 2026-12-19: "la capacidad ya tiene su costo de inversión"): the
  // expansion cost of one MW exactly as this stage's LP books it — the
  // `capacost` row coefficient of one built MW (`stage_hour_capcost`)
  // times the `capacost` objective coefficient (probability × discount
  // × stage duration).  A direct money price, never VOLL × factor.
  // Without an investment cost the capacity is not a decision: the
  // elastic clones keep it fixed at the trial (no slack).
  const double capainst_unit_cost =
      stage_hour_capcost * CostHelper::stage_ecost(stage, 1.0, scene_prob);
  const bool capainst_relax =
      capainst_unit_cost > 0.0 && std::isfinite(capainst_unit_cost);
  const auto capainst_col = sc.add_state_col(
      lp,
      sv_key_p(scenario, stage, CapainstName),
      SparseCol {
          .lowb = stage_capacity,
          .uppb = stage_capmax,
          .cost = 0.0,
          .class_name = m_class_name_,
          .variable_name = CapainstName,
          .variable_uid = uid(),
          .context = stg_ctx,
      },
      /*var_scale=*/1.0,
      /*energy_equivalent_factor=*/0.0,
      /*elastic_relax=*/capainst_relax,
      /*elastic_unit_cost=*/capainst_relax ? capainst_unit_cost : 0.0);

  SparseRow capainst_row;
  capainst_row.class_name = m_class_name_;
  capainst_row.constraint_name = CapainstName;
  capainst_row.variable_uid = uid();
  capainst_row.context = stg_ctx;
  capainst_row[capainst_col] = -1;

  const auto capacost_col = sc.add_state_col(
      lp,
      sv_key_p(scenario, stage, CapacostName),
      SparseCol {
          .cost = CostHelper::stage_ecost(stage, 1.0, scene_prob),
          .class_name = m_class_name_,
          .variable_name = CapacostName,
          .variable_uid = uid(),
          .context = stg_ctx,
      },
      /*var_scale=*/1.0,
      // Money, not energy: never relaxed by the SDDP elastic clones.
      /*energy_equivalent_factor=*/0.0,
      /*elastic_relax=*/false);

  SparseRow capacost_row;
  capacost_row.class_name = m_class_name_;
  capacost_row.constraint_name = CapacostName;
  capacost_row.variable_uid = uid();
  capacost_row.context = stg_ctx;
  capacost_row[capacost_col] = +1;

  if (stage_maxexpcap > 0) {
    // Route the expmod col through the IntegerVariable choke-point.
    // Phase scope: one col per (scenario, stage), no per-block fan-out
    // (AMPL exposure stays as stage_col broadcast at the existing
    // add_ampl_variable call below).  Domain is Integer when the user
    // asked for integer expansion AND the phase is not continuous-
    // relaxed; otherwise Relaxed.
    const auto expmod_is_integer =
        m_integer_expmod_ && !sc.simulation().phase_is_continuous(stage);
    const auto expmod_domain =
        expmod_is_integer ? IntegerDomain::Integer : IntegerDomain::Relaxed;
    const auto expmod_col = expmod_cols[stage.uid()] =
        sc.add_integer_col(lp,
                           IntegerVariable::key(scenario,
                                                stage,
                                                m_class_name_,
                                                uid(),
                                                ExpmodName,
                                                IntegerScope::Phase),
                           SparseCol {
                               .uppb = stage_expmod,
                               .class_name = m_class_name_,
                               .variable_name = ExpmodName,
                               .variable_uid = uid(),
                               .context = stg_ctx,
                           },
                           expmod_domain,
                           IntegerScope::Phase,
                           unknown_group,
                           std::span<const BlockUid> {});

    capainst_row[expmod_col] = +stage_expcap;
    capacost_row[expmod_col] = -stage_expcap * stage_hour_capcost;
    if (m_lifetime_) {
      m_build_hour_capcost_[stage_uid] = stage_hour_capcost;
    }
  }

  // Lifetime (opt-in): the build of an earlier stage s leaves service at
  // the first stage whose start is lifetime years or more after the start
  // of s — `capainst` and `capacost` drop its capacity and its annuity
  // (OSeMOSYS CAa1: in service while y − yy < OperationalLife).
  // The stages run in `timeinit` order, so the age of the build of `s`
  // falls as `s` advances: once it is below the lifetime, every later
  // build is too (break).
  if (m_lifetime_ && prev_stage != nullptr) {
    const double life = *m_lifetime_;
    for (const auto& s : sc.simulation().stages()) {
      if (s.stage_index() >= stage.stage_index()) {
        break;
      }
      const double age_now = stage.timeinit() - s.timeinit();
      if (!lifetime_reached(age_now, life)) {
        break;
      }
      const double age_prev = prev_stage->timeinit() - s.timeinit();
      if (!lifetime_retires_at(age_now, age_prev, life)) {
        continue;
      }
      const auto s_expcap = m_expcap_.at(s.uid()).value_or(0.0);
      if (s_expcap * m_expmod_.at(s.uid()).value_or(0.0) <= 0.0) {
        continue;
      }
      const auto it = expmod_cols.find(s.uid());
      if (it == expmod_cols.end()) {
        throw std::invalid_argument {std::format(
            "{} uid={}: lifetime retires the build of stage uid={} in "
            "stage uid={}, but that build is in another phase (lifetime "
            "is supported within one phase, e.g. the monolithic method)",
            m_class_name_.full_name(),
            uid(),
            s.uid(),
            stage_uid)};
      }
      capainst_row[it->second] = -s_expcap;
      capacost_row[it->second] = +s_expcap * m_build_hour_capcost_.at(s.uid());
    }
  }

  if (prev_capainst_col) {
    capainst_row[*prev_capainst_col] = retention;
  }

  if (prev_capacost_col) {
    capacost_row[*prev_capacost_col] = -1;
  }

  // Store the indices for this scenario and stage
  capainst_cols[stage_uid] = capainst_col;
  capacost_cols[stage_uid] = capacost_col;

  // capainst − C_t = ρ·(capainst_prev − C_{t−1}) + expcap·expmod, ρ the
  // retention above: the derating acts on what the expansion built.  The
  // `capacity` schedule C is the installed capacity of the inputs and
  // enters as given, exactly as for an element that cannot expand;
  // derating it here would leave `capainst` below its own bound C_t and
  // force a build to make up the difference.
  // Without a previous capainst column (first expandable stage) the
  // existing capacity enters whole: capainst = C_t + expcap·expmod —
  // existing capacity is never paid for as a build.
  const auto finite_capacity = [](double c)
  { return c < LinearProblem::DblMax / 2 ? c : 0.0; };
  const auto dcap = prev_capainst_col
      ? (retention * finite_capacity(prev_stage_capacity))
          - finite_capacity(stage_capacity)
      : -finite_capacity(stage_capacity);
  capainst_rows[stage_uid] = lp.add_row(std::move(capainst_row.equal(dcap)));
  capacost_rows[stage_uid] = lp.add_row(std::move(capacost_row.equal(0.0)));

  // Register the stage-level capacity-expansion columns with the PAMPL
  // variable registry so user-constraint expressions like
  // `generator("G1").capainst` or `sum(g in generator(all : type="hydro"),
  // g.capacost) <= budget` resolve without each element having to
  // register them individually.
  if (!ampl_class.empty()) {
    sc.add_ampl_variable(
        ampl_class, uid(), CapainstName, scenario, stage, capainst_col);
    sc.add_ampl_variable(
        ampl_class, uid(), CapacostName, scenario, stage, capacost_col);
    if (const auto it = expmod_cols.find(stage.uid()); it != expmod_cols.end())
    {
      sc.add_ampl_variable(
          ampl_class, uid(), ExpmodName, scenario, stage, it->second);
    }
  }

  return true;
}

bool CapacityObjectBase::add_to_output(OutputContext& out) const
{
  out.add_col_sol(m_class_name_, CapainstName, id(), capainst_cols);
  out.add_col_sol(m_class_name_, CapacostName, id(), capacost_cols);
  out.add_col_sol(m_class_name_, ExpmodName, id(), expmod_cols);

  out.add_col_cost(m_class_name_, CapainstName, id(), capainst_cols);
  out.add_col_cost(m_class_name_, CapacostName, id(), capacost_cols);
  out.add_col_cost(m_class_name_, ExpmodName, id(), expmod_cols);

  out.add_row_dual(m_class_name_, CapainstName, id(), capainst_rows);
  out.add_row_dual(m_class_name_, CapacostName, id(), capacost_rows);

  return true;
}

}  // namespace gtopt
