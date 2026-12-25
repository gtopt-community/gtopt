/**
 * @file      battery_lp.cpp
 * @brief     Implementation of BatteryLP class for battery LP formulation
 * @date      Wed Apr  2 02:19:45 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the BatteryLP class, which handles the representation
 * of battery energy storage systems in linear programming problems. It includes
 * methods to create variables for energy flows, state of charge tracking, and
 * capacity constraints.
 */

#include <algorithm>
#include <format>
#include <string>
#include <tuple>
#include <variant>

#include <gtopt/battery_lp.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/storage_state_defaults.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

BatteryLP::BatteryLP(const Battery& pbattery, const InputContext& ic)
    : StorageBase(pbattery, ic, Element::class_name)
    , m_single_flow_(
          ic.system_context().options().battery_flow_mode(pbattery.flow_mode)
          == BatteryFlowMode::single)
    , m_lossless_(ic.system_context().options().lossless())
    , input_efficiency(ic,
                       Element::class_name,
                       id(),
                       m_lossless_ ? OptTBRealFieldSched {}
                                   : std::move(object().input_efficiency))
    , output_efficiency(ic,
                        Element::class_name,
                        id(),
                        m_lossless_ ? OptTBRealFieldSched {}
                                    : std::move(object().output_efficiency))
    , pmax_charge(
          (m_single_flow_
           || ic.system_context().options().auto_relax_unchargeable_close())
              ? OptTBRealSched {ic,
                                Element::class_name,
                                id(),
                                object().pmax_charge}
              : OptTBRealSched {})
    , pmax_discharge(m_single_flow_ ? OptTBRealSched {ic,
                                                      Element::class_name,
                                                      id(),
                                                      object().pmax_discharge}
                                    : OptTBRealSched {})
    , offtake(ic, Element::class_name, id(), std::move(object().offtake))
{
}

std::vector<std::uint8_t> BatteryLP::no_charge_blocks(SystemContext& sc,
                                                      const StageLP& stage)
{
  const auto& blocks = stage.blocks();
  std::vector<std::uint8_t> out(blocks.size(), 0);
  if (!m_charge_sources_) {
    m_charge_sources_ = find_charge_sources(sc.system().system(), battery());
  }
  // Charge capability per block: min(pmax_charge, pmax of every
  // co-located source covering the block); unset = unlimited.
  std::vector<double> cap(blocks.size(), LinearProblem::DblMax);
  if (pmax_charge.has_value()) {
    for (std::size_t k = 0; k < blocks.size(); ++k) {
      cap[k] = pmax_charge.optval(stage.uid(), blocks[k].uid())
                   .value_or(LinearProblem::DblMax);
    }
  }
  for (const auto& src : *m_charge_sources_) {
    const auto& gens = sc.elements<GeneratorLP>();
    const auto it = std::ranges::find_if(
        gens, [&](const auto& g) { return g.object().name == src.generator; });
    if (it == gens.end()) {
      continue;
    }
    const bool active = it->is_active(stage);
    for (std::size_t k = 0; k < blocks.size(); ++k) {
      const auto buid = blocks[k].uid();
      if (!src.covers(buid)) {
        continue;
      }
      const double src_cap = active
          ? it->param_pmax(stage.uid(), buid).value_or(LinearProblem::DblMax)
          : 0.0;
      cap[k] = std::min(cap[k], src_cap);
    }
  }
  for (std::size_t k = 0; k < blocks.size(); ++k) {
    out[k] = cap[k] <= 0.0 ? 1 : 0;
  }
  return out;
}

/**
 * @brief Adds battery variables and constraints to the linear problem
 * @param sc System context containing current state
 * @param scenario Scenario being built
 * @param stage Stage being built
 * @param lp Linear problem to add variables and constraints to
 * @return True on success (including an inactive stage, which adds no
 *         flow columns); false when the capacity or storage layer fails
 *         (the storage failure is also logged as critical)
 *
 * This method creates:
 * 1. Two non-negative flow columns per block: `finp` (charge, energy
 *    drawn into the battery) and `fout` (discharge, energy delivered);
 *    the bus coupling is done by the converter, not here
 * 2. State of charge tracking constraints between time blocks
 *    (StorageBase)
 * 3. Capacity constraints linking battery operation to installed capacity
 */

