/**
 * @file      energy_equivalent_factor.cpp
 * @brief     Fill the energy-equivalent factor of state-creating elements
 * @date      Mon Dec  7 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See energy_equivalent_factor.hpp for the rules.
 */

#include <algorithm>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/fuel_oil_tank.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/spill_om_cost.hpp>

namespace gtopt
{

namespace
{

/// Plain mean of the inline values (scalar or nested arrays) of a real
/// schedule; nullopt when unset, empty or file-backed.
template<typename OptField>
[[nodiscard]] std::optional<double> eef_inline_mean(const OptField& field)
{
  if (!field.has_value()) {
    return std::nullopt;
  }
  double sum = 0.0;
  std::size_t n = 0;
  const auto scan = [&](this const auto& self, const auto& val) -> void
  {
    using T = std::remove_cvref_t<decltype(val)>;
    if constexpr (std::is_arithmetic_v<T>) {
      sum += static_cast<double>(val);
      ++n;
    } else if constexpr (std::is_same_v<T, FileSched>) {
      // Unknown before the LP loads it.
    } else {
      for (const auto& sub : val) {
        self(sub);
      }
    }
  };
  std::visit(scan, *field);
  if (n == 0) {
    return std::nullopt;
  }
  return sum / static_cast<double>(n);
}

/// Representative volume [hm³] of a reservoir for evaluating its head
/// curve: `eini` when given, else the midpoint of the mean inline `emin`
/// (0 when unset) and the mean inline `emax`; nullopt when neither `eini`
/// nor an inline `emax` is known.
[[nodiscard]] std::optional<double> eef_reservoir_volume(const Reservoir& rsv)
{
  if (rsv.eini.has_value()) {
    return rsv.eini;
  }
  const auto vmax = eef_inline_mean(rsv.emax);
  if (!vmax) {
    return std::nullopt;
  }
  return 0.5 * (eef_inline_mean(rsv.emin).value_or(0.0) + *vmax);
}

/// Production factor [MW/(m³/s)] of one `ReservoirProductionFactor` for the
/// energy-equivalent chain:
///  1. `mean_production_factor` when set explicitly and > 0 (plp2gtopt
///     writes the operating-range mean there, from `plpcenre.dat`);
///  2. else the head curve pf(V) = min_i(constant_i + slope_i·(V − volume_i))
///     (`evaluate_production_factor`) at the reservoir's representative
///     volume (`eef_reservoir_volume`);
///  3. without a known volume, pf at the largest-volume breakpoint (the
///     full-reservoir head, the curve's upper end).
/// Never the plain mean of the segment constants: `constant_i` is the
/// value AT breakpoint i, and low-volume breakpoints can be far below (even
/// negative) the operating value.
[[nodiscard]] double eef_rpf_factor(const ReservoirProductionFactor& r,
                                    const Reservoir* rsv)
{
  if (r.mean_production_factor.value_or(0.0) > 0.0 || r.segments.empty()) {
    return r.mean_production_factor_or_default();
  }
  auto volume = rsv != nullptr ? eef_reservoir_volume(*rsv) : std::nullopt;
  if (!volume) {
    volume = std::ranges::max(r.segments, {}, &ProductionFactorSegment::volume)
                 .volume;
  }
  return evaluate_production_factor(r.segments, *volume);
}

/// uid / name → index lookup over an element array.
template<typename Elements>
class EefIndex
{
public:
  explicit EefIndex(const Elements& elements)
  {
    for (std::size_t i = 0; i < elements.size(); ++i) {
      m_by_uid_.emplace(elements[i].uid, i);
      if (!elements[i].name.empty()) {
        m_by_name_.emplace(elements[i].name, i);
      }
    }
  }

