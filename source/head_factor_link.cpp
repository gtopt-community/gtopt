/**
 * @file      head_factor_link.cpp
 * @brief     HeadFactorLink: the volume-dependent hydro conversion
 *            coefficient shared by ReservoirProductionFactor and the hydro
 *            OperatingMap hosts
 * @date      Fri Dec 18 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The code moved here from reservoir_production_factor_lp.cpp unchanged
 * for the RPF curve (same rows, same coefficients, same order), with the
 * curve behind `HeadFactorCurve` and a pump side.
 */

#include <algorithm>
#include <cmath>
#include <optional>
#include <tuple>
#include <utility>

#include <gtopt/active_ref.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/head_factor_link.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/pump_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/waterway_lp.hpp>

namespace gtopt
{

std::optional<HeadFactorLink::BCoeffMap> HeadFactorLink::turbine_cells(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const TurbineLP& turbine)
{
  // The flow column of the conversion row, per block, from the same
  // source TurbineLP::add_to_lp wrote it with: a FlowLP (`flow`), the
  // turbine's own arc (`junction_a`, built-in waterway mode) or a coupling
  // Waterway (`waterway`).  Reading only the built-in arc left a curve on
  // a Waterway / Flow turbine silently unapplied (empty map, no update).
  const auto* conv_rows_ptr = turbine.find_conversion_rows(scenario, stage);
  if (conv_rows_ptr == nullptr) {
    return std::nullopt;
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
      bmap[buid] = HeadCoeffIndex {
          .row = rit->second,
          .col = *col,
          .efficiency = eff,
          .duration = block.duration(),
      };
    }
  }
  return bmap;
}

std::optional<HeadFactorLink::BCoeffMap> HeadFactorLink::pump_cells(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const PumpLP& pump)
{
  const auto* conv_rows_ptr = pump.find_conversion_rows(scenario, stage);
  if (conv_rows_ptr == nullptr) {
    return std::nullopt;
  }
  const auto& waterway = sc.element<WaterwayLP>(pump.waterway_sid());
  const auto eff = pump.stage_efficiency(stage.uid());
  const auto k = eff > 0.0 ? 1.0 / eff : 1.0;

  BCoeffMap bmap;
  map_reserve(bmap, conv_rows_ptr->size());
  for (const auto& [buid, row] : *conv_rows_ptr) {
    if (const auto col = waterway.lookup_flow_col(scenario, stage, buid)) {
      bmap[buid] = HeadCoeffIndex {
          .row = row,
          .col = *col,
          .efficiency = k,
      };
    }
  }
  return bmap;
}

ProductionFactorMode HeadFactorLink::lossless_mode(const SystemContext& sc,
                                                   Uid turbine_uid,
                                                   ProductionFactorMode mode)
{
  if (!sc.options().lossless()) {
    return mode;
  }
  // Turbine paired with a pump: both directions need one rate.  On one
  // signed flow the `gen ≤` plane would let the pump take power without
  // water (a free sink), so the row stays an equality; on two columns the
  // pump keeps the build-time rate, so the turbine does too.
  for (const auto& pump : sc.elements<PumpLP>()) {
    const auto& twin = pump.lossless_twin();
    if (!twin || twin->turbine != turbine_uid) {
      continue;
    }
    if (!twin->signed_flow) {
      mode = ProductionFactorMode::fixed;
    } else if (mode == ProductionFactorMode::taylor) {
      mode = ProductionFactorMode::iterative;
    }
  }
  return mode;
}

bool HeadFactorLink::has_lossless_twin(const SystemContext& sc, Uid turbine_uid)
{
  if (!sc.options().lossless()) {
    return false;
  }
  return std::ranges::any_of(sc.elements<PumpLP>(),
                             [&](const PumpLP& pump)
                             {
                               const auto& twin = pump.lossless_twin();
                               return twin && twin->turbine == turbine_uid;
                             });
}