bool BatteryLP::add_to_lp(SystemContext& sc,
                          const ScenarioLP& scenario,
                          const StageLP& stage,
                          LinearProblem& lp)
{
  static constexpr const auto& cname = Element::class_name;
  static constexpr auto ampl_name = Element::class_name.snake_case();
  static constexpr double flow_conversion_rate = 1.0;

  // Add capacity-related variables and constraints
  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) [[unlikely]]
  {
    return false;
  }

  // F9: register filter metadata for sum(...) predicates.  Battery `bus`
  // is optional (standalone batteries are decomposed by
  // `System::expand_batteries()`), so we only register `type`.
  // Registered BEFORE the activity check, like Bus / Generator / Demand /
  // Line: metadata is a static attribute of the element, so a filtered
  // `sum(battery(all : type=...).charge)` must see an inactive battery
  // and count its term as an inactive drop, exactly as the unfiltered
  // `sum(battery(all).charge)` does — not silently filter it out.
  sc.register_ampl_type_metadata(ampl_name, uid(), battery().type);

  // Out of service: no flow columns (StorageBase builds no energy balance
  // for an inactive stage, so free charge / discharge columns would be
  // unbounded energy for anything coupled to them).
  if (!is_active(stage)) {
    return true;
  }

  // Get capacity information
  auto&& [opt_capacity, capacity_col] = capacity_and_col(stage, lp);
  const double stage_capacity = opt_capacity.value_or(LinearProblem::DblMax);

  // Per-(stage, block) efficiency lookups since PR-E.  Battery's
  // ``input_efficiency`` / ``output_efficiency`` are OptTBRealSched.
  // StorageBase::add_to_lp expects callables (BlockUid → double),
  // sampled inside its per-block SoC-balance loop.
  const auto input_efficiency_at = [&](BlockUid b)
  { return input_efficiency.optval(stage.uid(), b).value_or(1.0); };
  const auto output_efficiency_at = [&](BlockUid b)
  { return output_efficiency.optval(stage.uid(), b).value_or(1.0); };

  // Get blocks for this stage
  const auto& blocks = stage.blocks();

  // Resolve energy_scale from VariableScaleMap: an explicit entry, else the
  // automatic one of `PlanningLP::auto_scale_storage`, else 1.0.
  // add_col auto-resolves scale from metadata when class_name is set.
  const auto es = sc.options().variable_scale_map().lookup(
      Element::class_name.full_name(), StorageBase::EnergyName, uid());

  if (m_single_flow_) {
    return add_single_flow_to_lp(
        sc, scenario, stage, lp, stage_capacity, capacity_col, es);
  }

  // Create finp/fout variables for each time block.
  // Flow scale is resolved by add_col from VariableScaleMap metadata.
  BIndexHolder<ColIndex> finps;
  BIndexHolder<ColIndex> fouts;
  map_reserve(finps, blocks.size());
  map_reserve(fouts, blocks.size());

  // Throughput cost ε_b on BOTH flows: a charge + discharge cycle
  // of x MWh costs ε_b·(1+η_rt)·x, so it stops paying while the bus
  // price stays above −ε_b·(1+η_rt)/(1−η_rt).  Per-battery `cost_eps`
  // beats `model_options.battery_cost_eps` (default 0, off); 0 disables it.
  const double cost_eps =
      battery().cost_eps.value_or(sc.options().battery_cost_eps());

  for (auto&& block : blocks) {
    const auto buid = block.uid();
    const double flow_cost = cost_eps > 0.0
        ? CostHelper::block_ecost(scenario, stage, block, cost_eps)
        : 0.0;
    finps[buid] = lp.add_col(SparseCol {
        .cost = flow_cost,
        .class_name = Element::class_name.full_name(),
        .variable_name = FinpName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    });
    fouts[buid] = lp.add_col(SparseCol {
        .cost = flow_cost,
        .class_name = Element::class_name.full_name(),
        .variable_name = FoutName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    });
  }
  // The flow scale is a property of (class, variable, uid) — add_col
  // resolves it from the VariableScaleMap, never per block — so the
  // first finp column gives the scale of all of them.
  const double fs =
      finps.empty() ? 1.0 : lp.get_col_scale(finps.begin()->second);
  // Per-stage form of the storage close: explicit
  // `Battery.cycle_close`, else the `auto_relax_unchargeable_close` rule.
  const auto stage_pos = to_size(stage.stage_index());
  const auto explicit_close = cycle_close_at(battery().cycle_close, stage_pos);
  // `auto_relax_unchargeable_close`: the per-block charge capability
  // (pmax_charge and co-located sources) decides in StorageLP.
  const bool relax_on = sc.options().auto_relax_unchargeable_close();
  const auto no_charge = (relax_on && !explicit_close)
      ? no_charge_blocks(sc, stage)
      : std::vector<std::uint8_t> {};
  StorageOptions opts {
      .use_state_variable = battery().use_state_variable.value_or(
          storage_state_defaults::battery.use_state_variable),
      .daily_cycle = battery().daily_cycle.value_or(
          storage_state_defaults::battery.daily_cycle),
      .cycle_close = explicit_close,
      .prev_close_none = stage_pos > 0
          && cycle_close_at(battery().cycle_close, stage_pos - 1)
              == CycleClose::none,
      .relax_unchargeable_close = !explicit_close && relax_on,
      .no_charge_blocks = no_charge,
      .max_cycles_day = battery().max_cycles_day.value_or(0.0),
      .cycle_window_hours = battery().cycle_window.value_or(0.0),
      .class_name = Element::class_name.full_name(),
      .variable_uid = uid(),
      .energy_scale = es,
      .flow_scale = fs,
      .energy_equivalent_factor =
          battery().energy_equivalent_factor.value_or(1.0),
      // Absent `annual_standing_loss` → planning-wide battery default
      // (2 %/month unless `model_options.battery_annual_standing_loss`
      // overrides it).
      .default_annual_standing_loss =
          sc.options().battery_annual_standing_loss(),
      .integration = sc.options().storage_integration(
          battery().storage_integration, /*reservoir=*/false),
      .energy_envelope = sc.options().battery_energy_envelope(),
      .lossless = m_lossless_,
  };
  // Exogenous offtake (EV driving): an energy outflow on the balance row.
  if (offtake.has_value()) {
    opts.exogenous_outflow = [this, suid = stage.uid()](BlockUid b)
    { return offtake.optval(suid, b).value_or(0.0); };
  }
  if (!StorageBase::add_to_lp(cname,
                              ampl_name,
                              sc,
                              scenario,
                              stage,
                              lp,
                              flow_conversion_rate,
                              finps,
                              input_efficiency_at,
                              fouts,
                              output_efficiency_at,
                              stage_capacity,
                              capacity_col,
                              {},
                              {},
                              opts))
  {
    SPDLOG_CRITICAL("Failed to add storage constraints for battery {}", uid());

    return false;
  }

  // Store finp variable indices for later use
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // Simultaneity check: two doubles per block, read back
  // once in add_to_output.
  if (sc.options().battery_simultaneity_check()) {
    m_sim_tol_ = sc.options().battery_simultaneity_tol();
    auto& durs = m_sim_duration_[st_key];
    auto& coefs = m_sim_loss_coef_[st_key];
    map_reserve(durs, blocks.size());
    map_reserve(coefs, blocks.size());
    for (const auto& block : blocks) {
      const auto buid = block.uid();
      durs[buid] = block.duration();
      coefs[buid] = simultaneous_loss_coef(input_efficiency_at(buid),
                                           output_efficiency_at(buid));
    }
  }
  if (const auto& src = battery().charge_source; src.has_value()) {
    add_charge_source_rows(sc, scenario, stage, lp, *src, finps);
  }
  finp_cols[st_key] = std::move(finps);
  fout_cols[st_key] = std::move(fouts);

  // Register battery-specific PAMPL columns.  Storage-generic variables
  // (energy/drain/eini/efin/soft_emin) are registered centrally by
  // StorageBase::add_to_lp; `capainst` by CapacityBase::add_to_lp.
  sc.add_ampl_variable(
      ampl_name, uid(), ChargeName, scenario, stage, finp_cols.at(st_key));
  sc.add_ampl_variable(
      ampl_name, uid(), DischargeName, scenario, stage, fout_cols.at(st_key));

  return true;
}

