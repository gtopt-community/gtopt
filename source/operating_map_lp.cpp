/**
 * @file      operating_map_lp.cpp
 * @brief     LP side of an OperatingMap (stage 1: fixed, indexed, modes)
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/carrier_process_lp.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

[[noreturn]] void operating_map_fail(const OperatingMap& map,
                                     std::string_view what)
{
  throw std::invalid_argument {
      std::format("OperatingMap '{}' (uid {}): {}", map.name, map.uid, what)};
}

}  // namespace

std::vector<std::vector<double>> map_choice_tuples(const OperatingMap& map,
                                                   const MapGeometry& geometry)
{
  std::vector<std::size_t> choice_axes;
  for (const auto& [j, axis] : enumerate(map.axes)) {
    if (map_axis_source(axis) == MapAxisSource::choice) {
      choice_axes.push_back(j);
    }
  }
  std::vector<std::vector<double>> tuples;
  tuples.reserve(geometry.num_points());
  for (std::size_t p = 0; p < geometry.num_points(); ++p) {
    std::vector<double> t;
    t.reserve(choice_axes.size());
    for (const auto j : choice_axes) {
      t.push_back(geometry.coord(p, j));
    }
    tuples.push_back(std::move(t));
  }
  std::ranges::sort(tuples);
  const auto dup = std::ranges::unique(tuples);
  tuples.erase(dup.begin(), dup.end());
  return tuples;
}

std::expected<MapGeometry, std::string> build_map_geometry(
    const OperatingMap& map, std::span<const UserSet> sets)
{
  MapGeometryInput in;
  const auto na = map.axes.size();
  const auto nv = map.values.size();
  if (na == 0 || na > operating_map_max_axes) {
    return std::unexpected {
        std::format("{} axes (expected 1 to {})", na, operating_map_max_axes)};
  }
  if (nv == 0) {
    return std::unexpected {std::string {"no value columns"}};
  }
  if (map.points.empty()) {
    return std::unexpected {std::string {
        "no points (inline `points`, or `param:` values resolved by the "
        "system expansion)"}};
  }
  if (map.points.size() > operating_map_max_points) {
    return std::unexpected {
        std::format("{} points (at most {}; resample the table)",
                    map.points.size(),
                    operating_map_max_points)};
  }
  for (const auto& a : map.axes) {
    in.axis_names.push_back(a.name);
  }
  for (const auto& v : map.values) {
    in.value_names.push_back(v.name);
  }
  in.coords.reserve(map.points.size() * na);
  in.values.reserve(map.points.size() * nv);
  for (const auto& [k, row] : enumerate(map.points)) {
    if (row.size() != na + nv) {
      return std::unexpected {
          std::format("point {} has {} entries, expected {} axes + {} values "
                      "(ragged table)",
                      k + 1,
                      row.size(),
                      na,
                      nv)};
    }
    in.coords.insert(in.coords.end(),
                     row.begin(),
                     row.begin() + static_cast<std::ptrdiff_t>(na));
    in.values.insert(in.values.end(),
                     row.begin() + static_cast<std::ptrdiff_t>(na),
                     row.end());
  }
  in.declared_grids.resize(na);
  for (const auto& [j, axis] : enumerate(map.axes)) {
    const auto set = axis.grid ? ampl_ref_name(*axis.grid, "set:")
                               : std::optional<std::string_view> {};
    if (!set) {
      continue;
    }
    const auto it = std::ranges::find(sets, *set, &UserSet::name);
    if (it != sets.end()) {
      in.declared_grids[j] = it->elements;
    }
  }
  return MapGeometry::build(std::move(in));
}

std::expected<MapGeometry, std::string> build_user_table_geometry(
    const UserTable& table, std::span<const UserSet> sets)
{
  const auto na = table.dims();
  if (na == 0 || na > operating_map_max_axes) {
    return std::unexpected {std::format(
        "{} dimensions (expected 1 to {})", na, operating_map_max_axes)};
  }
  if (table.keys.size() != table.values.size()) {
    return std::unexpected {std::format("{} keys for {} values (ragged table)",
                                        table.keys.size(),
                                        table.values.size())};
  }
  MapGeometryInput in;
  in.axis_names = table.index_sets;
  in.value_names = {table.name};
  in.coords.reserve(table.keys.size() * na);
  for (const auto& key : table.keys) {
    if (key.size() != na) {
      return std::unexpected {std::format(
          "a key has {} entries, expected {} (ragged table)", key.size(), na)};
    }
    in.coords.insert(in.coords.end(), key.begin(), key.end());
  }
  in.values = table.values;
  in.declared_grids.resize(na);
  for (const auto& [j, set_name] : enumerate(table.index_sets)) {
    const auto it = std::ranges::find(sets, set_name, &UserSet::name);
    if (it != sets.end()) {
      in.declared_grids[j] = it->elements;
    }
  }
  return MapGeometry::build(std::move(in));
}

OperatingMapLP::OperatingMapLP(const OperatingMap& pmap, const InputContext& ic)
    : Base(pmap, ic, Element::class_name)
{
  const auto& map = object();
  const auto fail = [&](std::string_view what)
  { operating_map_fail(map, what); };

  auto geometry = build_map_geometry(
      map, ic.system_context().system().system().user_set_array);
  if (!geometry) {
    operating_map_fail(map, geometry.error());
  }
  m_geometry_ = std::move(*geometry);
  SPDLOG_INFO("OperatingMap '{}': {}", map.name, m_geometry_.report());

  m_host_class_ = map_host_class(map);
  m_formulation_ =
      map_formulation(map, ic.system_context().options().operating_map_mode());
  if (!map_formulation_available(m_formulation_, m_host_class_)) {
    fail(std::format(
        "formulation '{}' is not available yet on a {} host (carrier_process: "
        "fixed, indexed, modes; turbine: fixed, iterative, taylor; pump: "
        "fixed, iterative; an internal design note §11)",
        enum_name(m_formulation_),
        enum_name(m_host_class_)));
  }
  m_clamp_ = map.extrapolate
      && require_enum<MapExtrapolate>("operating_map extrapolate",
                                      *map.extrapolate)
          == MapExtrapolate::clamp;

  for (auto& axis : object().axes) {
    const auto src = map_axis_source(axis);
    m_sources_.push_back(src);
    // `fixed` reads only the axes' `reference` (the host ratios are
    // baked by System::expand_operating_maps): no per-block value.
    if (src == MapAxisSource::schedule && !axis.value
        && m_formulation_ != MapFormulation::fixed)
    {
      fail(std::format("schedule axis '{}' has no `value`", axis.name));
    }
    m_axis_values_.emplace_back(
        ic, Element::class_name, id(), std::move(axis.value));
  }

  if (is_hydro_host(m_host_class_)) {
    init_hydro(ic);
    return;
  }

  const bool has_schedule =
      std::ranges::contains(m_sources_, MapAxisSource::schedule);
  m_block_ratios_ = m_formulation_ == MapFormulation::indexed
      || (m_formulation_ == MapFormulation::modes && has_schedule);
  m_choices_ = map_choice_tuples(map, m_geometry_);

  if (map.flows.size() > operating_map_max_flows) {
    fail(std::format("{} flow bindings (at most {})",
                     map.flows.size(),
                     operating_map_max_flows));
  }
  for (const auto& f : map.flows) {
    const auto ref = parse_map_flow_ref(f.flow);
    if (!ref) {
      operating_map_fail(
          map,
          std::format("flow '{}' is not `inputs[i]` or `outputs[i]`", f.flow));
    }
    const auto v = m_geometry_.value_index(f.value);
    if (!v) {
      operating_map_fail(
          map,
          std::format(
              "flow '{}' binds the unknown value '{}'", f.flow, f.value));
    }
    m_bindings_.push_back({
        .value = *v,
        .factor = f.factor_or_default(),
        .flow = *ref,
    });
  }
  if (map.capacity_value) {
    m_capacity_value_ = m_geometry_.value_index(*map.capacity_value);
    if (!m_capacity_value_) {
      fail(std::format("capacity_value '{}' is not a value column",
                       *map.capacity_value));
    }
  }
}

bool OperatingMapLP::hosts(Uid host_uid, std::string_view host_name) const
{
  if (m_host_class_ != MapHostClass::carrier_process) {
    return false;
  }
  const auto& host = operating_map().host;
  return std::holds_alternative<Uid>(host) ? std::get<Uid>(host) == host_uid
                                           : std::get<Name>(host) == host_name;
}

std::vector<double> OperatingMapLP::state_at(StageUid s,
                                             BlockUid b,
                                             std::size_t mode) const
{
  std::vector<double> state(m_sources_.size(), 0.0);
  std::size_t c = 0;
  const auto& choice =
      mode < m_choices_.size() ? m_choices_[mode] : std::vector<double> {};
  for (const auto& [j, src] : enumerate(m_sources_)) {
    if (src == MapAxisSource::schedule) {
      state[j] = m_axis_values_[j].at(s, b).value_or(0.0);
    } else if (src == MapAxisSource::choice && c < choice.size()) {
      state[j] = choice[c++];
    } else {
      state[j] = operating_map().axes[j].reference.value_or(0.0);
    }
  }
  return state;
}

std::expected<double, std::string> OperatingMapLP::binding_ratio(
    std::size_t binding, std::size_t mode, StageUid s, BlockUid b) const
{
  const auto& bd = m_bindings_.at(binding);
  const auto v = m_geometry_.eval(state_at(s, b, mode), bd.value, m_clamp_);
  if (!v) {
    return std::unexpected {v.error()};
  }
  return *v * bd.factor;
}

std::expected<std::optional<double>, std::string> OperatingMapLP::flow_ratio(
    bool output,
    std::size_t index,
    std::size_t num_flows,
    StageUid s,
    BlockUid b) const
{
  if (!m_block_ratios_) {
    return std::optional<double> {};
  }
  const std::size_t modes =
      m_formulation_ == MapFormulation::modes ? m_choices_.size() : 1;
  if (modes == 0 || num_flows % modes != 0) {
    return std::unexpected {std::format(
        "the host has {} flows on that side, not a multiple of the {} map "
        "modes",
        num_flows,
        modes)};
  }
  const std::size_t per_mode = num_flows / modes;
  const std::size_t mode = index / per_mode;
  const std::size_t original = index % per_mode;
  for (const auto& [i, bd] : enumerate(m_bindings_)) {
    if (bd.flow.output == output && bd.flow.index == original) {
      auto r = binding_ratio(i, mode, s, b);
      if (!r) {
        return std::unexpected {std::move(r.error())};
      }
      return std::optional<double> {*r};
    }
  }
  return std::optional<double> {};
}

std::optional<double> OperatingMapLP::param_ratio(std::size_t binding,
                                                  StageUid s,
                                                  BlockUid b) const
{
  if (binding >= m_bindings_.size()) {
    return std::nullopt;
  }
  // One value per block only when the map has one mode (indexed, fixed,
  // or modes over a single choice tuple).
  if (m_formulation_ == MapFormulation::modes && m_choices_.size() != 1) {
    return std::nullopt;
  }
  const auto r = binding_ratio(binding, 0, s, b);
  return r ? std::optional<double> {*r} : std::nullopt;
}

std::optional<double> OperatingMapLP::param_state(std::size_t axis,
                                                  StageUid s,
                                                  BlockUid b) const
{
  if (axis >= m_sources_.size() || m_sources_[axis] != MapAxisSource::schedule)
  {
    return std::nullopt;
  }
  return m_axis_values_[axis].at(s, b);
}

std::optional<double> OperatingMapLP::param_capacity_value(StageUid s,
                                                           BlockUid b) const
{
  if (!m_capacity_value_ || is_hydro_host(m_host_class_)) {
    return std::nullopt;
  }
  if (m_formulation_ == MapFormulation::modes && m_choices_.size() != 1) {
    return std::nullopt;
  }
  const auto v =
      m_geometry_.eval(state_at(s, b, 0), *m_capacity_value_, m_clamp_);
  return v ? std::optional<double> {*v} : std::nullopt;
}

bool OperatingMapLP::add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp)
{
  if (!is_active(stage)) {
    return true;
  }
  if (is_hydro_host(m_host_class_)) {
    return add_hydro_to_lp(sc, scenario, stage, lp);
  }
  const auto& map = operating_map();
  const auto& procs = sc.elements<CarrierProcessLP>();
  const auto host = std::ranges::find_if(
      procs,
      [&](const CarrierProcessLP& p)
      { return hosts(p.uid(), p.carrier_process().name); });
  if (host == procs.end()) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "host",
                .value = std::holds_alternative<Uid>(map.host)
                    ? std::format("{}", std::get<Uid>(map.host))
                    : std::get<Name>(map.host),
                .expected = "a CarrierProcess (uid or name)",
            });
  }

  // Check the state of every block once (the host reads the ratios
  // lazily, so a bad state would otherwise only fail on a bound flow).
  const std::size_t modes =
      m_formulation_ == MapFormulation::modes ? m_choices_.size() : 1;
  BIndexHolder<double> cells;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    cells[buid] = 1.0;
    if (!m_block_ratios_) {
      continue;
    }
    for (std::size_t k = 0; k < modes; ++k) {
      for (std::size_t i = 0; i < m_bindings_.size(); ++i) {
        if (const auto r = binding_ratio(i, k, stage.uid(), buid); !r) {
          fail_lp(*this,
                  scenario,
                  stage,
                  {
                      .field = "axes",
                      .value = map.flows[i].flow,
                      .expected = "a state inside the table domain",
                      .detail = r.error(),
                      .block = value_of(buid),
                  });
        }
      }
    }
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  m_cells_[st_key] = std::move(cells);

  // Host activity columns per mode (for the outputs).
  m_host_cols_.resize(host->num_modes());
  for (std::size_t k = 0; k < host->num_modes(); ++k) {
    const auto& cols =
        host->activity_cols_at(scenario, stage, static_cast<int>(k + 1));
    if (!cols.empty()) {
      m_host_cols_[k][st_key] = cols;
    }
  }
  return true;
}

bool OperatingMapLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  if (!out.emit_solution(cname)) {
    return true;
  }
  if (is_hydro_host(m_host_class_)) {
    return add_hydro_output(out);
  }
  const auto pid = id();
  const auto ncells = m_cells_.size();

  // State per schedule axis.
  for (const auto& [j, src] : enumerate(m_sources_)) {
    if (src != MapAxisSource::schedule) {
      continue;
    }
    STBIndexHolder<double> state;
    map_reserve(state, ncells);
    for (const auto& [st_key, blocks] : m_cells_) {
      BIndexHolder<double> vals;
      map_reserve(vals, blocks.size());
      for (const auto buid : blocks | std::views::keys) {
        vals[buid] =
            m_axis_values_[j].at(std::get<1>(st_key), buid).value_or(0.0);
      }
      state[st_key] = std::move(vals);
    }
    out.add_col_sol_values(cname, StateNames.at(j), pid, state);
  }

  // Effective ratio (and, for modes, the interpolation error) per
  // binding: Σ_k r_k a_k / Σ_k a_k over the host modes.
  const std::size_t modes =
      m_formulation_ == MapFormulation::modes ? m_choices_.size() : 1;
  for (std::size_t i = 0; i < m_bindings_.size(); ++i) {
    STBIndexHolder<double> ratio;
    STBIndexHolder<double> error;
    for (const auto& [st_key, blocks] : m_cells_) {
      const auto suid = std::get<1>(st_key);
      BIndexHolder<double> rv;
      BIndexHolder<double> ev;
      for (const auto buid : blocks | std::views::keys) {
        double flow = 0.0;
        double act = 0.0;
        std::vector<double> mean(m_sources_.size(), 0.0);
        for (std::size_t k = 0; k < modes && k < m_host_cols_.size(); ++k) {
          const auto it = m_host_cols_[k].find(st_key);
          if (it == m_host_cols_[k].end()) {
            continue;
          }
          const auto col = it->second.find(buid);
          if (col == it->second.end()) {
            continue;
          }
          const double a = out.primal(col->second);
          const auto r = binding_ratio(i, k, suid, buid);
          if (!r || a <= 0.0) {
            continue;
          }
          flow += *r * a;
          act += a;
          const auto s = state_at(suid, buid, k);
          for (std::size_t j = 0; j < s.size(); ++j) {
            mean[j] += s[j] * a;
          }
        }
        if (act <= 0.0) {
          if (const auto r = binding_ratio(i, 0, suid, buid); r && modes == 1) {
            rv[buid] = *r;
          }
          continue;
        }
        rv[buid] = flow / act;
        if (m_formulation_ == MapFormulation::modes) {
          for (auto& m : mean) {
            m /= act;
          }
          const auto& bd = m_bindings_[i];
          const auto exact = m_geometry_.eval(mean, bd.value, /*clamp=*/true);
          if (exact) {
            ev[buid] = std::abs(flow - (*exact * bd.factor * act));
          }
        }
      }
      ratio[st_key] = std::move(rv);
      if (!ev.empty()) {
        error[st_key] = std::move(ev);
      }
    }
    out.add_col_sol_values(cname, RatioNames.at(i), pid, ratio);
    if (!error.empty()) {
      out.add_col_sol_values(cname, ErrorNames.at(i), pid, error);
    }
  }
  return true;
}

}  // namespace gtopt
