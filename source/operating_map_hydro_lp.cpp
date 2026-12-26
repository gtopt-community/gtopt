/**
 * @file      operating_map_hydro_lp.cpp
 * @brief     OperatingMapLP on a hydro host (turbine / pump): the table as
 *            a volume-dependent production factor through HeadFactorLink
 * @date      Fri Dec 18 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Stage 6 of an internal design note (§8.3, §14): the map
 * reads the reservoir volume (one `attribute` axis) and optionally the
 * unit's flow (one `load` axis) and gives the turbine production factor
 * or the pump factor.  The LP side is `HeadFactorLink`, the engine of
 * `ReservoirProductionFactor`, so a volume-only map under `iterative` /
 * `taylor` writes the same coefficients as an RPF with the same curve.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/input_context.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/pump_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/update_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

[[noreturn]] void hydro_map_fail(const OperatingMap& map, std::string_view what)
{
  throw std::invalid_argument {
      std::format("OperatingMap '{}' (uid {}): {}", map.name, map.uid, what)};
}

/// True when @p id names the element of @p uid / @p name.
[[nodiscard]] bool hydro_map_names(const SingleId& id,
                                   Uid uid,
                                   std::string_view name)
{
  return std::holds_alternative<Uid>(id) ? std::get<Uid>(id) == uid
                                         : std::get<Name>(id) == name;
}

/// The `ProductionFactorMode` a hydro map formulation runs as.
[[nodiscard]] ProductionFactorMode hydro_map_mode(MapFormulation f) noexcept
{
  switch (f) {
    case MapFormulation::taylor:
      return ProductionFactorMode::taylor;
    case MapFormulation::iterative:
      return ProductionFactorMode::iterative;
    default:
      return ProductionFactorMode::fixed;
  }
}

}  // namespace

// ── construction ────────────────────────────────────────────────────────────

void OperatingMapLP::init_hydro(const InputContext& ic)
{
  const auto& map = operating_map();
  const auto fail = [&](std::string_view what) { hydro_map_fail(map, what); };
  const bool pump = m_host_class_ == MapHostClass::pump;

  std::optional<std::size_t> volume;
  for (const auto& [j, src] : enumerate(m_sources_)) {
    if (src == MapAxisSource::attribute) {
      if (volume) {
        fail("a hydro map has one `attribute` axis (the reservoir volume)");
      }
      volume = j;
    } else if (src == MapAxisSource::load) {
      if (m_flow_axis_) {
        fail("a hydro map has at most one `load` axis (the unit's flow)");
      }
      m_flow_axis_ = j;
    } else {
      fail(
          std::format("axis '{}': a hydro map takes an `attribute` axis "
                      "(reservoir volume) and optionally a `load` axis "
                      "(unit flow), nothing else",
                      map.axes[j].name));
    }
  }
  if (!volume) {
    fail("a hydro map needs an `attribute` axis on a reservoir volume");
  }
  m_volume_axis_ = volume.value_or(0);
  if (const auto& ref = map.axes[m_volume_axis_].ref;
      ref && !parse_reservoir_axis_ref(*ref))
  {
    fail(
        std::format("axis '{}': ref '{}' is not `reservoir(\"NAME\").vavg` "
                    "or `reservoir(UID).vavg`",
                    map.axes[m_volume_axis_].name,
                    *ref));
  }

  const std::string_view flow_name = pump
      ? std::string_view {"pump_factor"}
      : std::string_view {"production_factor"};
  if (map.flows.size() != 1 || map.flows.front().flow != flow_name) {
    fail(std::format("a {} map binds exactly one flow, `{}`",
                     enum_name(m_host_class_),
                     flow_name));
  }
  const auto value = m_geometry_.value_index(map.flows.front().value);
  if (!value) {
    fail(std::format("flow '{}' binds the unknown value '{}'",
                     map.flows.front().flow,
                     map.flows.front().value));
  }
  m_hydro_value_ = value.value_or(0);
  m_hydro_factor_ = map.flows.front().factor_or_default();

  // Sorted axis grids; the table must be a complete grid, so the
  // multilinear interpolant (and its slopes) exists on the whole box.
  const auto na = m_geometry_.num_axes();
  m_axis_grids_.assign(na, {});
  std::size_t full = 1;
  for (std::size_t j = 0; j < na; ++j) {
    auto& g = m_axis_grids_[j];
    g.reserve(m_geometry_.num_points());
    for (std::size_t p = 0; p < m_geometry_.num_points(); ++p) {
      g.push_back(m_geometry_.coord(p, j));
    }
    std::ranges::sort(g);
    const auto dup = std::ranges::unique(g);
    g.erase(dup.begin(), dup.end());
    full *= g.size();
  }
  if (full != m_geometry_.num_points()) {
    fail(
        std::format("a hydro map needs a complete grid ({} points, {} grid "
                    "nodes): give every (volume, flow) pair",
                    m_geometry_.num_points(),
                    full));
  }

  if (m_formulation_ == MapFormulation::fixed) {
    for (const auto& a : map.axes) {
      if (!a.reference) {
        fail(std::format("formulation 'fixed' needs a `reference` on axis '{}'",
                         a.name));
      }
    }
  }
  if (pump && ic.system_context().options().lossless()) {
    fail(
        "a pump map is not available under model_options.lossless (the "
        "pump converts at the rate of its twin turbine there)");
  }

  // Does the value change along the volume axis (else no taylor guard)?
  const auto& gv = m_axis_grids_[m_volume_axis_];
  const std::vector<double> no_flow {0.0};
  const auto& gq = m_flow_axis_ ? m_axis_grids_[*m_flow_axis_] : no_flow;
  for (const auto q : gq) {
    for (std::size_t i = 1; i < gv.size(); ++i) {
      if (hydro_value(gv[i], q) != hydro_value(gv[i - 1], q)) {
        m_volume_slope_ = true;
      }
    }
  }

  m_link_ = HeadFactorLink {pump ? HeadSide::pump : HeadSide::turbine};
}

// ── the curve ───────────────────────────────────────────────────────────────

double OperatingMapLP::hydro_value(double volume, double flow) const
{
  std::vector<double> s(m_geometry_.num_axes(), 0.0);
  s[m_volume_axis_] = volume;
  if (m_flow_axis_) {
    s[*m_flow_axis_] = flow;
  }
  const auto v = m_geometry_.eval(s, m_hydro_value_, /*clamp=*/true);
  if (!v) {
    hydro_map_fail(operating_map(), v.error());
  }
  return *v * m_hydro_factor_;
}