void BatteryLP::add_charge_source_rows(const SystemContext& sc,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage,
                                       LinearProblem& lp,
                                       const SingleId& src_id,
                                       const BIndexHolder<ColIndex>& finps)
{
  // The co-located plant keeps its own bus; only the charged power is
  // capped by its output in the same block.  GeneratorLP precedes
  // BatteryLP in SystemLP::collections_t, so its columns exist.
  const auto& gens = sc.elements<GeneratorLP>();
  const auto it =
      std::ranges::find_if(gens,
                           [&](const auto& g)
                           {
                             if (const auto* u = std::get_if<Uid>(&src_id)) {
                               return g.uid() == *u;
                             }
                             return g.object().name == std::get<Name>(src_id);
                           });
  if (it == gens.end()) {
    // validate_planning reports the dangling reference as an error.
    return;
  }
  // An inactive (or not built) source closes the charge: charge ≤ 0.
  static const BIndexHolder<ColIndex> no_cols {};
  const auto& gcols = it->is_active(stage)
      ? it->lookup_generation_cols(scenario, stage)
      : no_cols;

  BIndexHolder<RowIndex> rows;
  map_reserve(rows, finps.size());
  for (const auto& [buid, finp] : finps) {
    SparseRow row {
        .class_name = Element::class_name.full_name(),
        .constraint_name = ChargeSourceName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), buid),
    };
    row.less_equal(0.0);
    row[finp] = 1.0;
    if (const auto g = gcols.find(buid); g != gcols.end()) {
      row[g->second] = -1.0;
    }
    rows[buid] = lp.add_row(std::move(row));
  }
  if (!rows.empty()) {
    m_charge_source_rows_[{scenario.uid(), stage.uid()}] = std::move(rows);
  }
}

