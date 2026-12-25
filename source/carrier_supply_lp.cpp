/**
 * @file      carrier_supply_lp.cpp
 * @brief     CarrierSupplyLP — carrier source at a balance node
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Same LP as ``GasSupplyLP`` (see ``carrier_supply_lp.hpp``), plus the
 * shared ship-arrival option (``arrivals``).
 */

#include <algorithm>
#include <limits>
#include <numeric>
#include <string>

#include <gtopt/ampl_variable.hpp>
#include <gtopt/carrier_supply_lp.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/coal_supply_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/firewood_node_lp.hpp>
#include <gtopt/firewood_supply_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/fuel_oil_supply_lp.hpp>
#include <gtopt/kerosene_node_lp.hpp>
#include <gtopt/kerosene_supply_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lpg_node_lp.hpp>
#include <gtopt/lpg_supply_lp.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

std::vector<UnloadWindow> queue_berth(std::span<const BerthCargo> cargoes,
                                      Uid scenario_uid)
{
  struct Pending
  {
    double ready {0.0};
    std::size_t order {0};
    const BerthCargo* bc {nullptr};
  };
  std::vector<Pending> pending;
  pending.reserve(cargoes.size());
  for (std::size_t i = 0; i < cargoes.size(); ++i) {
    const auto& bc = cargoes[i];
    const auto& c = *bc.cargo;
    if (c.cargo <= 0.0 || c.unloading_rate.value_or(0.0) <= 0.0
        || std::ranges::contains(c.cancelled, scenario_uid))
    {
      continue;
    }
    double delay = 0.0;
    for (const auto& d : c.delay) {
      if (d.scenario == scenario_uid) {
        delay += d.hours;
      }
    }
    pending.push_back({.ready = c.arrival + delay, .order = i, .bc = &bc});
  }
  std::ranges::stable_sort(pending, {}, &Pending::ready);

  std::vector<UnloadWindow> windows;
  windows.reserve(pending.size());
  double berth_free = -std::numeric_limits<double>::infinity();
  for (const auto& p : pending) {
    const auto& c = *p.bc->cargo;
    const double rate = c.unloading_rate.value_or(0.0);  // > 0: see above
    const double start = std::max(p.ready, berth_free);
    const double end = start + (c.cargo / rate);
    berth_free = end;
    windows.push_back({
        .start = start,
        .end = end,
        .rate = rate,
        .price = c.price,
        .own = p.bc->own,
        .cargo = &c,
    });
  }
  return windows;
}

template<typename Supply, typename NodeLP, auto NodeRef>
CarrierSupplyLP<Supply, NodeLP, NodeRef>::CarrierSupplyLP(
    const Supply& supply, const InputContext& ic)
    : Base(supply, ic, Element::class_name)
    , fmin_(ic, Element::class_name, this->id(), std::move(this->object().fmin))
    , fmax_(ic, Element::class_name, this->id(), std::move(this->object().fmax))
    , cost_(ic, Element::class_name, this->id(), std::move(this->object().cost))
{
  static_assert(SameCarrier<Supply, typename NodeLP::Element>,
                "CarrierSupplyLP: the supply and its node must share a "
                "carrier");
}

template<typename Supply, typename NodeLP, auto NodeRef>
const std::vector<UnloadWindow>&
CarrierSupplyLP<Supply, NodeLP, NodeRef>::own_windows(
    const SystemContext& sc, const ScenarioLP& scenario)
  requires SupplyWithArrivals<Supply>
{
  using SupplyLP = carrier_supply_lp_of<Supply>::type;
  const auto scen_uid = scenario.uid();
  if (const auto it = windows_.find(scen_uid); it != windows_.end()) {
    return it->second;
  }

  // Every cargo of every supply of this carrier at the same berth (a
  // berth defaults to the name of its supply).
  const auto& data = this->object();
  const auto berth_of = [](const auto& supply, const CargoArrival& c)
  { return c.berth.value_or(supply.name); };
  std::vector<std::string> my_berths;
  for (const auto& c : data.arrivals) {
    auto b = berth_of(data, c);
    if (!std::ranges::contains(my_berths, b)) {
      my_berths.push_back(std::move(b));
    }
  }

  std::vector<UnloadWindow> own;
  for (const auto& berth : my_berths) {
    std::vector<BerthCargo> cargoes;
    for (const auto& other : sc.template elements<SupplyLP>()) {
      const auto& od = other.object();
      const bool is_self = (other.uid() == this->uid());
      for (const auto& c : od.arrivals) {
        if (berth_of(od, c) == berth) {
          cargoes.push_back({.cargo = &c, .own = is_self});
        }
      }
    }
    for (auto&& w : queue_berth(cargoes, scen_uid.value())) {
      if (w.own) {
        SPDLOG_INFO(
            "{} '{}' scenario {}: cargo '{}' at berth '{}' unloads "
            "[{:.2f}, {:.2f}] h (cargo {:.6g} at {:.6g}/h)",
            Element::class_name.full_name(),
            data.name,
            scen_uid.value(),
            w.cargo->name.value_or(""),
            berth,
            w.start,
            w.end,
            w.cargo->cargo,
            w.rate);
        own.push_back(w);
      }
    }
  }
  warn_lost_cargo(sc, scenario, own);
  return windows_[scen_uid] = std::move(own);
}