double OperatingMapLP::HydroCurve::value(double volume, double flow) const
{
  return m_map_->hydro_value(volume, flow);
}

double OperatingMapLP::HydroCurve::slope_along(std::size_t axis,
                                               double volume,
                                               double flow) const
{
  const auto& g = m_map_->m_axis_grids_.at(axis);
  if (g.size() < 2) {
    return 0.0;
  }
  const bool on_volume = axis == m_map_->m_volume_axis_;
  const double x = on_volume ? volume : flow;
  if (x < g.front() || x > g.back()) {
    return 0.0;  // the clamped region is flat
  }
  const auto at = [&](double c)
  {
    return on_volume ? m_map_->hydro_value(c, flow)
                     : m_map_->hydro_value(volume, c);
  };
  const auto seg = [&](std::size_t k)
  { return (at(g[k + 1]) - at(g[k])) / (g[k + 1] - g[k]); };
  // g[i - 1] <= x < g[i]
  const auto i = static_cast<std::size_t>(
      std::ranges::distance(g.begin(), std::ranges::upper_bound(g, x)));
  if (i >= g.size()) {
    return seg(g.size() - 2);  // x on the last node: the last piece
  }
  const auto right = seg(i - 1);
  if (x == g[i - 1] && i >= 2) {
    // On an inner grid line: the smaller one-sided slope (conservative,
    // as `production_factor_slope` at a kink).
    return std::min(seg(i - 2), right);
  }
  return right;
}

double OperatingMapLP::HydroCurve::volume_slope(double volume,
                                                double flow) const
{
  return slope_along(m_map_->m_volume_axis_, volume, flow);
}

double OperatingMapLP::HydroCurve::flow_slope(double volume, double flow) const
{
  return m_map_->m_flow_axis_ ? slope_along(*m_map_->m_flow_axis_, volume, flow)
                              : 0.0;
}