bool BatteryLP::add_single_flow_to_lp(SystemContext& sc,
                                      const ScenarioLP& scenario,
                                      const StageLP& stage,
                                      LinearProblem& lp,
                                      double stage_capacity,
                                      std::optional<ColIndex> capacity_col,
                                      double energy_scale)
{
  static constexpr const auto& cname = Element::class_name;
  static constexpr auto ampl_name = Element::class_name.snake_case();
  static constexpr double flow_conversion_rate = 1.0;

  const auto input_efficiency_at = [&](BlockUid b)
  { return input_efficiency.optval(stage.uid(), b).value_or(1.0); };
  const auto output_efficiency_at = [&](BlockUid b)
  { return output_efficiency.optval(stage.uid(), b).value_or(1.0); };

  // The single-flow SoC rows are exact only on the plain block
  // recursion: banded integration mixes neighbouring blocks' φ(p_j),
  // which two rows cannot represent (validate_planning rejects it).
  const auto integration = sc.options().storage_integration(
      battery().storage_integration, /*reservoir=*/false);
  if (integration.banded()) {
    SPDLOG_ERROR(
        "Battery '{}': flow_mode = single needs storage_integration = block",
        battery().name);
    return false;
  }
  const auto& bus_sid = battery().bus;
  if (!bus_sid.has_value()) {
    SPDLOG_ERROR("Battery '{}': flow_mode = single needs `bus`",
                 battery().name);
    return false;
  }

  const auto& bus = sc.element<BusLP>(BusLPSId {bus_sid.value()});
  const bool bus_active = bus.is_active(stage);
  const auto& blocks = stage.blocks();
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // One signed column per block, p ∈ [−Pc, Pd] (+ = discharge), straight
  // into the bus balance.
  BIndexHolder<ColIndex> pcols;
  map_reserve(pcols, blocks.size());
  auto& bus_rows = m_bus_rows_[st_key];
  auto& bus_icost = m_bus_icost_[st_key];
  const double scale_obj = sc.options().scale_objective();
  const auto* balance_rows =
      bus_active ? &bus.balance_rows_at(scenario, stage) : nullptr;
  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const double pd = bus_active ? pmax_discharge.optval(stage.uid(), buid)
                                       .value_or(LinearProblem::DblMax)
                                 : 0.0;
    const double pc = bus_active
        ? pmax_charge.optval(stage.uid(), buid).value_or(LinearProblem::DblMax)
        : 0.0;
    const auto pcol = lp.add_col(SparseCol {
        .lowb = -std::max(pc, 0.0),
        .uppb = std::max(pd, 0.0),
        .class_name = Element::class_name.full_name(),
        .variable_name = FlowName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), buid),
    });
    pcols[buid] = pcol;
    if (balance_rows != nullptr) {
      const auto brow = balance_rows->at(buid);
      lp.row_at(brow)[pcol] = 1.0;
      bus_rows[buid] = brow;
      const double cf = CostHelper::block_ecost(scenario, stage, block, 1.0);
      bus_icost[buid] = cf > 0.0 ? scale_obj / cf : 0.0;
    }
  }
  const double fs =
      pcols.empty() ? 1.0 : lp.get_col_scale(pcols.begin()->second);

  // Throughput cost ε_b (battery_flow_mode.hpp): one column
  // u ≥ max(p, −p) = |p| per block, priced ε_b·(block energy factor),
  // built ONLY when ε_b > 0 — with ε_b = 0 (default) the LP is the
  // plain single-flow model, column for column and row for row.
  // Charging x MW only to spill it then earns (−π − ε_b)·Δ·x: it stops
  // paying while the bus price π ≥ −ε_b, independent of η_c, η_d.
  const double cost_eps =
      battery().cost_eps.value_or(sc.options().battery_cost_eps());
  if (cost_eps > 0.0) {
    auto& tcols = throughput_cols[st_key];
    map_reserve(tcols, blocks.size());
    for (const auto& block : blocks) {
      const auto buid = block.uid();
      const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
      const auto tcol = lp.add_col(SparseCol {
          .cost = CostHelper::block_ecost(scenario, stage, block, cost_eps),
          .class_name = Element::class_name.full_name(),
          .variable_name = ThroughputName,
          .variable_uid = uid(),
          .context = ctx,
      });
      tcols[buid] = tcol;
      const auto pcol = pcols.at(buid);
      // u − p ≥ 0 and u + p ≥ 0.
      auto pos_row =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = ThroughputPosName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .greater_equal(0.0);
      pos_row[tcol] = 1.0;
      pos_row[pcol] = -1.0;
      [[maybe_unused]] const auto prow = lp.add_row(std::move(pos_row));
      auto neg_row =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = ThroughputNegName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .greater_equal(0.0);
      neg_row[tcol] = 1.0;
      neg_row[pcol] = 1.0;
      [[maybe_unused]] const auto nrow = lp.add_row(std::move(neg_row));
    }
  }

  const auto stage_pos = to_size(stage.stage_index());
  const auto explicit_close = cycle_close_at(battery().cycle_close, stage_pos);
  const bool relax_on = sc.options().auto_relax_unchargeable_close();
  const auto no_charge = (relax_on && !explicit_close)
      ? no_charge_blocks(sc, stage)
      : std::vector<std::uint8_t> {};
  StorageOptions opts {
      .use_state_variable = battery().use_state_variable.value_or(
          storage_state_defaults::battery.use_state_variable),
      .daily_cycle = battery().daily_cycle.value_or(
          storage_state_defaults::battery.daily_cycle),
      .cycle_close = explicit_close,
      .prev_close_none = stage_pos > 0
          && cycle_close_at(battery().cycle_close, stage_pos - 1)
              == CycleClose::none,
      .relax_unchargeable_close = !explicit_close && relax_on,
      .no_charge_blocks = no_charge,
      // max_cycles_day counts discharge throughput: not representable
      // with one signed column (validate_planning rejects it).
      .max_cycles_day = 0.0,
      .class_name = Element::class_name.full_name(),
      .variable_uid = uid(),
      .energy_scale = energy_scale,
      .flow_scale = fs,
      .energy_equivalent_factor =
          battery().energy_equivalent_factor.value_or(1.0),
      .default_annual_standing_loss =
          sc.options().battery_annual_standing_loss(),
      .integration = integration,
      // No simultaneity to cut: the envelope facets are moot.
      .energy_envelope = false,
      .single_flow = true,
      .lossless = m_lossless_,
  };
  if (offtake.has_value()) {
    opts.exogenous_outflow = [this, suid = stage.uid()](BlockUid b)
    { return offtake.optval(suid, b).value_or(0.0); };
  }
  if (!StorageBase::add_to_lp(cname,
                              ampl_name,
                              sc,
                              scenario,
                              stage,
                              lp,
                              flow_conversion_rate,
                              BIndexHolder<ColIndex> {},
                              input_efficiency_at,
                              pcols,
                              output_efficiency_at,
                              stage_capacity,
                              capacity_col,
                              {},
                              {},
                              opts))
  {
    SPDLOG_CRITICAL("Failed to add storage constraints for battery {}", uid());
    return false;
  }

  m_spill_check_ = sc.options().battery_spill_check();
  m_spill_tol_ = sc.options().battery_spill_tol();
  flow_cols[st_key] = std::move(pcols);
  sc.add_ampl_variable(
      ampl_name, uid(), FlowName, scenario, stage, flow_cols.at(st_key));
  if (const auto it = throughput_cols.find(st_key); it != throughput_cols.end())
  {
    sc.add_ampl_variable(
        ampl_name, uid(), ThroughputName, scenario, stage, it->second);
  }
  return true;
}

