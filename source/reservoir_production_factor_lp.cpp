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

#include <algorithm>
#include <cmath>
#include <optional>

#include <gtopt/active_ref.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>
#include <gtopt/waterway_lp.hpp>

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

  // The flow column of the conversion row, per block, from the same
  // source TurbineLP::add_to_lp wrote it with: a FlowLP (`flow`), the
  // turbine's own arc (`junction_a`, built-in waterway mode) or a coupling
  // Waterway (`waterway`).  Reading only the built-in arc left a curve on
  // a Waterway / Flow turbine silently unapplied (empty map, no update).
  //
  // Tolerant reference (see active_ref.hpp): an inactive turbine has no
  // conversion row in this cell, so there is no coefficient to update.
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto* conv_rows_ptr = turbine.find_conversion_rows(scenario, stage);
  if (conv_rows_ptr == nullptr) {
    warn_ref_once(cname, uid(), "production-factor update", turbine.uid());
    return true;
  }
  const auto& conv_rows = *conv_rows_ptr;
  const auto flow_col = [&](BlockUid buid) -> std::optional<ColIndex>
  {
    if (turbine.uses_flow()) {
      return sc.element<FlowLP>(turbine.flow_sid())
          .lookup_flow_col(scenario, stage, buid);
    }
    if (turbine.uses_junctions()) {
      const auto& cols = turbine.flow_cols_at(scenario, stage);
      const auto it = cols.find(buid);
      return it != cols.end() ? std::optional {it->second} : std::nullopt;
    }
    if (turbine.turbine().waterway.has_value()) {
      return sc.element<WaterwayLP>(turbine.waterway_sid())
          .lookup_flow_col(scenario, stage, buid);
    }
    return std::nullopt;
  };
  const auto eff = turbine.stage_efficiency(stage.uid());

  const auto& blocks = stage.blocks();

  BCoeffMap bmap;
  map_reserve(bmap, blocks.size());

  for (auto&& block : blocks) {
    const auto buid = block.uid();
    const auto rit = conv_rows.find(buid);
    if (rit == conv_rows.end()) {
      continue;
    }
    if (const auto col = flow_col(buid)) {
      bmap[buid] = CoeffIndex {
          .row = rit->second,
          .col = *col,
          .efficiency = eff,
      };
    }
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // Capture the reservoir refs needed by `update_lp`, gated on the same
  // `eini.has_value()` guard the original `update_lp` used as an early exit.
  // Storing the cache only when `eini` is set means a missing entry in
  // `update_lp` is the no-op signal — no separate flag needed.
  // An inactive reservoir (no eini / efin column in this cell) leaves the
  // cache absent too: the coefficient keeps its build-time value.
  const auto& reservoir = sc.element<ReservoirLP>(reservoir_sid());
  std::optional<ReservoirRefCache> cache;
  if (reservoir.reservoir().eini.has_value()) {
    cache = find_reservoir_ref_cache(reservoir, scenario, stage);
    if (cache) {
      m_reservoir_caches_[st_key] = *cache;
    } else {
      warn_ref_once(cname, uid(), "production-factor update", reservoir.uid());
    }
  }

  // ── taylor mode: `gen ≤` plane + guard row ─────────────────────────
  // The plane `gen ≤ eff·pf(V0)·q + eff·pf'(V0)·q0·(V − V0)` is written by
  // `update_taylor_plane` once an operating point exists; here the row
  // only becomes `≤` (the plane is an outer linearisation of the bilinear
  // `pf(V)·q`, an equality would pin V to V0 in blocks with q = 0) and the
  // guard `gen ≤ eff·pf_cap·q` is added: the plane is not an
  // over-estimator everywhere (`pf(V)·q` is not concave), and without the
  // guard `V > V0` would yield power with no water.  `pf_cap` is the
  // curve's largest value on the efin column bounds, or the build-time
  // rate when larger (so the iteration-0 LP is the iterative one).
  m_mode_ = sc.options().production_factor_mode();
  const bool curve_has_slope = std::ranges::any_of(
      production_factor().segments,
      [](const ProductionFactorSegment& seg) { return seg.slope != 0.0; });
  if (m_mode_ == ProductionFactorMode::taylor && cache && curve_has_slope) {
    const auto& efin = lp.col_at(cache->efin_col);
    const auto lo = efin.lowb;
    auto hi = efin.uppb;
    if (!std::isfinite(hi) || hi >= LinearProblem::DblMax) {
      hi = lo;
      for (const auto& seg : production_factor().segments) {
        hi = std::max(hi, seg.volume);
      }
      hi = std::max(hi, cache->default_volume);
    }
    const auto pf_max = max_production_factor(
        production_factor().segments, std::max(lo, 0.0), std::max(hi, lo));
    for (auto&& [buid, ci] : bmap) {
      auto& crow = lp.row_at(ci.row);
      crow.lowb = -LinearProblem::DblMax;
      const auto build_rate =
          ci.efficiency > 0.0 ? -crow.get_coeff(ci.col) / ci.efficiency : 0.0;
      const auto pf_cap = std::max(pf_max, build_rate);
      auto cap =
          SparseRow {
              .class_name = cname,
              .constraint_name = HeadCapName,
              .variable_uid = uid(),
              .context = make_block_context(scenario.uid(), stage.uid(), buid),
          }
              .less_equal(0.0);
      // The conversion row's generation term(s), verbatim.
      for (const auto& [col, coef] : crow.cmap) {
        if (col != ci.col) {
          cap[col] = coef;
        }
      }
      cap[ci.col] = -(ci.efficiency * pf_cap);
      ci.cap_row = lp.add_row(std::move(cap));
    }
  }

  m_coeff_indices_[st_key] = std::move(bmap);

  return true;
}