  [[nodiscard]] std::optional<std::size_t> find(const SingleId& id) const
  {
    if (const auto* uid = std::get_if<Uid>(&id)) {
      if (const auto it = m_by_uid_.find(*uid); it != m_by_uid_.end()) {
        return it->second;
      }
      return std::nullopt;
    }
    const auto& name = std::get<Name>(id);
    if (const auto it = m_by_name_.find(name); it != m_by_name_.end()) {
      return it->second;
    }
    return std::nullopt;
  }

private:
  std::unordered_map<Uid, std::size_t> m_by_uid_;
  std::unordered_map<Name, std::size_t> m_by_name_;
};

/// One release arc of the hydro graph: water leaves junction `from`,
/// passes the plants of `plant_factor` [MW/(m³/s)] and reaches `to`
/// (nullopt = sink).
struct EefArc
{
  std::optional<std::size_t> to {};
  double plant_factor {0.0};
};

/// The hydro release graph of a System and the chain value of every
/// junction (max over the release paths of the sum of plant factors).
class HydroChain
{
public:
  explicit HydroChain(const System& sys)
      : m_junctions_(sys.junction_array)
      , m_arcs_(sys.junction_array.size())
  {
    const auto& junctions = m_junctions_;
    const EefIndex waterways(sys.waterway_array);
    const EefIndex turbines(sys.turbine_array);

    const EefIndex reservoirs(sys.reservoir_array);

    // Representative production factor of each turbine.
    std::vector<double> pf(sys.turbine_array.size(), 0.0);
    std::vector<double> rpf_sum(sys.turbine_array.size(), 0.0);
    std::vector<std::size_t> rpf_n(sys.turbine_array.size(), 0);
    const auto add_rpf =
        [&](const ReservoirProductionFactor& r, const Reservoir* rsv)
    {
      const auto t = turbines.find(r.turbine);
      if (!t) {
        return;
      }
      rpf_sum[*t] += eef_rpf_factor(r, rsv);
      ++rpf_n[*t];
    };
    for (const auto& r : sys.reservoir_production_factor_array) {
      const auto ri = reservoirs.find(r.reservoir);
      add_rpf(r, ri ? &sys.reservoir_array[*ri] : nullptr);
    }
    for (const auto& rsv : sys.reservoir_array) {
      for (const auto& r : rsv.production_factor) {
        add_rpf(r, &rsv);
      }
    }
    for (std::size_t t = 0; t < sys.turbine_array.size(); ++t) {
      if (rpf_n[t] > 0) {
        pf[t] = rpf_sum[t] / static_cast<double>(rpf_n[t]);
      } else {
        const auto& tb = sys.turbine_array[t];
        pf[t] = eef_inline_mean(tb.production_factor).value_or(1.0)
            * eef_inline_mean(tb.efficiency).value_or(1.0);
      }
    }

    // Pumping waterways carry water upward: never a release arc.
    std::unordered_set<std::size_t> pump_ways;
    for (const auto& p : sys.pump_array) {
      if (const auto w = waterways.find(p.waterway)) {
        pump_ways.insert(*w);
      }
    }

    // Plants on each waterway (legacy waterway-mode turbines).
    std::vector<double> way_pf(sys.waterway_array.size(), 0.0);
    for (std::size_t t = 0; t < sys.turbine_array.size(); ++t) {
      const auto& tb = sys.turbine_array[t];
      if (tb.flow.has_value() || tb.junction_a.has_value()) {
        continue;  // flow mode (run-of-river) or built-in arc below
      }
      if (tb.waterway) {
        if (const auto w = waterways.find(*tb.waterway)) {
          way_pf[*w] += pf[t];
        }
      }
    }

    for (std::size_t w = 0; w < sys.waterway_array.size(); ++w) {
      if (pump_ways.contains(w)) {
        continue;
      }
      const auto& ww = sys.waterway_array[w];
      const auto from = junctions.find(ww.junction_a);
      if (!from) {
        continue;
      }
      m_arcs_[*from].push_back(EefArc {
          .to = ww.junction_b ? junctions.find(*ww.junction_b) : std::nullopt,
          .plant_factor = way_pf[w],
      });
    }
    // Built-in turbine arcs (junction_a [→ junction_b]).
    for (std::size_t t = 0; t < sys.turbine_array.size(); ++t) {
      const auto& tb = sys.turbine_array[t];
      if (tb.flow.has_value() || !tb.junction_a.has_value()) {
        continue;
      }
      const auto from = junctions.find(*tb.junction_a);
      if (!from) {
        continue;
      }
      m_arcs_[*from].push_back(EefArc {
          .to = tb.junction_b ? junctions.find(*tb.junction_b) : std::nullopt,
          .plant_factor = pf[t],
      });
    }
    solve_all();
  }