template<typename Supply, typename NodeLP, auto NodeRef>
void CarrierSupplyLP<Supply, NodeLP, NodeRef>::warn_lost_cargo(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const std::vector<UnloadWindow>& windows) const
  requires SupplyWithArrivals<Supply>
{
  // Arrival hours run on the cumulative block-duration axis (stage
  // timeinit + block durations, in block order): a cargo enters only in
  // the blocks of stages where the supply and its node are built.  The
  // part of an unloading window outside them (an inactive stage or
  // node, a gap between stages, beyond the horizon) is never injected.
  const auto& stages = sc.simulation().stages();
  for (const auto& w : windows) {
    double injected = 0.0;
    for (const auto& stage : stages) {
      if (!is_built(sc, stage)) {
        continue;
      }
      double t0 = stage.timeinit();
      for (const auto& block : stage.blocks()) {
        const double t1 = t0 + block.duration();
        injected +=
            std::max(0.0, std::min(w.end, t1) - std::max(w.start, t0)) * w.rate;
        t0 = t1;
      }
    }
    const double cargo = (w.end - w.start) * w.rate;
    const double lost = cargo - injected;
    if (lost > 1e-9 * std::max(1.0, cargo)) {
      SPDLOG_WARN(
          "{} '{}' scenario {}: cargo '{}' loses {:.6g} of {:.6g} — its "
          "unloading window [{:.2f}, {:.2f}] h falls partly outside the "
          "blocks where the supply and its node are active (inactive "
          "stage or node, or beyond the horizon)",
          Element::class_name.full_name(),
          this->object().name,
          scenario.uid().value(),
          w.cargo->name.value_or(""),
          lost,
          cargo,
          w.start,
          w.end);
    }
  }
}

template<typename Supply, typename NodeLP, auto NodeRef>
bool CarrierSupplyLP<Supply, NodeLP, NodeRef>::is_built(
    const SystemContext& sc, const StageLP& stage) const
{
  using NodeSId = ObjectSingleId<NodeLP>;
  return this->is_active(stage)
      && sc.element<NodeLP>(NodeSId {this->object().*NodeRef}).is_active(stage);
}

