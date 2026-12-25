/**
 * @file      carrier_generator_link_lp.cpp
 * @brief     CarrierGeneratorLinkLP — generator fuel draw from a node
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <tuple>
#include <vector>

#include <gtopt/carrier_generator_link_lp.hpp>
#include <gtopt/coal_generator_link_lp.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/diesel_generator_link_lp.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/firewood_generator_link_lp.hpp>
#include <gtopt/firewood_node_lp.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/fuel_oil_generator_link_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/fuel_period.hpp>
#include <gtopt/gas_turbine_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{

/// ``gen.fuel_schedule`` resolved to horizon positions (stage index,
/// block position inside that stage), sorted; entries with an unknown
/// carrier, stage or block are dropped (reported by validate_planning).
[[nodiscard]] std::vector<FuelPeriodPos> carrier_gen_link_schedule_points(
    const SystemContext& sc, const Generator& gen)
{
  const auto& stages = sc.simulation().stages();
  std::vector<FuelPeriodPos> points;
  points.reserve(gen.fuel_schedule.size());
  for (const auto& fp : gen.fuel_schedule) {
    const auto carrier = enum_from_name<Carrier>(fp.fuel_carrier);
    const auto sit = std::ranges::find_if(
        stages,
        [&](const StageLP& st) { return st.uid().value() == fp.stage; });
    if (!carrier || sit == stages.end()) {
      continue;  // reported by validate_planning
    }
    std::ptrdiff_t bpos = -1;
    if (fp.block) {
      const auto& sblocks = sit->blocks();
      const auto bit = std::ranges::find_if(
          sblocks, [&](const auto& b) { return b.uid().value() == *fp.block; });
      if (bit == sblocks.end()) {
        continue;
      }
      bpos = std::distance(sblocks.begin(), bit);
    }
    points.push_back({
        .stage = static_cast<std::size_t>(sit - stages.begin()),
        .block = bpos,
        .carrier = *carrier,
    });
  }
  std::ranges::stable_sort(points);
  return points;
}

/// Position of @p stage in the simulation (its size when absent).
[[nodiscard]] std::size_t carrier_gen_link_stage_pos(const SystemContext& sc,
                                                     const StageLP& stage)
{
  const auto& stages = sc.simulation().stages();
  const auto here = std::ranges::find_if(
      stages, [&](const StageLP& st) { return st.uid() == stage.uid(); });
  return static_cast<std::size_t>(here - stages.begin());
}

/// ``mask |= fuel_in_use_mask(carrier)``: a link of @p carrier in
/// service fuels @p gen where that carrier is in use.
void carrier_gen_link_or_mask(std::vector<bool>& mask,
                              const SystemContext& sc,
                              const GeneratorLP& gen,
                              const StageLP& stage,
                              Carrier carrier)
{
  const auto in_use = fuel_in_use_mask(sc, gen.generator(), stage, carrier);
  for (std::size_t b = 0; b < mask.size(); ++b) {
    mask[b] = mask[b] || in_use[b];
  }
}

/// The single-node links ``LinkLP`` (node ``NodeLP`` at ``NodeRef``) of
/// @p gen in service in @p stage, added to @p mask.
template<typename LinkLP, typename NodeLP, auto NodeRef>
void carrier_gen_link_add_fed(std::vector<bool>& mask,
                              const SystemContext& sc,
                              const GeneratorLP& gen,
                              const StageLP& stage)
{
  for (const auto& link : sc.elements<LinkLP>()) {
    const auto& data = link.object();
    if (link.is_active(stage)
        && sc.element<GeneratorLP>(GeneratorLPSId {data.generator}).uid()
            == gen.uid()
        && sc.element<NodeLP>(ObjectSingleId<NodeLP> {data.*NodeRef})
               .is_active(stage))
    {
      carrier_gen_link_or_mask(mask, sc, gen, stage, LinkLP::Element::carrier);
    }
  }
}

}  // namespace

std::optional<Carrier> scheduled_fuel(const SystemContext& sc,
                                      const Generator& gen,
                                      const StageLP& stage,
                                      std::size_t block_pos)
{
  if (gen.fuel_schedule.empty()) {
    return std::nullopt;
  }
  return fuel_in_use(carrier_gen_link_schedule_points(sc, gen),
                     {
                         .stage = carrier_gen_link_stage_pos(sc, stage),
                         .block = static_cast<std::ptrdiff_t>(block_pos),
                     });
}

std::vector<bool> fuel_in_use_mask(const SystemContext& sc,
                                   const Generator& gen,
                                   const StageLP& stage,
                                   Carrier carrier)
{
  const auto nblocks = stage.blocks().size();
  if (gen.fuel_schedule.empty()) {
    return std::vector<bool>(nblocks, true);
  }
  const auto points = carrier_gen_link_schedule_points(sc, gen);
  const auto stage_pos = carrier_gen_link_stage_pos(sc, stage);
  std::vector<bool> mask;
  mask.reserve(nblocks);
  for (std::size_t b = 0; b < nblocks; ++b) {
    const auto in_use = fuel_in_use(points,
                                    {
                                        .stage = stage_pos,
                                        .block = static_cast<std::ptrdiff_t>(b),
                                    });
    mask.push_back(in_use && *in_use == carrier);
  }
  return mask;
}

bool generator_has_gas_draw(const SystemContext& sc,
                            const GeneratorLP& gen,
                            const StageLP& stage)
{
  const auto is_gen = [&](const SingleId& sid)
  { return sc.element<GeneratorLP>(GeneratorLPSId {sid}).uid() == gen.uid(); };
  for (const auto& t : sc.elements<LngTerminalLP>()) {
    if (!t.is_active(stage)) {
      continue;
    }
    for (const auto& l : t.terminal().generators) {
      if (is_gen(l.generator)) {
        return true;
      }
    }
  }
  return std::ranges::any_of(
      sc.elements<GasTurbineLP>(),
      [&](const GasTurbineLP& gt)
      { return gt.is_active(stage) && is_gen(gt.gas_turbine().generator); });
}

std::vector<bool> carrier_link_fed_mask(const SystemContext& sc,
                                        const GeneratorLP& gen,
                                        const StageLP& stage)
{
  std::vector<bool> mask(stage.blocks().size(), false);
  carrier_gen_link_add_fed<DieselGeneratorLinkLP,
                           DieselNodeLP,
                           &DieselGeneratorLink::diesel_node>(
      mask, sc, gen, stage);
  carrier_gen_link_add_fed<FuelOilGeneratorLinkLP,
                           FuelOilNodeLP,
                           &FuelOilGeneratorLink::fuel_oil_node>(
      mask, sc, gen, stage);
  carrier_gen_link_add_fed<FirewoodGeneratorLinkLP,
                           FirewoodNodeLP,
                           &FirewoodGeneratorLink::firewood_node>(
      mask, sc, gen, stage);
  for (const auto& link : sc.elements<CoalGeneratorLinkLP>()) {
    const auto& data = link.coal_generator_link();
    if (!link.is_active(stage)
        || sc.element<GeneratorLP>(GeneratorLPSId {data.generator}).uid()
            != gen.uid())
    {
      continue;
    }
    if (std::ranges::any_of(link.nodes(),
                            [&](const SingleId& sid)
                            {
                              return sc.element<CoalNodeLP>(CoalNodeLPSId {sid})
                                  .is_active(stage);
                            }))
    {
      carrier_gen_link_or_mask(mask, sc, gen, stage, Carrier::Coal);
    }
  }
  return mask;
}

std::size_t pin_unfuelled_generator(const SystemContext& sc,
                                    const GeneratorLP& gen,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    LinearProblem& lp,
                                    std::string_view class_name,
                                    Uid link_uid,
                                    const std::vector<bool>& pin_at)
{
  const auto& gen_cols = gen.lookup_generation_cols(scenario, stage);
  const auto* noload_cmt = find_noload_fuel_commitment(sc, gen);
  std::vector<const CommitmentLP*> cmts;
  for (const auto& cmt : sc.elements<CommitmentLP>()) {
    if (cmt.targets_generator()
        && sc.element<GeneratorLP>(cmt.generator_sid()).uid() == gen.uid())
    {
      cmts.push_back(&cmt);
    }
  }
  std::size_t added = 0;
  std::size_t bpos = 0;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const bool pin = bpos < pin_at.size() && pin_at[bpos];
    ++bpos;
    if (!pin) {
      continue;
    }
    SparseRow row {
        .class_name = class_name,
        .constraint_name = NoFuelName,
        .variable_uid = link_uid,
        .context = make_block_context(scenario.uid(), stage.uid(), buid),
    };
    if (const auto it = gen_cols.find(buid); it != gen_cols.end()) {
      row[it->second] = 1.0;
    }
    for (const auto& [col, coef] :
         generator_fuel_burn_legs(gen, noload_cmt, scenario, stage, buid))
    {
      if (coef != 0.0) {
        row[col] = 1.0;
      }
    }
    for (const auto* cmt : cmts) {
      if (const auto u = cmt->lookup_status_col(scenario, stage, buid)) {
        row[*u] = 1.0;
      }
    }
    if (row.size() == 0) {
      continue;
    }
    std::ignore = lp.add_row(std::move(row).less_equal(0.0));
    ++added;
  }
  return added;
}

const CommitmentLP* link_noload_commitment(const SystemContext& sc,
                                           const GeneratorLP& gen,
                                           const OptReal& link_hr)
{
  return link_hr ? nullptr : find_noload_fuel_commitment(sc, gen);
}

bool link_has_fuel_curve(const GeneratorLP& gen,
                         const OptReal& link_hr,
                         const CommitmentLP* noload_cmt)
{
  return link_hr.has_value() || gen.has_heat_rate_segments()
      || noload_cmt != nullptr || gen.generator().heat_rate.has_value();
}

LpFailure link_no_fuel_curve_failure(const GeneratorLP& gen)
{
  return {
      .field = "heat_rate",
      .value = "unset",
      .expected =
          "a link heat_rate, or a generator with its own "
          "fuel curve (heat_rate, heat_rate_segments or a "
          "committed noload_fuel)",
      .detail = std::format("generator {} burns no fuel", gen.uid()),
  };
}

std::vector<std::pair<ColIndex, double>> link_fuel_burn_legs(
    const GeneratorLP& gen,
    const BIndexHolder<ColIndex>& gen_cols,
    const OptReal& link_hr,
    const CommitmentLP* noload_cmt,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid)
{
  if (!link_hr) {
    return generator_fuel_burn_legs(gen, noload_cmt, scenario, stage, buid);
  }
  std::vector<std::pair<ColIndex, double>> legs;
  if (const auto it = gen_cols.find(buid); it != gen_cols.end()) {
    legs.emplace_back(it->second, *link_hr);
  }
  return legs;
}

double link_srmc_heat_rate(const GeneratorLP& gen,
                           const OptReal& link_hr,
                           StageUid suid,
                           BlockUid buid)
{
  if (link_hr) {
    return *link_hr;
  }
  if (gen.has_heat_rate_segments()) {
    return gen.generator().heat_rate_segments.front();
  }
  return gen.param_heat_rate(suid, buid).value_or(0.0);
}

std::vector<std::pair<ColIndex, double>> reserve_activation_burn_legs(
    const SystemContext& sc,
    const GeneratorLP& gen,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid,
    double heat_rate)
{
  std::vector<std::pair<ColIndex, double>> legs;
  if (!std::isfinite(heat_rate) || heat_rate <= 0.0) {
    return legs;
  }
  for (const auto& rp : sc.elements<ReserveProvisionLP>()) {
    if (!rp.has_generator() || rp.has_demand()
        || sc.element<GeneratorLP>(rp.generator_sid()).uid() != gen.uid())
    {
      continue;
    }
    const double gamma = rp.up_srmc_activation_factor(stage.uid(), buid);
    if (gamma <= 0.0) {
      continue;
    }
    if (const auto rcol = rp.lookup_up_provision_col(scenario, stage, buid)) {
      legs.emplace_back(*rcol, gamma * heat_rate);
    }
  }
  return legs;
}

template<typename Link, typename NodeLP, auto NodeRef>
CarrierGeneratorLinkLP<Link, NodeLP, NodeRef>::CarrierGeneratorLinkLP(
    const Link& link, const InputContext& ic)
    : Base(link, ic, Element::class_name)
{
  static_assert(SameCarrier<Link, typename NodeLP::Element>,
                "CarrierGeneratorLinkLP: the link and its node must share a "
                "carrier");
}

template<typename Link, typename NodeLP, auto NodeRef>
bool CarrierGeneratorLinkLP<Link, NodeLP, NodeRef>::add_to_lp(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();
  using NodeSId = ObjectSingleId<NodeLP>;

  const auto& data = this->object();
  sc.register_ampl_type_metadata(ampl_name, this->uid(), data.type);

  const auto& gen = sc.element<GeneratorLP>(GeneratorLPSId {data.generator});
  if (!gen.is_active(stage)) {
    return true;
  }
  const auto& gdata = gen.generator();
  const bool scheduled = !gdata.fuel_schedule.empty();
  const auto& node = sc.element<NodeLP>(NodeSId {data.*NodeRef});
  const bool link_on = this->is_active(stage);
  if (!link_on || !node.is_active(stage)) {
    // No fuel from this link here.  Where it is the unit's fuel, the
    // unit cannot run (it would burn fuel never drawn): pin it.  An
    // out-of-service link of a unit drawing gas from an active LNG
    // terminal / gas turbine leaves the unit to that draw.
    if (!link_on && generator_has_gas_draw(sc, gen, stage)) {
      return true;
    }
    const auto pin_at = fuel_in_use_mask(sc, gdata, stage, Link::carrier);
    const auto added = pin_unfuelled_generator(sc,
                                               gen,
                                               scenario,
                                               stage,
                                               lp,
                                               Element::class_name.full_name(),
                                               this->uid(),
                                               pin_at);
    if (added > 0 && !pin_warned_) {
      pin_warned_ = true;
      SPDLOG_WARN(
          "{} '{}': {} '{}' inactive in stage {}: generator '{}' has no "
          "fuel there and is pinned to 0 (no generation, no commitment)",
          Element::class_name.full_name(),
          data.name,
          link_on ? "node" : "link",
          link_on ? node.object().name : data.name,
          stage.uid(),
          gdata.name);
    }
    return true;
  }

  const auto& brows = node.balance_rows_at(scenario, stage);
  const auto& gen_cols = gen.lookup_generation_cols(scenario, stage);
  const auto link_hr = data.heat_rate;
  const auto* noload_cmt = link_noload_commitment(sc, gen, link_hr);
  if (!link_has_fuel_curve(gen, link_hr, noload_cmt)) {
    fail_lp(*this, scenario, stage, link_no_fuel_curve_failure(gen));
  }

  // Emission factors of the link's fuel (if any) for its draw legs.
  const Array<FuelEmissionFactor>* factors = nullptr;
  if (const auto& f = data.fuel) {
    factors = &sc.element<FuelLP>(FuelLPSId {*f}).fuel().emission_factors;
  }

  BIndexHolder<std::vector<std::pair<ColIndex, double>>> legs_of;
  BIndexHolder<std::vector<FuelDrawLeg>> elegs_of;
  BIndexHolder<double> active_of;
  const auto fuel_on = scheduled
      ? fuel_in_use_mask(sc, gdata, stage, Link::carrier)
      : std::vector<bool> {};
  std::size_t bpos = 0;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    std::vector<std::pair<ColIndex, double>> legs;
    // Multi-fuel unit: draw only where the declared fuel is ours.
    if (scheduled) {
      const bool on = fuel_on[bpos];
      active_of[buid] = on ? 1.0 : 0.0;
      fuel_active_param_[{stage.uid(), buid}] = on ? 1.0 : 0.0;
      ++bpos;
      if (!on) {
        legs_of[buid] = {};
        elegs_of[buid] = {};
        continue;
      }
    }
    legs = link_fuel_burn_legs(
        gen, gen_cols, link_hr, noload_cmt, scenario, stage, buid);
    auto& brow = lp.row_at(brows.at(buid));
    std::vector<FuelDrawLeg> elegs;
    elegs.reserve(legs.size());
    for (const auto& [col, coef] : legs) {
      if (coef != 0.0) {
        brow[col] -= coef;
      }
      elegs.push_back({.col = col, .coef = coef, .factors = factors});
    }
    // Expected deployment of the unit's SRMC-priced up reserve: its fuel
    // comes from this node too (the SRMC holds none, #1214).
    for (const auto& [rcol, coef] : reserve_activation_burn_legs(
             sc,
             gen,
             scenario,
             stage,
             buid,
             link_srmc_heat_rate(gen, link_hr, stage.uid(), buid)))
    {
      brow[rcol] -= coef;
    }
    legs_of[buid] = std::move(legs);
    elegs_of[buid] = std::move(elegs);
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  fuel_legs_[st_key] = std::move(legs_of);
  emission_legs_[st_key] = std::move(elegs_of);
  if (scheduled) {
    fuel_active_[st_key] = std::move(active_of);
  }
  sc.add_ampl_variable(
      ampl_name, this->uid(), FuelName, scenario, stage, fuel_legs_.at(st_key));
  return true;
}

template<typename Link, typename NodeLP, auto NodeRef>
bool CarrierGeneratorLinkLP<Link, NodeLP, NodeRef>::add_to_output(
    OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  if (!out.emit_solution(cname)) {
    return true;
  }
  // Fuel drawn per block [fuel unit/h] = Σ coef · primal.
  STBIndexHolder<double> fuel;
  for (const auto& [st_key, blocks] : fuel_legs_) {
    BIndexHolder<double> vals;
    map_reserve(vals, blocks.size());
    for (const auto& [buid, legs] : blocks) {
      double v = 0.0;
      for (const auto& [col, coef] : legs) {
        v += coef * out.primal(col);
      }
      vals[buid] = v;
    }
    fuel[st_key] = std::move(vals);
  }
  out.add_col_sol_values(cname, FuelName, this->id(), fuel);
  if (!fuel_active_.empty()) {
    out.add_col_sol_values(cname, FuelActiveName, this->id(), fuel_active_);
  }
  return true;
}

template class CarrierGeneratorLinkLP<DieselGeneratorLink,
                                      DieselNodeLP,
                                      &DieselGeneratorLink::diesel_node>;
template class CarrierGeneratorLinkLP<FuelOilGeneratorLink,
                                      FuelOilNodeLP,
                                      &FuelOilGeneratorLink::fuel_oil_node>;
template class CarrierGeneratorLinkLP<FirewoodGeneratorLink,
                                      FirewoodNodeLP,
                                      &FirewoodGeneratorLink::firewood_node>;

}  // namespace gtopt
