/**
 * @file      reservoir_production_factor_lp.cpp
 * @brief     Implementation of ReservoirProductionFactorLP and coefficient
 * updates
 * @date      Mon Mar 10 17:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the LP registration, per-element coefficient update, and the
 * generalized `update_lp()` hook used by the SDDP solver.
 */

#include <exception>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <gtopt/active_ref.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

// ── add_to_lp ───────────────────────────────────────────────────────────────

bool ReservoirProductionFactorLP::add_to_lp(const SystemContext& sc,
                                            const ScenarioLP& scenario,
                                            const StageLP& stage,
                                            LinearProblem& lp)
{
  if (!is_active(stage)) {
    return true;
  }

  // Locate the turbine — may be absent if the central has no electrical bus.
  const TurbineLP* turbine_ptr = nullptr;
  try {
    turbine_ptr = &sc.element<TurbineLP>(turbine_sid());
  } catch (const std::exception&) {
    warn_once_per_key(
        WarnKey {"ReservoirProductionFactor:no_turbine", uid()},
        "ReservoirProductionFactor uid={}: turbine not found in LP; "
        "skipping.  Logged once per element.",
        uid());
    return true;
  }
  const auto& turbine = *turbine_ptr;

  // Tolerant reference (see active_ref.hpp): an inactive turbine has no
  // conversion row in this cell, so there is no coefficient to update.
  static constexpr std::string_view cname = Element::class_name.full_name();
  auto bmap = HeadFactorLink::turbine_cells(sc, scenario, stage, turbine);
  if (!bmap) {
    warn_ref_once(cname, uid(), "production-factor update", turbine.uid());
    return true;
  }

  // No segments: there is no curve, the turbine keeps its own factor.
  const bool has_curve = !production_factor().segments.empty();
  const auto mode = has_curve
      ? HeadFactorLink::lossless_mode(
            sc, turbine.uid(), sc.options().production_factor_mode())
      : ProductionFactorMode::fixed;

  // Horizon's first stage: the start volume is data (the case `eini`), so
  // the row starts at the curve's factor for it, as PLP does for its first
  // stage (`plp-leecenre.f`, RendProm(IRen, 1)).  A monolithic LP is never
  // re-linearised and would otherwise turbine at the mean head.  Later
  // stages keep the turbine's mean factor: their start volume is a
  // decision, and `update_lp` sets it under SDDP.
  const auto& reservoir = sc.element<ReservoirLP>(reservoir_sid());
  if (mode != ProductionFactorMode::fixed && stage.is_horizon_first()
      && reservoir.reservoir().eini.has_value()
      && find_reservoir_ref_cache(reservoir, scenario, stage).has_value())
  {
    const auto rate =
        curve().value(reservoir.reservoir().eini.value_or(0.0), 0.0);
    for (const auto& [buid, ci] : *bmap) {
      lp.row_at(ci.row)[ci.col] = -(ci.efficiency * rate);
    }
  }

  std::ignore = m_link_.add_cell(sc,
                                 scenario,
                                 stage,
                                 lp,
                                 std::move(*bmap),
                                 reservoir,
                                 mode,
                                 curve(),
                                 {
                                     .class_name = cname,
                                     .uid = uid(),
                                 });
  return true;
}

// ── add_to_output ───────────────────────────────────────────────────────────

bool ReservoirProductionFactorLP::add_to_output(OutputContext& out) const
{
  // No direct output for production factor elements — the updated conversion
  // rate is reflected in the turbine's conversion dual output.  The solved
  // generation is only compared with the curve (`hydro_factor_gap.hpp`).
  if (const auto gap = m_link_.factor_gap(
          curve(), [&out](ColIndex col) { return out.primal(col); }))
  {
    out.simulation().record_hydro_factor_gap(
        {
            out.cell_scene().uid().value(),
            out.cell_phase().uid().value(),
            std::string {Element::class_name.full_name()},
            std::string {std::get<1>(id())},
        },
        *gap);
  }
  return true;
}

// ── update_lp ──────────────────────────────────────────────────────────────

int ReservoirProductionFactorLP::update_lp(SystemLP& sys,
                                           const ScenarioLP& scenario,
                                           const StageLP& stage)
{
  return m_link_.update_lp(sys, scenario, stage, curve());
}

}  // namespace gtopt
