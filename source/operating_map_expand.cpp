/**
 * @file      operating_map_expand.cpp
 * @brief     System::expand_operating_maps: AMPL data, fixed and modes
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <map>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/lambda_interp.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

[[noreturn]] void expand_map_fail(const OperatingMap& map,
                                  std::string_view what)
{
  throw std::invalid_argument {
      std::format("OperatingMap '{}' (uid {}): {}", map.name, map.uid, what)};
}

template<typename T>
[[nodiscard]] const T* expand_map_find(const std::vector<T>& arr,
                                       std::string_view name)
{
  const auto it = std::ranges::find(arr, name, &T::name);
  return it == arr.end() ? nullptr : &*it;
}

/// A unit on both sides that differs is an error.
void expand_map_check_unit(const OperatingMap& map,
                           std::string_view what,
                           const OptName& declared,
                           const OptName& source,
                           std::string_view source_name)
{
  if (declared && source && *declared != *source) {
    expand_map_fail(map,
                    std::format("unit mismatch on {}: '{}' in the map, '{}' "
                                "in '{}'",
                                what,
                                *declared,
                                *source,
                                source_name));
  }
}

/// Copy the data of the AMPL value params into `map.points`.
void expand_map_ampl_values(OperatingMap& map, const System& sys)
{
  const auto na = map.axes.size();
  const auto has_param = [](const MapValue& v) { return v.param.has_value(); };
  if (!std::ranges::any_of(map.values, has_param)) {
    return;
  }
  if (!std::ranges::all_of(map.values, has_param)) {
    expand_map_fail(map,
                    "either every value has a `param` or none (inline "
                    "`points`)");
  }
  if (!map.points.empty()) {
    expand_map_fail(map, "values from `param` and inline `points` both given");
  }

  std::vector<const UserTable*> tables;
  for (const auto& v : map.values) {
    const auto& ref = v.param.value_or(Name {});
    const auto name = ampl_ref_name(ref, "param:");
    if (!name) {
      expand_map_fail(
          map,
          std::format(
              "value '{}': param '{}' is not `param:NAME`", v.name, ref));
    }
    const auto* t = expand_map_find(sys.user_table_array, *name);
    if (t == nullptr) {
      expand_map_fail(
          map,
          std::format("value '{}': no multi-dimensional param '{}' (PAMPL "
                      "`param {}{{...}}` / `table`, or user_table_array)",
                      v.name,
                      *name,
                      *name));
    }
    if (t->dims() != na) {
      expand_map_fail(map,
                      std::format("param '{}' has {} dimensions, the map {} "
                                  "axes",
                                  t->name,
                                  t->dims(),
                                  na));
    }
    if (t->keys.size() != t->values.size()) {
      expand_map_fail(map,
                      std::format("param '{}': {} keys for {} values (ragged "
                                  "table)",
                                  t->name,
                                  t->keys.size(),
                                  t->values.size()));
    }
    expand_map_check_unit(
        map, std::format("value '{}'", v.name), v.unit, t->unit, t->name);
    for (const auto& [j, axis] : enumerate(map.axes)) {
      if (const auto set =
              axis.grid ? ampl_ref_name(*axis.grid, "set:") : std::nullopt;
          set && t->index_sets[j] != *set)
      {
        expand_map_fail(map,
                        std::format("axis '{}' is on set '{}', param '{}' on "
                                    "'{}'",
                                    axis.name,
                                    *set,
                                    t->name,
                                    t->index_sets[j]));
      }
    }
    tables.push_back(t);
  }

  // Keys of the first param; every other param must have the same keys.
  const auto* first = tables.front();
  std::vector<std::map<std::vector<double>, double>> lookup(tables.size());
  for (const auto& [i, t] : enumerate(tables)) {
    for (const auto& [key, val] : std::views::zip(t->keys, t->values)) {
      if (key.size() != na) {
        expand_map_fail(map,
                        std::format("param '{}' has a key of {} entries "
                                    "(ragged table)",
                                    t->name,
                                    key.size()));
      }
      lookup[i].insert_or_assign(key, val);
    }
    if (lookup[i].size() != lookup.front().size()) {
      expand_map_fail(map,
                      std::format("param '{}' has {} entries, '{}' has {}: "
                                  "every value needs the same points",
                                  t->name,
                                  lookup[i].size(),
                                  first->name,
                                  lookup.front().size()));
    }
  }
  map.points.reserve(first->keys.size());
  for (const auto& key : first->keys) {
    std::vector<double> row(key.begin(), key.end());
    for (const auto& [i, t] : enumerate(tables)) {
      const auto it = lookup[i].find(key);
      if (it == lookup[i].end()) {
        expand_map_fail(map,
                        std::format("param '{}' has no entry where '{}' has "
                                    "one",
                                    t->name,
                                    first->name));
      }
      row.push_back(it->second);
    }
    map.points.push_back(std::move(row));
  }
  for (auto& v : map.values) {
    v.param.reset();  // the data now lives in `points` (idempotent)
  }
}

/// Check the points against the declared axis grids (`set:NAME`).
void expand_map_check_grids(const OperatingMap& map, const System& sys)
{
  const auto na = map.axes.size();
  std::vector<std::vector<double>> declared(na);
  bool any = false;
  for (const auto& [j, axis] : enumerate(map.axes)) {
    if (!axis.grid) {
      continue;
    }
    const auto name = ampl_ref_name(*axis.grid, "set:");
    if (!name) {
      expand_map_fail(
          map,
          std::format(
              "axis '{}': grid '{}' is not `set:NAME`", axis.name, *axis.grid));
    }
    const auto* set = expand_map_find(sys.user_set_array, *name);
    if (set == nullptr) {
      expand_map_fail(
          map, std::format("axis '{}': no numeric set '{}'", axis.name, *name));
    }
    expand_map_check_unit(map,
                          std::format("axis '{}'", axis.name),
                          axis.unit,
                          set->unit,
                          set->name);
    declared[j] = set->elements;
    any = true;
  }
  if (!any) {
    return;
  }
  std::vector<double> coords;
  coords.reserve(map.points.size() * na);
  for (const auto& row : map.points) {
    if (row.size() < na) {
      expand_map_fail(map,
                      "a point has fewer entries than axes (ragged table)");
    }
    coords.insert(coords.end(),
                  row.begin(),
                  row.begin() + static_cast<std::ptrdiff_t>(na));
  }
  std::vector<std::string> names;
  names.reserve(map.axes.size());
  for (const auto& a : map.axes) {
    names.push_back(a.name);
  }
  if (const auto g = LambdaGrid::build(na, coords, declared, names); !g) {
    expand_map_fail(map, g.error());
  }
}

/// Hydro host (`turbine` / `pump`): the host exists, and a turbine has
/// no ReservoirProductionFactor (both would own the same coefficient).
void expand_map_check_hydro_host(const OperatingMap& map, const System& sys)
{
  const auto names = [&](const auto& unit)
  {
    return std::holds_alternative<Uid>(map.host)
        ? unit.uid == std::get<Uid>(map.host)
        : unit.name == std::get<Name>(map.host);
  };
  if (map_host_class(map) == MapHostClass::pump) {
    if (std::ranges::none_of(sys.pump_array, names)) {
      expand_map_fail(map, "host is not a Pump (uid or name)");
    }
    return;
  }
  const auto it = std::ranges::find_if(sys.turbine_array, names);
  if (it == sys.turbine_array.end()) {
    expand_map_fail(map, "host is not a Turbine (uid or name)");
  }
  const auto refers = [&](const SingleId& id)
  {
    return std::holds_alternative<Uid>(id) ? std::get<Uid>(id) == it->uid
                                           : std::get<Name>(id) == it->name;
  };
  for (const auto& rpf : sys.reservoir_production_factor_array) {
    if (refers(rpf.turbine)) {
      expand_map_fail(
          map,
          std::format("turbine '{}' also has the ReservoirProductionFactor "
                      "'{}': one curve per turbine (drop one of them)",
                      it->name,
                      rpf.name));
    }
  }
}

[[nodiscard]] CarrierProcess& expand_map_host(OperatingMap& map, System& sys)
{
  if (map_host_class(map) != MapHostClass::carrier_process) {
    expand_map_fail(map,
                    std::format("host_class '{}' is not a carrier process",
                                map.host_class.value_or(Name {})));
  }
  const auto it =
      std::ranges::find_if(sys.carrier_process_array,
                           [&](const CarrierProcess& p)
                           {
                             return std::holds_alternative<Uid>(map.host)
                                 ? p.uid == std::get<Uid>(map.host)
                                 : p.name == std::get<Name>(map.host);
                           });
  if (it == sys.carrier_process_array.end()) {
    expand_map_fail(map, "host is not a CarrierProcess (uid or name)");
  }
  return *it;
}

/// Largest mode of the flows of @p p (≥ 1).
[[nodiscard]] int expand_map_host_modes(const CarrierProcess& p)
{
  int m = 1;
  for (const auto* flows : {&p.inputs, &p.outputs}) {
    for (const auto& f : *flows) {
      m = std::max(m, f.mode_or_default());
    }
  }
  return m;
}

}  // namespace

void System::expand_operating_maps(const OptName& override_mode)
{
  for (auto& map : operating_map_array) {
    for (const auto& a : map.axes) {
      if (!a.unit || a.unit->empty()) {
        expand_map_fail(map, std::format("axis '{}' has no unit", a.name));
      }
    }
    for (const auto& v : map.values) {
      if (!v.unit || v.unit->empty()) {
        expand_map_fail(map, std::format("value '{}' has no unit", v.name));
      }
    }
    expand_map_ampl_values(map, *this);
    expand_map_check_grids(map, *this);
    if (is_hydro_host(map_host_class(map))) {
      // No data transform: OperatingMapLP owns the turbine / pump
      // coefficient (fixed, iterative, taylor).
      expand_map_check_hydro_host(map, *this);
      continue;
    }
    auto& host = expand_map_host(map, *this);

    const auto formulation = map_formulation(map, override_mode);
    if (formulation == MapFormulation::indexed) {
      for (const auto& a : map.axes) {
        if (map_axis_source(a) != MapAxisSource::schedule) {
          expand_map_fail(map,
                          std::format("formulation 'indexed' needs every axis "
                                      "to be a `schedule`; axis '{}' is not",
                                      a.name));
        }
      }
      continue;
    }
    if (formulation != MapFormulation::fixed
        && formulation != MapFormulation::modes)
    {
      continue;  // OperatingMapLP reports the formulation as unavailable
    }

    auto geometry = build_map_geometry(map, user_set_array);
    if (!geometry) {
      expand_map_fail(map, geometry.error());
    }
    const auto ratio_of = [&](const MapFlowBinding& f,
                              std::span<const double> state) -> double
    {
      const auto v = geometry->value_index(f.value);
      if (!v) {
        expand_map_fail(
            map,
            std::format(
                "flow '{}' binds the unknown value '{}'", f.flow, f.value));
      }
      const auto r = geometry->eval(state, *v);
      if (!r) {
        expand_map_fail(map, r.error());
      }
      return *r * f.factor_or_default();
    };
    const auto flow_of = [&](const MapFlowBinding& f) -> MapFlowRef
    {
      const auto ref = parse_map_flow_ref(f.flow);
      if (!ref) {
        expand_map_fail(
            map,
            std::format("flow '{}' is not `inputs[i]` or `outputs[i]`",
                        f.flow));
      }
      return *ref;
    };

    if (formulation == MapFormulation::fixed) {
      std::vector<double> ref;
      for (const auto& a : map.axes) {
        if (!a.reference) {
          expand_map_fail(map,
                          std::format("formulation 'fixed' needs a "
                                      "`reference` on axis '{}'",
                                      a.name));
        }
        ref.push_back(*a.reference);
      }
      for (const auto& f : map.flows) {
        const auto r = flow_of(f);
        auto& flows = r.output ? host.outputs : host.inputs;
        if (r.index >= flows.size()) {
          expand_map_fail(map,
                          std::format("flow '{}' is not a host flow", f.flow));
        }
        flows[r.index].ratio = ratio_of(f, ref);
      }
      continue;
    }

    // modes: one host mode per choice tuple.
    const auto tuples = map_choice_tuples(map, *geometry);
    const auto num_modes = static_cast<int>(tuples.size());
    const int host_modes = expand_map_host_modes(host);
    if (host_modes == num_modes && num_modes > 1) {
      continue;  // already expanded (idempotent)
    }
    if (host_modes != 1) {
      expand_map_fail(map,
                      std::format("formulation 'modes' needs a single-mode "
                                  "host; '{}' has {} modes",
                                  host.name,
                                  host_modes));
    }
    if (num_modes > CarrierProcess::max_modes) {
      expand_map_fail(map,
                      std::format("{} choice points (at most {})",
                                  num_modes,
                                  CarrierProcess::max_modes));
    }
    // The state of mode k: its choice tuple, and for a schedule axis the
    // coordinate of the first point with that tuple (the placeholder
    // ratio; OperatingMapLP overrides it per block).
    const auto mode_state = [&](std::size_t k)
    {
      for (std::size_t p = 0; p < geometry->num_points(); ++p) {
        std::size_t c = 0;
        bool match = true;
        for (const auto& [j, a] : enumerate(map.axes)) {
          if (map_axis_source(a) == MapAxisSource::choice) {
            match = match && geometry->coord(p, j) == tuples[k][c++];
          }
        }
        if (match) {
          std::vector<double> s(map.axes.size());
          for (std::size_t j = 0; j < s.size(); ++j) {
            s[j] = geometry->coord(p, j);
          }
          return s;
        }
      }
      expand_map_fail(map, "a choice tuple has no point");
    };
    const auto expand_side = [&](std::vector<ProcessFlow>& flows, bool output)
    {
      const auto original = flows;
      flows.clear();
      flows.reserve(original.size() * tuples.size());
      for (std::size_t k = 0; k < tuples.size(); ++k) {
        const auto state = mode_state(k);
        for (const auto& [i, flow] : enumerate(original)) {
          auto copy = flow;
          copy.mode = static_cast<int>(k + 1);
          for (const auto& f : map.flows) {
            const auto r = flow_of(f);
            if (r.output == output && r.index == i) {
              copy.ratio = ratio_of(f, state);
            }
          }
          flows.push_back(std::move(copy));
        }
      }
    };
    for (const auto& f : map.flows) {
      const auto r = flow_of(f);
      if (r.index >= (r.output ? host.outputs : host.inputs).size()) {
        expand_map_fail(map,
                        std::format("flow '{}' is not a host flow", f.flow));
      }
    }
    expand_side(host.inputs, false);
    expand_side(host.outputs, true);
  }
}

}  // namespace gtopt
