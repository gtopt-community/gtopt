/**
 * @file      carrier_link_lp.cpp
 * @brief     CarrierLinkLP — directed link between two nodes of a carrier
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>

#include <gtopt/carrier_link_lp.hpp>
#include <gtopt/carrier_loop.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/coal_route_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/diesel_route_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/fuel_oil_route_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{
/// The element class of a link data struct (what `sc.elements<>()` holds),
/// for the lossless loop scan.
template<typename Link>
struct carrier_link_lp_of;
template<>
struct carrier_link_lp_of<DieselRoute>
{
  using type = DieselRouteLP;
};
template<>
struct carrier_link_lp_of<FuelOilRoute>
{
  using type = FuelOilRouteLP;
};
template<>
struct carrier_link_lp_of<CoalRoute>
{
  using type = CoalRouteLP;
};
}  // namespace

template<typename Link, typename NodeLP, auto NodeA, auto NodeB>
CarrierLinkLP<Link, NodeLP, NodeA, NodeB>::CarrierLinkLP(const Link& plink,
                                                         const InputContext& ic)
    : CapacityBase(plink, ic, Element::class_name)
    , fmin_(ic, Element::class_name, this->id(), std::move(this->object().fmin))
    , fmax_(ic, Element::class_name, this->id(), std::move(this->object().fmax))
    , cost_(ic, Element::class_name, this->id(), std::move(this->object().cost))
    , efficiency_(ic,
                  Element::class_name,
                  this->id(),
                  std::move(this->object().efficiency))
    , m_lossless_(ic.system_context().options().lossless())
{
  static_assert(SameCarrier<Link, typename NodeLP::Element>,
                "CarrierLinkLP: the link and its nodes must share a carrier");
}

template<typename Link, typename NodeLP, auto NodeA, auto NodeB>
bool CarrierLinkLP<Link, NodeLP, NodeA, NodeB>::is_built(
    const SystemContext& sc, const StageLP& stage) const
{
  using NodeSId = ObjectSingleId<NodeLP>;
  const auto& data = this->object();
  return this->is_active(stage)
      && sc.element<NodeLP>(NodeSId {data.*NodeA}).is_active(stage)
      && sc.element<NodeLP>(NodeSId {data.*NodeB}).is_active(stage);
}

template<typename Link, typename NodeLP, auto NodeA, auto NodeB>
bool CarrierLinkLP<Link, NodeLP, NodeA, NodeB>::add_to_lp(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp)
{
  static constexpr auto cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();
  using NodeSId = ObjectSingleId<NodeLP>;

  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) [[unlikely]]
  {
    return false;
  }

  const auto& data = this->object();
  sc.register_ampl_type_metadata(ampl_name, this->uid(), data.type);

  // Out of service, or an end node out of service: no flow in this
  // stage (no columns, nothing stamped).
  const auto& node_a = sc.element<NodeLP>(NodeSId {data.*NodeA});
  const auto& node_b = sc.element<NodeLP>(NodeSId {data.*NodeB});
  if (!this->is_active(stage) || !node_a.is_active(stage)
      || !node_b.is_active(stage))
  {
    return true;
  }

  auto&& [opt_capacity, capacity_col] = this->capacity_and_col(stage, lp);
  const double stage_capacity = opt_capacity.value_or(LinearProblem::DblMax);

  const auto& blocks = stage.blocks();
  const auto stage_uid = stage.uid();
  const auto scen_uid = scenario.uid();
  const auto& brows_a = node_a.balance_rows_at(scenario, stage);
  const auto& brows_b = node_b.balance_rows_at(scenario, stage);

  // Lossless mode: a link that runs against an earlier link of the same
  // class between the same two nodes folds into its column
  // (carrier_loop.hpp).
  using LinkLP = carrier_link_lp_of<Link>::type;
  CarrierLoop loop;
  if (m_lossless_) {
    if (!m_loop_arc_) {
      m_loop_arc_ = CarrierArc {
          .from_carrier = Link::carrier,
          .from = node_a.uid(),
          .to_carrier = Link::carrier,
          .to = node_b.uid(),
      };
    }
    // `scan` stops at this element, found by its base subobject (no
    // downcast).
    const void* self = nullptr;
    for (const auto& e : sc.elements<LinkLP>()) {
      if (const CarrierLinkLP* base = &e; base == this) {
        self = &e;
        break;
      }
    }
    loop.scan<LinkLP>(sc, scenario, stage, *m_loop_arc_, self);
  }

  BIndexHolder<ColIndex> cols;
  BIndexHolder<RowIndex> crows;
  map_reserve(cols, blocks.size());

  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const auto ctx = make_block_context(scen_uid, stage_uid, buid);
    const double lo = std::max(0.0, fmin_.at(stage_uid, buid).value_or(0.0));
    const double hi =
        std::min(fmax_.at(stage_uid, buid).value_or(LinearProblem::DblMax),
                 stage_capacity);
    const double cost = cost_.at(stage_uid, buid).value_or(0.0);
    // Lossless mode: a route in each direction would burn the shrinkage.
    const double eff = sc.options().lossless()
        ? 1.0
        : efficiency_.at(stage_uid, buid).value_or(1.0);

    const auto col = lp.add_col(SparseCol {
        .lowb = lo,
        .uppb = std::max(lo, hi),
        // Freight is money: 0 tCO₂-eq under objective_mode = emissions.
        .cost = CostHelper::block_ecost(
            scenario,
            stage,
            block,
            reported_emission_cost(sc.options(), cost, {})),
        .class_name = cname,
        .variable_name = FlowName,
        .variable_uid = this->uid(),
        .context = ctx,
    });
    cols[buid] = col;

    if (capacity_col) {
      auto crow =
          SparseRow {
              .class_name = cname,
              .constraint_name = CapacityName,
              .variable_uid = this->uid(),
              .context = ctx,
          }
              .greater_equal(0);
      crow[*capacity_col] = 1;
      crow[col] = -1;
      crows[buid] = lp.add_row(std::move(crow));
    }

    lp.row_at(brows_a.at(buid))[col] = -1.0;
    lp.row_at(brows_b.at(buid))[col] = +eff;
  }

  const auto st_key = std::tuple {scen_uid, stage_uid};
  flow_cols_[st_key] = std::move(cols);
  if (!crows.empty()) {
    capacity_rows_[st_key] = std::move(crows);
  }

  if (!Law::add_rows(*this, sc, scenario, stage, lp, flow_cols_.at(st_key))) {
    return false;
  }

  if (m_loop_arc_) {
    auto& columns = m_loop_columns_[st_key];
    for (const auto& [buid, col] : flow_cols_.at(st_key)) {
      const CarrierLoopColumn own {
          .col = col,
      };
      columns[buid] = own;
      if (const auto fold = loop.fold(
              lp,
              buid,
              own,
              {
                  .class_name = cname,
                  .uid = this->uid(),
                  .context = make_block_context(scen_uid, stage_uid, buid),
              }))
      {
        m_loop_folds_[st_key][buid] = *fold;
      }
    }
  }

  sc.add_ampl_variable(
      ampl_name, this->uid(), FlowName, scenario, stage, flow_cols_.at(st_key));
  return true;
}

template<typename Link, typename NodeLP, auto NodeA, auto NodeB>
bool CarrierLinkLP<Link, NodeLP, NodeA, NodeB>::add_to_output(
    OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;
  const auto pid = this->id();
  // Lossless: a signed (lead) column gives its positive part, a folded one
  // the negative part of its lead.
  if (m_lossless_) {
    out.add_col_sol_values(
        cname.full_name(),
        FlowName,
        pid,
        carrier_loop_solution([&](ColIndex c) { return out.primal(c); },
                              flow_cols_,
                              m_loop_folds_));
  } else {
    out.add_col_sol(cname, FlowName, pid, flow_cols_);
  }
  out.add_col_cost(cname, FlowName, pid, flow_cols_);
  out.add_row_dual(cname, CapacityName, pid, capacity_rows_);
  return CapacityBase::add_to_output(out);
}

template class CarrierLinkLP<DieselRoute,
                             DieselNodeLP,
                             &DieselRoute::diesel_node_a,
                             &DieselRoute::diesel_node_b>;
template class CarrierLinkLP<FuelOilRoute,
                             FuelOilNodeLP,
                             &FuelOilRoute::fuel_oil_node_a,
                             &FuelOilRoute::fuel_oil_node_b>;
template class CarrierLinkLP<CoalRoute,
                             CoalNodeLP,
                             &CoalRoute::coal_node_a,
                             &CoalRoute::coal_node_b>;

}  // namespace gtopt