  /// Chain value [MW/(m³/s)] from junction @p id to the sink.
  [[nodiscard]] double value_from(const SingleId& id) const
  {
    const auto j = m_junctions_.find(id);
    return j ? m_value_[*j] : 0.0;
  }

private:
  /// Largest strongly connected component solved exactly (all simple paths
  /// inside it); larger ones take the max over their exit arcs.  Hydro
  /// cycles (a spill returning upstream, Muña <-> Espi-Alic) have 2-3
  /// junctions.
  static constexpr std::size_t max_exact_cycle = 10;
  static constexpr std::size_t unvisited =
      std::numeric_limits<std::size_t>::max();

  /// Value of every junction, independent of the order the reservoirs ask
  /// for them.  Tarjan's algorithm emits the strongly connected components
  /// sinks-first, so when a component is solved every component it drains
  /// into already has its final value; inside a cycle the value of a
  /// junction is the best simple path through the cycle to one of its
  /// exits (an arc back into the path stops there, as a cut cycle always
  /// did).  The former memoised walk cached a junction's value while a
  /// cycle was cut, so a reservoir reached from inside a cycle before its
  /// own turn kept a truncated value.
  void solve_all()
  {
    const auto n = m_arcs_.size();
    m_value_.assign(n, 0.0);
    m_index_.assign(n, unvisited);
    m_low_.assign(n, 0);
    m_component_.assign(n, unvisited);
    m_on_stack_.assign(n, false);
    m_on_path_.assign(n, false);
    for (std::size_t v = 0; v < n; ++v) {
      if (m_index_[v] == unvisited) {
        strong_connect(v);
      }
    }
  }

  void strong_connect(std::size_t v)
  {
    m_index_[v] = m_low_[v] = m_next_index_++;
    m_stack_.push_back(v);
    m_on_stack_[v] = true;
    for (const auto& arc : m_arcs_[v]) {
      if (!arc.to) {
        continue;
      }
      const auto w = *arc.to;
      if (m_index_[w] == unvisited) {
        strong_connect(w);
        m_low_[v] = std::min(m_low_[v], m_low_[w]);
      } else if (m_on_stack_[w]) {
        m_low_[v] = std::min(m_low_[v], m_index_[w]);
      }
    }
    if (m_low_[v] != m_index_[v]) {
      return;
    }
    std::vector<std::size_t> members;
    for (bool done = false; !done;) {
      const auto w = m_stack_.back();
      m_stack_.pop_back();
      m_on_stack_[w] = false;
      m_component_[w] = m_next_component_;
      members.push_back(w);
      done = (w == v);
    }
    solve_component(members);
    ++m_next_component_;
  }

  /// Value of an arc leaving junction @p from towards a solved component
  /// (or the sink); nullopt when it stays inside @p from's component.
  [[nodiscard]] std::optional<double> exit_value(std::size_t from,
                                                 const EefArc& arc) const
  {
    if (!arc.to) {
      return arc.plant_factor;
    }
    if (m_component_[*arc.to] != m_component_[from]) {
      return arc.plant_factor + m_value_[*arc.to];
    }
    return std::nullopt;
  }