void BatteryLP::add_single_flow_output(OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;

  // Output schema of `split`: charge = max(−p, 0), discharge = max(p, 0).
  STBIndexHolder<double> charge;
  STBIndexHolder<double> discharge;
  map_reserve_all(flow_cols.size(), charge, discharge);
  for (const auto& [st_key, cols] : flow_cols) {
    auto& c = charge[st_key];
    auto& d = discharge[st_key];
    map_reserve(c, cols.size());
    map_reserve(d, cols.size());
    for (const auto& [buid, col] : cols) {
      const double p = out.primal(col);
      c[buid] = std::max(-p, 0.0);
      d[buid] = std::max(p, 0.0);
    }
  }
  out.add_col_sol_values(cname.full_name(), FinpName, id(), charge);
  out.add_col_sol_values(cname.full_name(), FoutName, id(), discharge);
  out.add_col_sol(cname, FlowName, id(), flow_cols);
  out.add_col_cost(cname, FlowName, id(), flow_cols);
  if (!throughput_cols.empty()) {
    out.add_col_sol(cname, ThroughputName, id(), throughput_cols);
    out.add_col_cost(cname, ThroughputName, id(), throughput_cols);
  }

  if (m_spill_check_ == BatterySpillCheck::off) {
    return;
  }
  const bool duals = out.has_row_duals();
  const auto lmp =
      [&](ScenarioUid s, StageUid t, BlockUid b) -> std::optional<double>
  {
    if (!duals) {
      return std::nullopt;
    }
    const auto rit = m_bus_rows_.find(std::tuple {s, t});
    const auto fit = m_bus_icost_.find(std::tuple {s, t});
    if (rit == m_bus_rows_.end() || fit == m_bus_icost_.end()) {
      return std::nullopt;
    }
    const auto r = rit->second.find(b);
    const auto f = fit->second.find(b);
    if (r == rit->second.end() || f == fit->second.end()) {
      return std::nullopt;
    }
    return out.dual(r->second) * f->second;
  };
  STBIndexHolder<double> spill;
  const auto rep = spill_report(
      [&](ColIndex c) { return out.primal(c); }, lmp, m_spill_tol_, &spill);
  if (rep.empty() && rep.zero_price_blocks == 0) {
    return;
  }
  out.add_col_sol_values(cname.full_name(), SpillName, id(), spill);
  if (rep.zero_price_blocks > 0) {
    // Degenerate: at a zero bus price the surplus is free, so charging
    // less (split) or charging and spilling (single) cost the same.
    SPDLOG_INFO(
        "Battery '{}' (uid {}): {:.6g} MWh spilled in {} block(s) at zero "
        "bus price (degenerate optimum, no cost impact); see "
        "Battery/spill_sol",
        battery().name,
        uid(),
        rep.zero_price_mwh,
        rep.zero_price_blocks);
  }
  if (rep.empty()) {
    return;
  }
  std::string worst;
  for (const auto& w : rep.worst) {
    worst += std::format(
        " [scenario {} stage {} block {}: flow {:.4g} MW, spill {:.4g} MWh, "
        "LMP {}]",
        w.scenario,
        w.stage,
        w.block,
        w.flow,
        w.spill,
        w.lmp ? std::format("{:.4g} $/MWh", w.lmp.value()) : "n/a");
  }
  const auto msg = std::format(
      "Battery '{}' (uid {}): single-flow relaxation spills energy in {} "
      "block(s) (> {:g} x capacity): {:.6g} MWh thrown away; worst:{}.  "
      "Exact only while spilling never pays (non-negative prices); see "
      "Battery/spill_sol; remedy: flow_mode = split",
      battery().name,
      uid(),
      rep.blocks,
      m_spill_tol_,
      rep.spill_mwh,
      worst);
  if (m_spill_check_ == BatterySpillCheck::error) {
    // Fail the run AFTER the cell's output (incl. Battery/spill_sol, which
    // explains the failure) is written: `SystemLP::write_out` raises it.
    SPDLOG_ERROR("{}", msg);
    out.add_deferred_error(msg
                           + " (model_options.battery_spill_check = error)");
    return;
  }
  SPDLOG_WARN("{}", msg);
}