double OperatingMapLP::HydroCurve::max_value(double lo, double hi) const
{
  // A multilinear interpolant attains its maximum over [lo, hi] × flows
  // at a node of the sub-grid: v ∈ {lo, hi, grid lines inside}, q on the
  // flow grid.
  const auto& gv = m_map_->m_axis_grids_.at(m_map_->m_volume_axis_);
  const std::vector<double> no_flow {0.0};
  const auto& gq = m_map_->m_flow_axis_
      ? m_map_->m_axis_grids_.at(*m_map_->m_flow_axis_)
      : no_flow;
  auto best = std::numeric_limits<double>::lowest();
  for (const auto q : gq) {
    best = std::max({best, value(lo, q), value(hi, q)});
    for (const auto v : gv) {
      if (v > lo && v < hi) {
        best = std::max(best, value(v, q));
      }
    }
  }
  return best;
}

double OperatingMapLP::HydroCurve::max_breakpoint() const
{
  return m_map_->m_axis_grids_.at(m_map_->m_volume_axis_).back();
}

bool OperatingMapLP::HydroCurve::has_volume_slope() const
{
  return m_map_->m_volume_slope_;
}

bool OperatingMapLP::HydroCurve::depends_on_flow() const
{
  return m_map_->m_flow_axis_.has_value()
      && m_map_->m_axis_grids_.at(*m_map_->m_flow_axis_).size() >= 2;
}

// ── LP ──────────────────────────────────────────────────────────────────────

bool OperatingMapLP::add_hydro_to_lp(SystemContext& sc,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto& map = operating_map();
  const bool turbine = m_host_class_ == MapHostClass::turbine;
  const auto host_text = std::holds_alternative<Uid>(map.host)
      ? std::format("{}", std::get<Uid>(map.host))
      : std::get<Name>(map.host);

  std::optional<HeadFactorLink::BCoeffMap> bmap;
  OptSingleId main_reservoir;
  Uid host_uid = unknown_uid;
  if (turbine) {
    const auto& units = sc.elements<TurbineLP>();
    const auto it = std::ranges::find_if(
        units,
        [&](const TurbineLP& t)
        { return hydro_map_names(map.host, t.uid(), t.turbine().name); });
    if (it == units.end()) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "host",
                  .value = host_text,
                  .expected = "a Turbine (uid or name)",
              });
    }
    bmap = HeadFactorLink::turbine_cells(sc, scenario, stage, *it);
    main_reservoir = it->turbine().main_reservoir;
    host_uid = it->uid();
  } else {
    const auto& units = sc.elements<PumpLP>();
    const auto it = std::ranges::find_if(
        units,
        [&](const PumpLP& p)
        { return hydro_map_names(map.host, p.uid(), p.pump().name); });
    if (it == units.end()) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "host",
                  .value = host_text,
                  .expected = "a Pump (uid or name)",
              });
    }
    bmap = HeadFactorLink::pump_cells(sc, scenario, stage, *it);
    main_reservoir = it->pump().main_reservoir;
    host_uid = it->uid();
  }
  if (!bmap) {
    return true;  // the host has no conversion row in this cell
  }

  // The reservoir of the volume axis: its `ref`, else the host's
  // main_reservoir.
  const auto& axis = map.axes[m_volume_axis_];
  std::optional<SingleId> rsv_id;
  if (axis.ref) {
    rsv_id = parse_reservoir_axis_ref(*axis.ref);
  } else if (main_reservoir) {
    rsv_id = *main_reservoir;
  }
  if (!rsv_id) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "axes",
                .value = axis.name,
                .expected = "`ref: reservoir(\"NAME\").vavg`, or a host with "
                            "main_reservoir",
            });
  }
  const auto& reservoir = sc.element<ReservoirLP>(ReservoirLPSId {*rsv_id});

  // `extrapolate: error` (default): the table must cover the volumes the
  // reservoir can take in this stage (its efin bounds).
  const auto& gv = m_axis_grids_[m_volume_axis_];
  if (!m_clamp_) {
    if (const auto rc = find_reservoir_ref_cache(reservoir, scenario, stage)) {
      const auto& efin = lp.col_at(rc->efin_col);
      // an open bound holds the solver's infinity (1e20, 1e30, inf)
      const auto inf_lim = std::min(lp.infinity(), LinearProblem::DblMax);
      const auto tol = [](double x)
      { return 1e-9 * std::max(1.0, std::abs(x)); };
      const bool low_ok =
          efin.lowb <= -inf_lim || efin.lowb >= gv.front() - tol(gv.front());
      const bool upp_ok =
          efin.uppb >= inf_lim || efin.uppb <= gv.back() + tol(gv.back());
      if (!low_ok || !upp_ok) {
        fail_lp(
            *this,
            scenario,
            stage,
            {
                .field = "points",
                .value = std::format("volume {} .. {}", gv.front(), gv.back()),
                .expected = "a volume axis covering the reservoir's "
                            "volume range (or extrapolate: clamp)",
                .detail = std::format("reservoir '{}' efin in [{}, {}]",
                                      reservoir.reservoir().name,
                                      efin.lowb,
                                      efin.uppb),
            });
      }
    }
  }

  // Build-time coefficient: the table at the reference state (the axes'
  // `reference`, else the reservoir eini and the flow grid midpoint).
  const auto mid = [](const std::vector<double>& g)
  { return 0.5 * (g.front() + g.back()); };
  const double v_ref =
      axis.reference.value_or(reservoir.reservoir().eini.value_or(mid(gv)));
  const double q_ref = m_flow_axis_
      ? map.axes[*m_flow_axis_].reference.value_or(
            mid(m_axis_grids_[*m_flow_axis_]))
      : 0.0;
  const double pf_ref = hydro_value(v_ref, q_ref);
  // Not on a lossless turbine-pump pair: both convert at the turbine's
  // build-time rate (PumpLP reads it), `update_lp` moves both.
  if (!turbine || !HeadFactorLink::has_lossless_twin(sc, host_uid)) {
    for (const auto& [buid, ci] : *bmap) {
      auto& row = lp.row_at(ci.row);
      row[ci.col] =
          turbine ? -(ci.efficiency * pf_ref) : ci.efficiency * pf_ref;
    }
  }

  auto mode = hydro_map_mode(m_formulation_);
  if (turbine) {
    mode = HeadFactorLink::lossless_mode(sc, host_uid, mode);
  }
  std::ignore = m_link_.add_cell(sc,
                                 scenario,
                                 stage,
                                 lp,
                                 std::move(*bmap),
                                 reservoir,
                                 mode,
                                 hydro_curve(),
                                 {
                                     .class_name = cname,
                                     .uid = uid(),
                                 });
  return true;
}