  void solve_component(const std::vector<std::size_t>& members)
  {
    if (members.size() > max_exact_cycle) {
      double best = 0.0;
      for (const auto v : members) {
        for (const auto& arc : m_arcs_[v]) {
          best = std::max(best, exit_value(v, arc).value_or(arc.plant_factor));
        }
      }
      SPDLOG_WARN(
          "energy_equivalent_factor: hydro cycle of {} junctions (> {}); "
          "each takes the best exit of the cycle ({:.6g} MW/(m3/s))",
          members.size(),
          max_exact_cycle,
          best);
      for (const auto v : members) {
        m_value_[v] = best;
      }
      return;
    }
    // Values of the members are written after all of them are solved:
    // the path search reads only solved (other-component) values.
    std::vector<double> values;
    values.reserve(members.size());
    for (const auto v : members) {
      m_on_path_[v] = true;
      values.push_back(best_simple_path(v));
      m_on_path_[v] = false;
    }
    for (std::size_t i = 0; i < members.size(); ++i) {
      m_value_[members[i]] = values[i];
    }
  }

  /// Best simple path from @p v through its own component to the sink.
  [[nodiscard]] double best_simple_path(std::size_t v)
  {
    double best = 0.0;
    for (const auto& arc : m_arcs_[v]) {
      double cand = arc.plant_factor;
      if (const auto out = exit_value(v, arc)) {
        cand = *out;
      } else if (const auto to = arc.to.value_or(0); !m_on_path_[to]) {
        // exit_value() is nullopt only for an arc with a target (inside
        // the component), so `to` is always the real target here.
        m_on_path_[to] = true;
        cand += best_simple_path(to);
        m_on_path_[to] = false;
      }
      // else: back into the path — the cycle stops here.
      best = std::max(best, cand);
    }
    return best;
  }