std::optional<ReservoirRefCache> HeadFactorLink::add_cell(
    const SystemContext& /*sc*/,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    BCoeffMap bmap,
    const ReservoirLP& reservoir,
    ProductionFactorMode mode,
    const HeadFactorCurve& curve,
    HeadLinkLabel label)
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // Capture the reservoir refs needed by `update_lp`, gated on the same
  // `eini.has_value()` guard the original `update_lp` used as an early exit.
  // Storing the cache only when `eini` is set means a missing entry in
  // `update_lp` is the no-op signal — no separate flag needed.
  // An inactive reservoir (no eini / efin column in this cell) leaves the
  // cache absent too: the coefficient keeps its build-time value.
  std::optional<ReservoirRefCache> cache;
  if (reservoir.reservoir().eini.has_value()) {
    cache = find_reservoir_ref_cache(reservoir, scenario, stage);
    if (cache) {
      m_reservoir_caches_[st_key] = *cache;
    } else {
      warn_ref_once(label.class_name,
                    label.uid,
                    "production-factor update",
                    reservoir.uid());
    }
  }

  // A pump has no `taylor` (the plane on its load would be a free sink).
  if (m_side_ == HeadSide::pump && mode == ProductionFactorMode::taylor) {
    mode = ProductionFactorMode::iterative;
  }
  m_mode_ = mode;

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
  if (m_mode_ == ProductionFactorMode::taylor && cache
      && curve.has_volume_slope())
  {
    const auto& efin = lp.col_at(cache->efin_col);
    const auto lo = efin.lowb;
    auto hi = efin.uppb;
    if (hi >= std::min(lp.infinity(), LinearProblem::DblMax)) {
      hi = std::max(lo, curve.max_breakpoint());
      hi = std::max(hi, cache->default_volume);
    }
    const auto pf_max = curve.max_value(std::max(lo, 0.0), std::max(hi, lo));
    for (auto&& [buid, ci] : bmap) {
      auto& crow = lp.row_at(ci.row);
      crow.lowb = -LinearProblem::DblMax;
      const auto build_rate =
          ci.efficiency > 0.0 ? -crow.get_coeff(ci.col) / ci.efficiency : 0.0;
      const auto pf_cap = std::max(pf_max, build_rate);
      auto cap =
          SparseRow {
              .class_name = label.class_name,
              .constraint_name = HeadCapName,
              .variable_uid = label.uid,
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

  // The power column and the sense of the row, for `factor_gap`.
  if (m_side_ == HeadSide::turbine && m_mode_ != ProductionFactorMode::fixed) {
    for (auto&& [buid, ci] : bmap) {
      const auto& crow = lp.row_at(ci.row);
      ci.equality = crow.lowb == crow.uppb;
      for (const auto& [col, coef] : crow.cmap) {
        if (col != ci.col && coef == 1.0) {
          ci.power_col = col;
          break;
        }
      }
    }
  }

  m_coeff_indices_[st_key] = std::move(bmap);
  return cache;
}

int HeadFactorLink::update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              const HeadFactorCurve& curve)
{
  if (m_mode_ == ProductionFactorMode::fixed) {
    return 0;  // the build-time coefficient, never re-evaluated
  }

  // Cache absence is the no-op signal — `add_cell` only inserts when
  // `reservoir().eini.has_value()` (matches the prior early-return guard).
  const auto cache_it = m_reservoir_caches_.find({scenario.uid(), stage.uid()});
  if (cache_it == m_reservoir_caches_.end()) {
    return 0;
  }

  const Real volume = m_mode_ == ProductionFactorMode::stage_start
      ? physical_eini_from_cache(sys, scenario, stage, cache_it->second)
      : average_volume_from_cache(sys, scenario, stage, cache_it->second);

  if (m_mode_ == ProductionFactorMode::taylor) {
    return update_taylor_plane(sys.linear_interface(),
                               scenario.uid(),
                               stage.uid(),
                               volume,
                               cache_it->second,
                               curve);
  }
  return update_conversion_coeff(
      sys.linear_interface(), scenario.uid(), stage.uid(), volume, curve);
}

void HeadFactorLink::refresh_flow0(const LinearInterface& li, BCoeffMap& bmap)
{
  // q0: the unit's flow of the last optimal solve.  The cached primal
  // survives backend release (see `SDDPMethod` iteration tail) but is
  // stale after a non-optimal solve, hence `own_optimal_solves`.  No
  // solution yet: keep the previous q0 (0 at build: plane = pf(V0)·q).
  const bool have_sol = li.own_optimal_solves() > 0
      && (li.cached_col_sol_size() > 0
          || (!li.is_backend_released() && li.is_optimal()));
  if (!have_sol) {
    return;
  }
  for (auto&& [buid, ci] : bmap) {
    if (ci.col < li.numcols_as_index()) {
      ci.flow0 = std::max(0.0, li.get_col_sol()[ci.col]);
    }
  }
}

int HeadFactorLink::update_taylor_plane(LinearInterface& li,
                                        ScenarioUid suid,
                                        StageUid tuid,
                                        Real volume,
                                        const ReservoirRefCache& rc,
                                        const HeadFactorCurve& curve)
{
  const auto it = m_coeff_indices_.find({suid, tuid});
  if (it == m_coeff_indices_.end()) {
    return 0;
  }

  refresh_flow0(li, it->second);

  int count = 0;
  for (auto&& [buid, ci] : it->second) {
    const auto q0 = ci.flow0;
    const auto pf0 = curve.value(volume, q0);
    const auto slope = curve.volume_slope(volume, q0);
    const auto head = ci.efficiency * slope * q0;
    const auto dq = curve.flow_slope(volume, q0);
    if (dq == 0.0) {
      // gen − eff·pf0·q − ½·head·(eini + efin) ≤ −head·V0
      li.set_coeff(ci.row, ci.col, -(ci.efficiency * pf0));
      li.set_row_upp(ci.row, -head * volume);
    } else {
      // f(V, q) = pf(V, q)·q at (V0, q0):
      //   f ≈ (pf0 + q0·pf_q)·q − q0²·pf_q + q0·pf_V·(V − V0)
      li.set_coeff(ci.row, ci.col, -(ci.efficiency * (pf0 + (q0 * dq))));
      li.set_row_upp(ci.row, (-head * volume) - (ci.efficiency * q0 * q0 * dq));
    }
    li.set_coeff(ci.row, rc.eini_col, -0.5 * head);
    li.set_coeff(ci.row, rc.efin_col, -0.5 * head);
    ++count;
  }

  SPDLOG_TRACE(
      "HeadFactorLink: taylor plane on {} blocks (V0={:.1f}, scenario {}, "
      "stage {})",
      count,
      volume,
      suid,
      tuid);

  return count;
}

int HeadFactorLink::update_conversion_coeff(LinearInterface& li,
                                            ScenarioUid suid,
                                            StageUid tuid,
                                            Real volume,
                                            const HeadFactorCurve& curve)
{
  const auto it = m_coeff_indices_.find({suid, tuid});
  if (it == m_coeff_indices_.end()) {
    return 0;
  }
  auto& bmap = it->second;
  const bool by_flow = curve.depends_on_flow();
  if (by_flow) {
    refresh_flow0(li, bmap);
  }

  const auto new_rate = curve.value(volume, 0.0);
  int count = 0;
  for (const auto& [buid, ci] : bmap) {
    const auto rate = by_flow ? curve.value(volume, ci.flow0) : new_rate;
    // Turbine conversion row: generation − efficiency × prod_factor × flow
    // = 0 (coefficient −k·pf); pump: k·pf × flow − load = 0 (+k·pf).
    li.set_coeff(ci.row,
                 ci.col,
                 m_side_ == HeadSide::turbine ? -(ci.efficiency * rate)
                                              : ci.efficiency * rate);
    ++count;
  }

  SPDLOG_TRACE("HeadFactorLink: updated {} coeffs (volume={:.1f}, rate={:.6f})",
               count,
               volume,
               new_rate);

  return count;
}

}  // namespace gtopt