int OperatingMapLP::update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage)
{
  if (!is_hydro_host(m_host_class_)) {
    return 0;
  }
  return m_link_.update_lp(sys, scenario, stage, hydro_curve());
}

bool OperatingMapLP::add_hydro_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  STBIndexHolder<double> volume;
  STBIndexHolder<double> flow;
  STBIndexHolder<double> ratio;
  for (const auto& [st_key, bmap] : m_link_.cells()) {
    const auto* rc =
        m_link_.find_reservoir_cache(std::get<0>(st_key), std::get<1>(st_key));
    if (rc == nullptr) {
      continue;
    }
    const double v =
        0.5 * (out.primal(rc->eini_col) + out.primal(rc->efin_col));
    BIndexHolder<double> vv;
    BIndexHolder<double> qq;
    BIndexHolder<double> rr;
    map_reserve(vv, bmap.size());
    map_reserve(qq, bmap.size());
    map_reserve(rr, bmap.size());
    for (const auto& [buid, ci] : bmap) {
      const double q = std::max(0.0, out.primal(ci.col));
      vv[buid] = v;
      qq[buid] = q;
      rr[buid] = hydro_value(v, q);
    }
    volume[st_key] = std::move(vv);
    flow[st_key] = std::move(qq);
    ratio[st_key] = std::move(rr);
  }
  const auto pid = id();
  if (const auto gap = m_link_.factor_gap(
          hydro_curve(), [&out](ColIndex col) { return out.primal(col); }))
  {
    out.simulation().record_hydro_factor_gap(
        {
            out.cell_scene().uid().value(),
            out.cell_phase().uid().value(),
            std::string {cname},
            std::string {std::get<1>(pid)},
        },
        *gap);
  }
  out.add_col_sol_values(cname, StateNames.at(m_volume_axis_), pid, volume);
  if (m_flow_axis_) {
    out.add_col_sol_values(cname, StateNames.at(*m_flow_axis_), pid, flow);
  }
  out.add_col_sol_values(cname, RatioNames.front(), pid, ratio);
  return true;
}

}  // namespace gtopt