  EefIndex<Array<Junction>> m_junctions_;
  std::vector<std::vector<EefArc>> m_arcs_;
  std::vector<double> m_value_;
  // Tarjan state.
  std::vector<std::size_t> m_index_;
  std::vector<std::size_t> m_low_;
  std::vector<std::size_t> m_component_;
  std::vector<bool> m_on_stack_;
  std::vector<std::size_t> m_stack_;
  std::size_t m_next_index_ {0};
  std::size_t m_next_component_ {0};
  // Simple-path search inside one component.
  std::vector<bool> m_on_path_;
};

[[nodiscard]] double reservoir_fcr(const Reservoir& rsv)
{
  const double fcr = rsv.flow_conversion_rate.value_or(
      Reservoir::default_flow_conversion_rate);
  return fcr > 0.0 ? fcr : Reservoir::default_flow_conversion_rate;
}

/// Record a filled value (debug line) or the fallback 1 (warning).
void eef_record(EnergyFactorFillSummary& summary,
                OptReal& field,
                std::string_view cls,
                const Name& name,
                Uid uid,
                std::optional<double> value,
                std::string_view rule)
{
  if (field.has_value()) {
    ++summary.explicit_set;
    return;
  }
  if (value.has_value() && *value > 0.0) {
    field = value;
    ++summary.filled;
    SPDLOG_DEBUG("energy_equivalent_factor {} '{}' (uid {}) = {:.6g} ({})",
                 cls,
                 name,
                 uid,
                 *value,
                 rule);
    return;
  }
  field = 1.0;
  ++summary.fallback;
  auto msg = std::format(
      "{} '{}' (uid {}): no {} to derive energy_equivalent_factor; using 1 "
      "(set energy_equivalent_factor explicitly)",
      cls,
      name,
      uid,
      rule);
  SPDLOG_WARN("{}", msg);
  summary.warnings.push_back(std::move(msg));
}

template<typename Elements>
void eef_fill_output_efficiency(EnergyFactorFillSummary& summary,
                                Elements& elements,
                                std::string_view cls)
{
  for (auto& el : elements) {
    // Unset output efficiency = lossless discharge (the LP default 1).
    const auto eff = el.output_efficiency.has_value()
        ? eef_inline_mean(el.output_efficiency)
        : std::optional<double> {1.0};
    eef_record(summary,
               el.energy_equivalent_factor,
               cls,
               el.name,
               el.uid,
               eff,
               "inline output_efficiency");
  }
}

template<typename Elements>
void eef_log_exempt(EnergyFactorFillSummary& summary,
                    const Elements& elements,
                    std::string_view cls)
{
  for (const auto& el : elements) {
    ++summary.exempt;
    SPDLOG_DEBUG(
        "energy_equivalent_factor: {} '{}' (uid {}) is not an "
        "energy state (exempt)",
        cls,
        el.name,
        el.uid);
  }
}

}  // namespace

double reservoir_chain_energy_factor(const System& sys, std::size_t index)
{
  const HydroChain chain(sys);
  const auto& rsv = sys.reservoir_array.at(index);
  return chain.value_from(rsv.junction) / reservoir_fcr(rsv);
}

EnergyFactorFillSummary fill_energy_equivalent_factors(System& sys)
{
  EnergyFactorFillSummary summary;

  // The hydro chain serves the reservoirs and the volume rights.
  std::optional<HydroChain> hydro_chain;
  if (!sys.reservoir_array.empty()) {
    hydro_chain.emplace(sys);
    const HydroChain& chain = *hydro_chain;
    for (auto& rsv : sys.reservoir_array) {
      std::optional<double> value;
      if (!rsv.energy_equivalent_factor.has_value()) {
        const double v = chain.value_from(rsv.junction) / reservoir_fcr(rsv);
        if (v > 0.0) {
          value = v;
        }
      }
      // Spill O&M cap (spill_om_cost.hpp) [USD per PHYSICAL hm³]:
      // 0.01 USD/MWh × E_chain [MW/(m³/s)] / 0.0036, E_chain = factor
      // [MWh per volume unit] × flow_conversion_rate, from the explicit
      // factor or the chain value — never from the fallback 1 below.
      // 0 = no plant downstream (no cap); set on the first pass so a
      // second pass does not read the fallback 1 as a real factor.
      if (!rsv.spill_om_cost_cap.has_value()) {
        const double e =
            rsv.energy_equivalent_factor.value_or(value.value_or(0.0));
        const double chain_mw = std::max(e, 0.0) * reservoir_fcr(rsv);
        rsv.spill_om_cost_cap = Reservoir::spill_om_max_energy_cost * chain_mw
            / spill_om_hm3_per_flow_hour;
      }
      eef_record(summary,
                 rsv.energy_equivalent_factor,
                 Reservoir::class_name.full_name(),
                 rsv.name,
                 rsv.uid,
                 value,
                 "downstream hydro chain");
    }
  }

  for (auto& lng : sys.lng_terminal_array) {
    std::optional<double> value;
    double sum = 0.0;
    std::size_t n = 0;
    for (const auto& link : lng.generators) {
      if (link.heat_rate > 0.0) {
        sum += 1.0 / link.heat_rate;
        ++n;
      }
    }
    if (n > 0) {
      value = sum / static_cast<double>(n);
    }
    eef_record(summary,
               lng.energy_equivalent_factor,
               LngTerminal::class_name.full_name(),
               lng.name,
               lng.uid,
               value,
               "generator heat_rate");
  }

  // Diesel tanks [MWh/m³]: the plain mean over the diesel generator links
  // of 1 / heat_rate (heat_rate in m³/MWh), as for the LngTerminal.
  {
    double sum = 0.0;
    std::size_t n = 0;
    for (const auto& link : sys.diesel_generator_link_array) {
      if (const double hr = link.heat_rate.value_or(0.0); hr > 0.0) {
        sum += 1.0 / hr;
        ++n;
      }
    }
    const auto value = n > 0
        ? std::optional<double> {sum / static_cast<double>(n)}
        : std::nullopt;
    for (auto& tank : sys.diesel_tank_array) {
      eef_record(summary,
                 tank.energy_equivalent_factor,
                 DieselTank::class_name.full_name(),
                 tank.name,
                 tank.uid,
                 value,
                 "diesel generator link heat_rate");
    }
  }

  // Fuel-oil tanks [MWh/m³]: the plain mean over the fuel-oil generator
  // links of 1 / heat_rate (heat_rate in m³/MWh), as for the DieselTank.
  {
    double sum = 0.0;
    std::size_t n = 0;
    for (const auto& link : sys.fuel_oil_generator_link_array) {
      if (const double hr = link.heat_rate.value_or(0.0); hr > 0.0) {
        sum += 1.0 / hr;
        ++n;
      }
    }
    const auto value = n > 0
        ? std::optional<double> {sum / static_cast<double>(n)}
        : std::nullopt;
    for (auto& tank : sys.fuel_oil_tank_array) {
      eef_record(summary,
                 tank.energy_equivalent_factor,
                 FuelOilTank::class_name.full_name(),
                 tank.name,
                 tank.uid,
                 value,
                 "fuel-oil generator link heat_rate");
    }
  }

  // Coal stockpiles [MWh/t]: the plain mean over the coal generator links
  // of hv / heat_rate, hv the heating value [GJ/t] of the grade of the
  // link's first node (graded: heat_rate in GJ/MWh), or 1 for an
  // ungraded node (heat_rate in t/MWh).
  {
    const auto heating_value = [&sys](const SingleId& node_ref)
    {
      const auto nit =
          std::ranges::find_if(sys.coal_node_array,
                               [&](const CoalNode& nd)
                               {
                                 return node_ref == SingleId {nd.uid}
                                 || node_ref == SingleId {nd.name};
                               });
      if (nit == sys.coal_node_array.end() || !nit->grade) {
        return 1.0;
      }
      const auto& gref = *nit->grade;
      const auto git = std::ranges::find_if(
          sys.coal_grade_array,
          [&](const CoalGrade& g)
          { return gref == SingleId {g.uid} || gref == SingleId {g.name}; });
      return git == sys.coal_grade_array.end()
          ? 1.0
          : git->heating_value.value_or(1.0);
    };
    double sum = 0.0;
    std::size_t n = 0;
    for (const auto& link : sys.coal_generator_link_array) {
      const double hr = link.heat_rate.value_or(0.0);
      OptSingleId node = link.coal_node;
      if (!node && !link.blend.empty()) {
        node = link.blend.front().coal_node;
      }
      if (hr > 0.0 && node) {
        sum += heating_value(*node) / hr;
        ++n;
      }
    }
    const auto value = n > 0
        ? std::optional<double> {sum / static_cast<double>(n)}
        : std::nullopt;
    for (auto& pile : sys.coal_stockpile_array) {
      eef_record(summary,
                 pile.energy_equivalent_factor,
                 CoalStockpile::class_name.full_name(),
                 pile.name,
                 pile.uid,
                 value,
                 "coal generator link heat_rate");
    }
  }

  // Gas line pack [MWh/km³]: the plain mean over the gas turbines of
  // 1 / heat_rate (heat_rate in km³/MWh), as for the LngTerminal.  Only
  // pipes with `linepack` carry a state.
  {
    double sum = 0.0;
    std::size_t n = 0;
    for (const auto& gt : sys.gas_turbine_array) {
      if (const double hr = eef_inline_mean(gt.heat_rate).value_or(0.0);
          hr > 0.0)
      {
        sum += 1.0 / hr;
        ++n;
      }
    }
    const auto value = n > 0
        ? std::optional<double> {sum / static_cast<double>(n)}
        : std::nullopt;
    for (auto& pipe : sys.gas_pipe_array) {
      if (!pipe.linepack.value_or(false)) {
        continue;
      }
      eef_record(summary,
                 pipe.energy_equivalent_factor,
                 GasPipe::class_name.full_name(),
                 pipe.name,
                 pipe.uid,
                 value,
                 "gas turbine heat_rate");
    }
  }

  // Volume rights [MWh/hm³]: the water of the right is water of its
  // source reservoir, valued by that reservoir's downstream hydro chain
  // over the right's own flow_conversion_rate.  A child right without a
  // `reservoir` takes the source of the first right up its
  // `right_reservoir` chain.  No source reservoir or no plant downstream:
  // a pure ledger without energy conversion (left unset: the SDDP
  // elastic price falls back to the mean price of the energy states).
  if (!sys.volume_right_array.empty()) {
    const EefIndex rights(sys.volume_right_array);
    const EefIndex reservoirs(sys.reservoir_array);
    const auto source_reservoir =
        [&](std::size_t i) -> std::optional<std::size_t>
    {
      // Bounded walk: a cyclic right_reservoir chain stops here.
      for (std::size_t hop = 0; hop <= sys.volume_right_array.size(); ++hop) {
        const auto& vr = sys.volume_right_array[i];
        if (vr.reservoir) {
          return reservoirs.find(*vr.reservoir);
        }
        if (!vr.right_reservoir) {
          return std::nullopt;
        }
        const auto parent = rights.find(*vr.right_reservoir);
        if (!parent) {
          return std::nullopt;
        }
        i = *parent;
      }
      return std::nullopt;
    };
    for (std::size_t i = 0; i < sys.volume_right_array.size(); ++i) {
      auto& vr = sys.volume_right_array[i];
      if (vr.energy_equivalent_factor.has_value()) {
        ++summary.explicit_set;
        continue;
      }
      double value = 0.0;
      if (const auto r = source_reservoir(i); r && hydro_chain) {
        const double fcr = vr.flow_conversion_rate.value_or(
            VolumeRight::default_flow_conversion_rate);
        if (fcr > 0.0) {
          value =
              hydro_chain->value_from(sys.reservoir_array[*r].junction) / fcr;
        }
      }
      if (value > 0.0) {
        vr.energy_equivalent_factor = value;
        ++summary.filled;
        SPDLOG_DEBUG(
            "energy_equivalent_factor {} '{}' (uid {}) = {:.6g} (source "
            "reservoir hydro chain)",
            VolumeRight::class_name.full_name(),
            vr.name,
            vr.uid,
            value);
      } else {
        ++summary.exempt;
        SPDLOG_DEBUG(
            "energy_equivalent_factor: {} '{}' (uid {}) has no source "
            "reservoir with a plant downstream (no energy conversion)",
            VolumeRight::class_name.full_name(),
            vr.name,
            vr.uid);
      }
    }
  }

  eef_fill_output_efficiency(
      summary, sys.battery_array, Battery::class_name.full_name());
  eef_fill_output_efficiency(summary,
                             sys.thermal_storage_array,
                             ThermalStorage::class_name.full_name());
  eef_fill_output_efficiency(summary,
                             sys.hydrogen_storage_array,
                             HydrogenStorage::class_name.full_name());
  eef_fill_output_efficiency(summary,
                             sys.ammonia_storage_array,
                             AmmoniaStorage::class_name.full_name());
  eef_fill_output_efficiency(summary,
                             sys.commodity_storage_array,
                             CommodityStorage::class_name.full_name());

  eef_log_exempt(
      summary, sys.allowance_pool_array, AllowancePool::class_name.full_name());
  eef_log_exempt(
      summary, sys.emission_zone_array, EmissionZone::class_name.full_name());
  eef_log_exempt(summary,
                 sys.decision_variable_array,
                 DecisionVariable::class_name.full_name());

  if (summary.filled + summary.fallback > 0) {
    SPDLOG_INFO(
        "  energy_equivalent_factor: {} filled, {} set to 1 (no rule, "
        "warned), {} explicit, {} exempt non-energy states",
        summary.filled,
        summary.fallback,
        summary.explicit_set,
        summary.exempt);
  }
  return summary;
}

}  // namespace gtopt