template<typename Supply, typename NodeLP, auto NodeRef>
bool CarrierSupplyLP<Supply, NodeLP, NodeRef>::add_to_lp(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();
  using NodeSId = ObjectSingleId<NodeLP>;

  if (!this->is_active(stage)) {
    return true;
  }
  const auto& data = this->object();
  const auto& node = sc.element<NodeLP>(NodeSId {data.*NodeRef});
  if (!node.is_active(stage)) {
    return true;
  }
  const auto& brows = node.balance_rows_at(scenario, stage);
  const auto& blocks = stage.blocks();
  const auto stage_uid = stage.uid();
  const auto scen_uid = scenario.uid();
  const double cost = cost_.at(stage_uid).value_or(0.0);

  // Ship arrivals: realised unloading windows of this supply's cargoes.
  const bool has_arrivals = [&]
  {
    if constexpr (SupplyWithArrivals<Supply>) {
      return !data.arrivals.empty();
    } else {
      return false;
    }
  }();
  const std::vector<UnloadWindow> no_windows;
  const std::vector<UnloadWindow>* windows_ptr = &no_windows;
  if constexpr (SupplyWithArrivals<Supply>) {
    if (has_arrivals) {
      windows_ptr = &own_windows(sc, scenario);
    }
  }
  const auto& windows = *windows_ptr;
  const double default_fmax = has_arrivals ? 0.0 : LinearProblem::DblMax;

  BIndexHolder<ColIndex> cols;
  map_reserve(cols, blocks.size());
  double t0 = stage.timeinit();
  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const double t1 = t0 + block.duration();
    double lo = std::max(0.0, fmin_.at(stage_uid, buid).value_or(0.0));
    double hi = fmax_.at(stage_uid, buid).value_or(default_fmax);
    double bcost = cost;
    // Unloading in this block: fixed mean injection at the cargo price.
    double volume = 0.0;
    double value = 0.0;
    for (const auto& w : windows) {
      const double overlap = std::min(w.end, t1) - std::max(w.start, t0);
      if (overlap > 0.0) {
        volume += overlap * w.rate;
        value += overlap * w.rate * w.price.value_or(cost);
      }
    }
    if (volume > 0.0 && block.duration() > 0.0) {
      lo = hi = volume / block.duration();
      bcost = value / volume;
    }
    t0 = t1;
    const auto col = lp.add_col(SparseCol {
        .lowb = lo,
        .uppb = std::max(lo, hi),
        // A fuel purchase is money: under objective_mode = emissions it
        // costs 0 tCO₂-eq (the fuel emits where it is burnt).
        .cost = CostHelper::block_ecost(
            scenario,
            stage,
            block,
            reported_emission_cost(sc.options(), bcost, {})),
        .class_name = cname,
        .variable_name = FlowName,
        .variable_uid = this->uid(),
        .context = make_block_context(scen_uid, stage_uid, buid),
    });
    cols[buid] = col;
    lp.row_at(brows.at(buid))[col] = 1.0;
  }

  if (const auto& vol = data.volume) {
    // volume: Σ_b Δt_b f_b ≤ volume over the stage.  Stage-volume
    // (stock) row: its dual is a $/volume-unit commodity price, read
    // back without the block-duration term (Energy).
    SparseRow row {
        .cost_scale_type = ConstraintScaleType::Energy,
        .class_name = cname,
        .constraint_name = VolumeName,
        .variable_uid = this->uid(),
        .context = make_stage_context(scen_uid, stage_uid),
    };
    for (const auto& block : blocks) {
      row[cols.at(block.uid())] = block.duration();
    }
    volume_rows_[{scen_uid, stage_uid}] =
        lp.add_row(std::move(row).less_equal(*vol));
  }

  const auto st_key = std::tuple {scen_uid, stage_uid};
  flow_cols_[st_key] = std::move(cols);
  sc.add_ampl_variable(
      ampl_name, this->uid(), FlowName, scenario, stage, flow_cols_.at(st_key));
  if (sc.need_ampl_element_metadata(ampl_name, this->uid())) {
    AmplElementMetadata metadata;
    metadata.reserve(2);
    if (const auto& t = data.type) {
      metadata.emplace_back(NodeLP::TypeKey, *t);
    }
    metadata.emplace_back(NodeLP::NodeKey, ampl_metadata_uid(node.uid()));
    sc.register_ampl_element_metadata(
        ampl_name, this->uid(), std::move(metadata));
  }
  return true;
}

template<typename Supply, typename NodeLP, auto NodeRef>
bool CarrierSupplyLP<Supply, NodeLP, NodeRef>::add_to_output(
    OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  out.add_col_sol(cname, FlowName, this->id(), flow_cols_);
  out.add_col_cost(cname, FlowName, this->id(), flow_cols_);
  out.add_row_dual(cname, VolumeName, this->id(), volume_rows_);
  return true;
}

template class CarrierSupplyLP<DieselSupply,
                               DieselNodeLP,
                               &DieselSupply::diesel_node>;
template class CarrierSupplyLP<FuelOilSupply,
                               FuelOilNodeLP,
                               &FuelOilSupply::fuel_oil_node>;
template class CarrierSupplyLP<CoalSupply, CoalNodeLP, &CoalSupply::coal_node>;
template class CarrierSupplyLP<FirewoodSupply,
                               FirewoodNodeLP,
                               &FirewoodSupply::firewood_node>;
template class CarrierSupplyLP<LpgSupply, LpgNodeLP, &LpgSupply::lpg_node>;
template class CarrierSupplyLP<KeroseneSupply,
                               KeroseneNodeLP,
                               &KeroseneSupply::kerosene_node>;

}  // namespace gtopt