// ── add_to_output ───────────────────────────────────────────────────────────

bool ReservoirProductionFactorLP::add_to_output(
    [[maybe_unused]] OutputContext& out)
{
  // No direct output for production factor elements — the updated conversion
  // rate is reflected in the turbine's conversion dual output.
  return true;
}

// ── update_lp ──────────────────────────────────────────────────────────────

int ReservoirProductionFactorLP::update_lp(SystemLP& sys,
                                           const ScenarioLP& scenario,
                                           const StageLP& stage)
{
  if (m_mode_ == ProductionFactorMode::fixed) {
    return 0;  // the turbine's production_factor, never re-evaluated
  }

  // Cache absence is the no-op signal — `add_to_lp` only inserts when
  // `reservoir().eini.has_value()` (matches the prior early-return guard).
  const auto cache_it = m_reservoir_caches_.find({scenario.uid(), stage.uid()});
  if (cache_it == m_reservoir_caches_.end()) {
    return 0;
  }

  const Real volume =
      average_volume_from_cache(sys, scenario, stage, cache_it->second);

  if (m_mode_ == ProductionFactorMode::taylor) {
    return update_taylor_plane(sys.linear_interface(),
                               scenario.uid(),
                               stage.uid(),
                               volume,
                               cache_it->second);
  }
  return update_conversion_coeff(
      sys.linear_interface(), scenario.uid(), stage.uid(), volume);
}

// ── update_taylor_plane ─────────────────────────────────────────────────────

auto ReservoirProductionFactorLP::update_taylor_plane(
    LinearInterface& li,
    ScenarioUid suid,
    StageUid tuid,
    Real volume,
    const ReservoirRefCache& rc) -> int
{
  const auto it = m_coeff_indices_.find({suid, tuid});
  if (it == m_coeff_indices_.end()) {
    return 0;
  }

  const auto pf0 = compute_production_factor(volume);
  const auto slope =
      production_factor_slope(production_factor().segments, volume);

  // q0: the turbine flow of the last optimal solve.  The cached primal
  // survives backend release (see `SDDPMethod` iteration tail) but is
  // stale after a non-optimal solve, hence `own_optimal_solves`.  No
  // solution yet: keep the previous q0 (0 at build: plane = pf(V0)·q).
  const bool have_sol = li.own_optimal_solves() > 0
      && (li.cached_col_sol_size() > 0
          || (!li.is_backend_released() && li.is_optimal()));

  int count = 0;
  for (auto&& [buid, ci] : it->second) {
    if (have_sol && ci.col < li.numcols_as_index()) {
      ci.flow0 = std::max(0.0, li.get_col_sol()[ci.col]);
    }
    const auto head = ci.efficiency * slope * ci.flow0;
    // gen − eff·pf0·q − ½·head·(eini + efin) ≤ −head·V0
    li.set_coeff(ci.row, ci.col, -(ci.efficiency * pf0));
    li.set_coeff(ci.row, rc.eini_col, -0.5 * head);
    li.set_coeff(ci.row, rc.efin_col, -0.5 * head);
    li.set_row_upp(ci.row, -head * volume);
    ++count;
  }

  SPDLOG_TRACE(
      "ReservoirProductionFactor uid={}: taylor plane on {} blocks "
      "(V0={:.1f}, pf={:.6f}, pf'={:.3e})",
      uid(),
      count,
      volume,
      pf0,
      slope);

  return count;
}

// ── update_conversion_coeff ─────────────────────────────────────────────────

auto ReservoirProductionFactorLP::update_conversion_coeff(LinearInterface& li,
                                                          ScenarioUid suid,
                                                          StageUid tuid,
                                                          Real volume) const
    -> int
{
  if (!has_coeff_indices(suid, tuid)) {
    return 0;
  }

  const auto new_rate = compute_production_factor(volume);
  const auto& bmap = coeff_indices_at(suid, tuid);
  int count = 0;

  for (const auto& [buid, ci] : bmap) {
    // Turbine conversion row: generation − efficiency × prod_factor × flow = 0
    // The flow coefficient is stored as −(efficiency × prod_factor)
    li.set_coeff(ci.row, ci.col, -(ci.efficiency * new_rate));
    ++count;
  }

  SPDLOG_TRACE(
      "ReservoirProductionFactor uid={}: updated {} coeffs "
      "(volume={:.1f}, rate={:.6f})",
      uid(),
      count,
      volume,
      new_rate);

  return count;
}

}  // namespace gtopt