/**
 * @brief Adds battery output results to the output context
 * @param out Output context to add results to
 * @return True if successful, false otherwise
 *
 * Processes planning results for:
 * - Finp variables (charge/discharge decisions)
 * - Storage levels
 * - Capacity-related outputs
 */
bool BatteryLP::add_to_output(OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;

  if (m_single_flow_) {
    add_single_flow_output(out);
    return StorageBase::add_to_output(out, cname)
        && CapacityBase::add_to_output(out);
  }

  // Charge and discharge solutions; a signed flow of the lossless mode
  // (ConverterLP folds the charge into `fout`) is split by its sign.
  if (m_lossless_) {
    const auto [charge, discharge] = split_signed_flow(
        [&](ColIndex c) { return out.primal(c); }, finp_cols, fout_cols);
    out.add_col_sol_values(cname.full_name(), FinpName, id(), charge);
    out.add_col_sol_values(cname.full_name(), FoutName, id(), discharge);
  } else {
    out.add_col_sol(cname, FinpName, id(), finp_cols);
    out.add_col_sol(cname, FoutName, id(), fout_cols);
  }
  out.add_col_cost(cname, FinpName, id(), finp_cols);
  out.add_col_cost(cname, FoutName, id(), fout_cols);

  // Simultaneity check (report-only).
  if (!m_sim_duration_.empty()) {
    STBIndexHolder<double> overlap;
    STBIndexHolder<double> loss;
    const auto rep = simultaneity_report(
        [&](ColIndex c) { return out.primal(c); }, m_sim_tol_, &overlap, &loss);
    if (!rep.empty()) {
      std::string worst;
      for (const auto& w : rep.worst) {
        worst += std::format(
            " [scenario {} stage {} block {}: charge {:.4g} MW, discharge "
            "{:.4g} MW, {:.4g} MWh]",
            w.scenario,
            w.stage,
            w.block,
            w.charge,
            w.discharge,
            w.loss);
      }
      SPDLOG_WARN(
          "Battery '{}' (uid {}): charges and discharges simultaneously in {} "
          "block(s) (> {:g} MW): {:.6g} MWh cycled, {:.6g} MWh burned by "
          "round-trip losses; worst:{}.  LP relaxation artefact (negative "
          "prices); see Battery/simultaneous_loss_sol; remedies: "
          "model_options.battery_energy_envelope, Battery.commitment",
          battery().name,
          uid(),
          rep.blocks,
          m_sim_tol_,
          rep.overlap_mwh,
          rep.loss_mwh,
          worst);
      out.add_col_sol_values(
          cname.full_name(), SimultaneousName, id(), overlap);
      out.add_col_sol_values(
          cname.full_name(), SimultaneousLossName, id(), loss);
    }
  }

  // Process storage and capacity outputs
  return StorageBase::add_to_output(out, cname)
      && CapacityBase::add_to_output(out);
}

}  // namespace gtopt
