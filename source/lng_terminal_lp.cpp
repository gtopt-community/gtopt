/**
 * @file      lng_terminal_lp.cpp
 * @brief     Implementation of LngTerminalLP class
 * @date      Sun Apr 13 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the LngTerminalLP class which provides the linear
 * programming representation of LNG storage terminals, including their
 * volume balance constraints and generator fuel consumption coupling.
 */

#include <algorithm>
#include <cmath>
#include <exception>

#include <gtopt/bus_lp.hpp>
#include <gtopt/carrier_generator_link_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/gas_node_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/integer_variable.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/storage_state_defaults.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

static_assert(LngTerminal::flare_ch4_gwp == ch4_gwp100_fossil,
              "the flare CO2-eq output and the emissions objective must use "
              "the same GWP100 of fossil CH4");

LngTerminalLP::LngTerminalLP(const LngTerminal& pterminal,
                             const InputContext& ic)
    : StorageBase(pterminal, ic, Element::class_name)
    , delivery(ic, Element::class_name, id(), std::move(terminal().delivery))
    , delivery_cost(
          ic, Element::class_name, id(), std::move(terminal().delivery_cost))
    , diversion_cost(
          ic, Element::class_name, id(), std::move(terminal().diversion_cost))
    , diversion_value(
          ic, Element::class_name, id(), std::move(terminal().diversion_value))
    , spot_cargo_max(
          ic, Element::class_name, id(), std::move(terminal().spot_cargo_max))
    , spot_cost(ic, Element::class_name, id(), std::move(terminal().spot_cost))
    , m_reroute_(pterminal.reroute_enabled())
{
}

auto LngTerminalLP::spot_year_of(const StageLP& stage) noexcept -> int
{
  const double mid = stage.timeinit() + (0.5 * stage.duration());
  return static_cast<int>(std::floor(mid / hours_per_year));
}

/**
 * @brief Send-out of the terminal into its gas network (`gas_node`)
 *
 * One column per block, no cost (the gas is priced on the ship delivery
 * and valued by the tank balance dual):
 *
 *   regas[b] ≥ 0                                          [m³_LNG/h]
 *   GasNode balance[b]:  + (1 − α) · ρ_g · regas[b]        [km³/h]
 *   tank balance[b]:     + fcr · Δ_b · regas[b]   (outflow, StorageLP fout)
 *
 * ``ρ_g = regas_factor`` [km³/m³], α = `regas_fuel_share` (the
 * vaporizer's own fuel gas, burnt and reported).  The column is the vaporizer
 * output; its capacity is the per-block send-out (regasification) row
 * on the total liquid vaporized ``Σ_g hr_g·P_g + regas`` (see
 * `add_sendout_rows`), whose dual is the regas capacity rent.  An
 * inactive node builds nothing: the terminal then feeds only its
 * generators.
 */
BIndexHolder<ColIndex> LngTerminalLP::add_regas_cols(SystemContext& sc,
                                                     const ScenarioLP& scenario,
                                                     const StageLP& stage,
                                                     LinearProblem& lp)
{
  BIndexHolder<ColIndex> cols;
  if (!has_gas_node()) {
    return cols;
  }
  const auto& node = sc.element<GasNodeLP>(
      GasNodeLPSId {terminal().gas_node.value_or(SingleId {unknown_uid})});
  if (!node.is_active(stage)) {
    return cols;
  }
  const auto& brows = node.balance_rows_at(scenario, stage);
  // Gas delivered per m³ of LNG vaporized, net of the vaporizer's own
  // fuel gas α (`regas_fuel_share`).
  const double rf = (1.0 - regas_fuel_share()) * regas_factor();
  const auto& blocks = stage.blocks();
  map_reserve(cols, blocks.size());
  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const auto col = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = LinearProblem::DblMax,
        .class_name = Element::class_name.full_name(),
        .variable_name = RegasName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), buid),
    });
    lp.row_at(brows.at(buid))[col] = rf;
    cols[buid] = col;
  }
  return cols;
}

/**
 * @brief Gas-side flare of the terminal (``surplus_mode = "flare"``)
 *
 * One column per block on the terminal's GasNode balance:
 *
 *   flare[b] ∈ [0, flare_capacity]                         [km³ gas/h]
 *   GasNode balance[b]:  − flare[b]                        [km³/h]
 *   cost  flare_cost · Δ_b (prob · discount)               [$/km³]
 *
 * The flare burns vapour: LNG reaches it only through the vaporizers
 * (`regas`, inside the send-out capacity row), so flaring needs
 * regasification and competes with the send-out.  Its CO₂ / CH₄ are
 * only reported (add_to_output).  Without a flare or with an inactive
 * node nothing is built.
 */
BIndexHolder<ColIndex> LngTerminalLP::add_flare_cols(const ScenarioLP& scenario,
                                                     const StageLP& stage,
                                                     LinearProblem& lp,
                                                     const SystemContext& sc)
{
  BIndexHolder<ColIndex> cols;
  if (!has_flare()) {
    return cols;
  }
  const auto& node = sc.element<GasNodeLP>(
      GasNodeLPSId {terminal().gas_node.value_or(SingleId {unknown_uid})});
  if (!node.is_active(stage)) {
    return cols;
  }
  const auto& brows = node.balance_rows_at(scenario, stage);
  const double cap = flare_capacity();
  // O&M [$/km³] in the cost objective (emissions only reported); the
  // CO₂-eq of the flared gas in the emissions objective.
  const double cost =
      reported_emission_cost(sc.options(), flare_cost(), flare_emission());
  const auto& blocks = stage.blocks();
  map_reserve(cols, blocks.size());
  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const auto col = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = cap,
        .cost = CostHelper::block_ecost(scenario, stage, block, cost),
        .class_name = Element::class_name.full_name(),
        .variable_name = FlareName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), buid),
    });
    lp.row_at(brows.at(buid))[col] = -1.0;
    cols[buid] = col;
  }
  return cols;
}

/**
 * @brief Per-block send-out (regasification capacity) rows
 *
 *   sendout_min ≤ Σ_g heat_rate_g · P_g[b] + regas[b] ≤ sendout_max
 *                                                         [m³_LNG/h]
 *
 * Added only for the limits that are set (an unset bound is open), so a
 * terminal without `sendout_max` / `sendout_min` keeps the LP unchanged.
 * ``regas`` (the send-out into the gas node, which also feeds the
 * flare) is present with a `gas_node`.  A block with no draw column
 * would give an empty row, so it is skipped (a positive `sendout_min`
 * there cannot be met and is reported once).
 */
void LngTerminalLP::add_sendout_rows(
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& draw)
{
  const auto& smax = terminal().sendout_max;
  const auto smin = terminal().sendout_min.value_or(0.0);
  if (!enforce_sendout() || (!smax.has_value() && smin <= 0.0)) {
    return;
  }

  BIndexHolder<RowIndex> rows;
  map_reserve(rows, stage.blocks().size());
  bool warned = false;
  for (auto&& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto it = draw.find(buid);
    if (it == draw.end() || it->second.empty()) {
      if (smin > 0.0 && !warned) {
        SPDLOG_WARN(
            "LngTerminal '{}': sendout_min {} m3/h in stage {} but no "
            "linked generator can run in some blocks; row skipped",
            terminal().name,
            smin,
            stage.uid());
        warned = true;
      }
      continue;
    }
    SparseRow row {
        .class_name = Element::class_name.full_name(),
        .constraint_name = SendoutName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), buid),
    };
    for (const auto& [col, hr] : it->second) {
      row[col] += hr;
    }
    rows[buid] = lp.add_row(
        std::move(row).bound(smin, smax.value_or(LinearProblem::DblMax)));
  }
  if (!rows.empty()) {
    m_sendout_rows_[{scenario.uid(), stage.uid()}] = std::move(rows);
  }
}

/**
 * @brief Gas backing of the linked generators' up reserve
 *
 * With ``reserve_sustain_hours = T`` set, per block:
 *
 *   V_b − fcr·T·Σ_g hr_g·r_up_g ≥ emin_b              (T > 0)
 *   Σ_g hr_g·(P_g + r_up_g) ≤ sendout_max   (sendout_max set, enforced)
 *
 * ``V_b`` is the end-of-block level, which already nets the block's
 * deliveries and burn: an empty tank offers no up reserve, and the
 * regasification capacity caps generation plus up reserve.  Down reserve
 * needs the generation it reduces, ``r_dn ≤ P − Pmin`` (generic
 * provision row), so it is gas-limited through ``P``.
 */
void LngTerminalLP::add_reserve_rows(
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& draw,
    const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& reserve)
{
  const auto sustain_h =
      std::max(0.0, terminal().reserve_sustain_hours.value_or(0.0));
  const auto& smax = terminal().sendout_max;
  const bool headroom = enforce_sendout() && smax.has_value();
  const auto fcr = flow_conversion_rate();
  const auto cname = Element::class_name.full_name();
  auto&& energy_cols = energy_cols_at(scenario, stage);

  BIndexHolder<RowIndex> erows;
  BIndexHolder<RowIndex> srows;
  if (sustain_h > 0.0) {
    map_reserve(erows, reserve.size());
  }
  if (headroom) {
    map_reserve(srows, reserve.size());
  }
  for (auto&& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto rit = reserve.find(buid);
    if (rit == reserve.end() || rit->second.empty()) {
      continue;
    }
    const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
    if (const auto eit = energy_cols.find(buid);
        sustain_h > 0.0 && eit != energy_cols.end())
    {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = ReserveUpEnergyName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .greater_equal(lp.get_col_lowb(eit->second));
      row[eit->second] = 1.0;
      for (const auto& [col, hr] : rit->second) {
        row[col] -= fcr * sustain_h * hr;
      }
      erows[buid] = lp.add_row(std::move(row));
    }
    if (headroom) {
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = ReserveUpSendoutName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .less_equal(*smax);
      if (const auto dit = draw.find(buid); dit != draw.end()) {
        for (const auto& [col, hr] : dit->second) {
          row[col] += hr;
        }
      }
      for (const auto& [col, hr] : rit->second) {
        row[col] += hr;
      }
      srows[buid] = lp.add_row(std::move(row));
    }
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!erows.empty()) {
    m_reserve_energy_rows_[st_key] = std::move(erows);
  }
  if (!srows.empty()) {
    m_reserve_sendout_rows_[st_key] = std::move(srows);
  }
}

/**
 * @brief Hard room bound of the cargo landing at the start of the stage
 *
 * ``delivery_mode = "arrival"`` with ``room_bound`` (default on):
 *
 *   V_start + fcr·cargo + fcr·V^sp·n ≤ emax_b1                      [m³]
 *
 * ``V_start`` is the tank level when the stage starts (the `eini` /
 * previous `efin` / SDDP `sini` column), ``emax_b1`` the first block's
 * upper bound.  The ship can only berth with room for its whole cargo:
 * the gas already in the tank must be burnt before (LNG is not vented).
 * The row dual is the endogenous value of that forced use.
 */
void LngTerminalLP::add_room_row(const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 LinearProblem& lp,
                                 double cargo)
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto& ecols = energy_cols_at(scenario, stage);
  const auto first = stage.blocks().front().uid();
  const auto vstart = find_eini_col(scenario, stage);
  if (!vstart || !ecols.contains(first)) {
    return;
  }
  const double emax_b1 = lp.get_col_uppb(ecols.at(first));
  const double rhs = emax_b1 - (flow_conversion_rate() * cargo);
  if (const auto lo = lp.get_col_lowb(*vstart);
      lo == lp.get_col_uppb(*vstart) && lo > rhs)
  {
    SPDLOG_WARN(
        "LngTerminal '{}': stage {} starts at {} m3 with no room for its "
        "{} m3 cargo (emax {} m3): the hard room bound is infeasible",
        terminal().name,
        stage.uid(),
        lo,
        cargo,
        emax_b1);
  }
  auto row =
      SparseRow {
          // $/m³ stock value (prob · disc basis, no 1/duration).
          .cost_scale_type = ConstraintScaleType::Energy,
          .class_name = Element::class_name.full_name(),
          .constraint_name = RoomName,
          .variable_uid = uid(),
          .context = make_stage_context(scenario.uid(), stage.uid()),
      }
          .less_equal(rhs);
  row[*vstart] = 1.0;
  m_room_rows_[st_key] = lp.add_row(std::move(row));
}

/**
 * @brief Cargo reroute: the ship goes elsewhere with (part of) the
 *        stage's delivery
 *
 * Under ``surplus_mode = "reroute"``, with c = `diversion_cost` (default
 * 0), v = `diversion_value` (the net-back, required) and a delivery
 * D > 0, one
 * column per (scenario, stage); the other modes add none:
 *
 *   0 ≤ x ≤ diversion_max                 (binary when `diversion_integer`)
 *   cost  π_s · δ_t · (c − v) · D · x      [$; per cargo, no duration]
 *
 * The reroute is decided on the CARGO, before it enters the tank: the
 * landed volume shrinks by ``fcr·D·x`` — in arrival mode in the first
 * block's balance (``+fcr·D·x``, the cargo's own coefficient with the
 * sign flipped) and in the room row (``−fcr·D·x``); in uniform mode in
 * each block's balance pro rata ``Δ_b / T``.  The purchase price
 * (`delivery_cost`) stays a constant of the objective (take-or-pay) and
 * ``(c − v) ≤ 0`` is the resale revenue net of the reroute cost: the
 * gas kept here forgoes the net-back ``v − c ≥ 0``, so the tank value is
 * ``≥ v − c`` whenever the reroute is interior and a linked unit's bus
 * price is VOM + heat_rate · (v − c) when gas is marginal — never
 * negative because of the reroute.
 *
 * Limitation: x is decided with the information of the arrival stage
 * (no `diversion_notice` lag: SPAs require advance notice).  Exact in a
 * deterministic LP; in SDDP it anticipates the arrival phase's inflows
 * when the notice reaches into an earlier phase (see gas.md).
 */
void LngTerminalLP::add_diversion(SystemContext& sc,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  LinearProblem& lp,
                                  double cargo,
                                  bool arrival)
{
  // Only the reroute outlet has a release column.
  if (cargo <= 0.0 || !m_reroute_) {
    return;
  }
  const auto c = diversion_cost.at(stage.uid());
  const auto v = diversion_value.at(stage.uid());
  const bool binary = terminal().diversion_integer.value_or(false);
  const double share_max =
      std::clamp(terminal().diversion_max.value_or(1.0), 0.0, 1.0);
  const double uppb = binary ? std::floor(share_max) : share_max;
  if (uppb <= 0.0) {
    return;
  }
  const auto cname = Element::class_name.full_name();
  // Net-back of the rerouted cargo (required by validation).  Emissions
  // objective: the rerouted gas leaves the system boundary (it is burnt,
  // if at all, in another inventory), so the release costs no tCO2-eq
  // here — the local-emissions convention (docs/elements/gas.md).
  const auto net = reported_emission_cost(
      sc.options(),
      c.value_or(LngTerminal::default_diversion_cost) - v.value_or(0.0),
      {});
  SparseCol col {
      .lowb = 0.0,
      .uppb = uppb,
      // $ per released share: (c − v) [$/m³] × D [m³] × prob × discount.
      .cost = net * cargo
          * CostHelper::cost_factor(scenario.probability_factor(),
                                    stage.discount_factor()),
      .cost_scale_type = ConstraintScaleType::Energy,
      .class_name = cname,
      .variable_name = DiversionName,
      .variable_uid = uid(),
      .context = make_stage_context(scenario.uid(), stage.uid()),
  };
  ColIndex xcol {};
  if (binary) {
    const auto is_integer = !sc.simulation().phase_is_continuous(stage);
    xcol = sc.add_integer_col(
        lp,
        IntegerVariable::key(scenario,
                             stage,
                             Element::class_name,
                             uid(),
                             DiversionName,
                             IntegerScope::Phase),
        std::move(col),
        is_integer ? IntegerDomain::Integer : IntegerDomain::Relaxed,
        IntegerScope::Phase,
        unknown_group,
        std::span<const BlockUid> {});
  } else {
    xcol = lp.add_col(std::move(col));
  }

  const auto fcr = flow_conversion_rate();
  const double ts = balance_time_scale_at(scenario, stage);
  const auto& erows = energy_rows_at(scenario, stage);
  const auto& blocks = stage.blocks();
  if (arrival) {
    lp.row_at(erows.at(blocks.front().uid()))[xcol] = fcr * cargo * ts;
  } else {
    const auto total = stage.duration();
    for (const auto& block : blocks) {
      lp.row_at(erows.at(block.uid()))[xcol] =
          fcr * cargo * (block.duration() / total) * ts;
    }
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (const auto it = m_room_rows_.find(st_key); it != m_room_rows_.end()) {
    lp.row_at(it->second)[xcol] = -fcr * cargo;
  }
  m_diversion_cols_[st_key] = xcol;
  sc.add_ampl_variable(Element::class_name.snake_case(),
                       uid(),
                       DiversionName,
                       scenario,
                       stage,
                       xcol);
}

/**
 * @brief Optional spot cargoes
 *
 * One column per (scenario, stage):
 *
 *   0 ≤ n[t] ≤ spot_cargo_max[t]        (integer when `spot_integer`)
 *
 * with objective `prob · disc · spot_cost[t] · spot_cargo_volume · n[t]`
 * (a per-cargo cost: no block duration), entering the tank balance of
 * the stage's FIRST block with coefficient `−fcr · spot_cargo_volume`
 * (an inflow, the same unit as `delivery`).  The tank's `emax` bound on
 * that block's level then guarantees the room at arrival.
 *
 * `spot_annual_max` adds, per planning year y (8760-h windows of the
 * horizon, a stage in the window of its midpoint) and LP (phase):
 *
 *   Σ_{t ∈ y} n[t] ≤ spot_annual_max
 *
 * The row is created by the first stage of the year that has a spot
 * column and later stages stamp their column into it.
 */
void LngTerminalLP::add_spot_cargoes(SystemContext& sc,
                                     const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     LinearProblem& lp)
{
  const auto volume = terminal().spot_cargo_volume.value_or(0.0);
  const auto slots = spot_cargo_max.at(stage.uid()).value_or(0.0);
  if (volume <= 0.0 || slots <= 0.0) {
    return;
  }

  const auto cname = Element::class_name.full_name();
  const auto stg_ctx = make_stage_context(scenario.uid(), stage.uid());
  // A fuel purchase: no tCO2-eq in the emissions objective (the gas
  // emits where it is burnt), like a generator's fuel price.
  const auto cost = reported_emission_cost(
      sc.options(), spot_cost.at(stage.uid()).value_or(0.0), {});

  SparseCol col {
      .lowb = 0.0,
      .uppb = slots,
      // $/cargo × prob × discount: a stock-like purchase, no duration.
      .cost = cost * volume
          * CostHelper::cost_factor(scenario.probability_factor(),
                                    stage.discount_factor()),
      .cost_scale_type = ConstraintScaleType::Energy,
      .class_name = cname,
      .variable_name = SpotName,
      .variable_uid = uid(),
      .context = stg_ctx,
  };

  ColIndex spot_col {};
  if (terminal().spot_integer.value_or(false)) {
    const auto is_integer = !sc.simulation().phase_is_continuous(stage);
    spot_col = sc.add_integer_col(
        lp,
        IntegerVariable::key(scenario,
                             stage,
                             Element::class_name,
                             uid(),
                             SpotName,
                             IntegerScope::Phase),
        std::move(col),
        is_integer ? IntegerDomain::Integer : IntegerDomain::Relaxed,
        IntegerScope::Phase,
        unknown_group,
        std::span<const BlockUid> {});
  } else {
    spot_col = lp.add_col(std::move(col));
  }

  // Arrival: the first block of the stage (inflow → negative coefficient
  // in `E[b] − (1−loss)·E[b−1] + out − in = 0`).
  const auto& erows = energy_rows_at(scenario, stage);
  // A stage-total lump: on a periodic stage (one-cycle balance) it
  // enters with the balance time scale (1 when periodic_storage is off).
  lp.row_at(erows.at(stage.blocks().front().uid()))[spot_col] =
      -flow_conversion_rate() * volume * balance_time_scale_at(scenario, stage);

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  m_spot_cols_[st_key] = spot_col;
  // Arrival mode: the spot cargo needs room before berthing too.
  if (room_bound()) {
    if (!m_room_rows_.contains(st_key)) {
      add_room_row(scenario, stage, lp, 0.0);
    }
    if (const auto it = m_room_rows_.find(st_key); it != m_room_rows_.end()) {
      lp.row_at(it->second)[spot_col] = flow_conversion_rate() * volume;
    }
  }
  sc.add_ampl_variable(Element::class_name.snake_case(),
                       uid(),
                       SpotName,
                       scenario,
                       stage,
                       spot_col);

  const auto& annual = terminal().spot_annual_max;
  if (!annual.has_value()) {
    return;
  }
  const auto key =
      std::tuple {scenario.uid(), stage.phase_index(), spot_year_of(stage)};
  const auto it = m_spot_year_rows_.find(key);
  if (it != m_spot_year_rows_.end() && it->second.first != stage.uid()) {
    lp.row_at(it->second.second)[spot_col] = 1.0;
    return;
  }
  SparseRow row {
      // $/cargo scarcity value of a slot: Energy (prob · disc) basis.
      .cost_scale_type = ConstraintScaleType::Energy,
      .class_name = cname,
      .constraint_name = SpotAnnualName,
      .variable_uid = uid(),
      .context = stg_ctx,
  };
  row[spot_col] = 1.0;
  const auto ridx = lp.add_row(std::move(row).less_equal(*annual));
  m_spot_year_rows_[key] = {stage.uid(), ridx};
  m_spot_annual_rows_[st_key] = ridx;
}

/**
 * @brief Closes the linked generators in a stage without the terminal
 *
 * The send-out draw is what makes a linked unit burn LNG; with the
 * terminal out of service that draw is not written and the unit would
 * run on free fuel.  As the carrier links do, every block where no other
 * in-service gas draw or carrier link feeds the unit gets a `nofuel` row
 * (`pin_unfuelled_generator`).
 */
void LngTerminalLP::pin_unfed_generators(const SystemContext& sc,
                                         const ScenarioLP& scenario,
                                         const StageLP& stage,
                                         LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();

  for (const auto& link : terminal().generators) {
    const auto& gen = sc.element<GeneratorLP>(GeneratorLPSId {link.generator});
    // heat_rate 0: the unit draws nothing from this tank.
    if (link.heat_rate == 0.0 || !gen.is_active(stage)
        || generator_has_gas_draw(sc, gen, stage))
    {
      continue;
    }
    auto pin_at = carrier_link_fed_mask(sc, gen, stage);
    pin_at.flip();
    const auto added = pin_unfuelled_generator(
        sc, gen, scenario, stage, lp, cname, uid(), pin_at);
    if (added > 0 && !m_pin_warned_) {
      m_pin_warned_ = true;
      SPDLOG_WARN(
          "LngTerminal '{}': inactive in stage {}: generator '{}' has no "
          "fuel there and is pinned to 0 (no generation, no commitment)",
          terminal().name,
          stage.uid(),
          gen.generator().name);
    }
  }
}

/**
 * @brief Adds LNG terminal constraints to the linear problem
 *
 * Adds constraints for:
 * - Tank volume balance (via StorageLP)
 * - Regasification (send-out) flow variables
 * - Delivery inflow schedule
 * - Generator fuel consumption coupling via heat rates
 * - Boil-off gas losses (via StorageLP annual_standing_loss)
 * - The surplus outlet (`surplus_mode`): reroute of the cargo or the
 *   gas-side flare at the attached GasNode
 */
bool LngTerminalLP::add_to_lp(SystemContext& sc,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              LinearProblem& lp)
{
  static constexpr const auto& cname = Element::class_name;
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!is_active(stage)) {
    pin_unfed_generators(sc, scenario, stage, lp);
    return true;
  }

  auto&& blocks = stage.blocks();

  const auto fcr = flow_conversion_rate();

  // Resolve energy_scale from VariableScaleMap (default 1.0 if not set).
  const double energy_scale = sc.options().variable_scale_map().lookup(
      Element::class_name.full_name(), StorageBase::EnergyName, uid());

  // ── Delivery inflow columns ───────────────────────────────────────────
  // Delivery is total m³ per stage. Convert to a constant rate [m³/h]
  // across all blocks by dividing by stage duration.
  const auto stage_delivery = delivery.at(stage.uid()).value_or(0.0);
  const auto stage_duration = stage.duration();

  BIndexHolder<ColIndex> del_cols;
  map_reserve(del_cols, blocks.size());
  // ``lp_reduction``: the delivery is a constant (a column pinned at
  // ``[rate, rate]`` entering only the tank rows), so it is substituted
  // out — folded into the balance-row RHS (`StorageOptions::fixed_finp`)
  // and its contract cost into the objective constant.  Same feasible
  // set, optimum and tank duals; ``delivery_sol`` / the PAMPL attribute
  // report the constant rate.
  const bool fold_delivery = sc.options().lp_reduction();
  BIndexHolder<double> del_fixed;

  const auto mode = terminal().delivery_mode_enum();
  if (!mode.has_value()) {
    SPDLOG_CRITICAL(
        "LngTerminal '{}': unknown delivery_mode '{}' (uniform | arrival)",
        terminal().name,
        terminal().delivery_mode.value_or(""));
    return false;
  }
  const bool arrival = *mode == LngDeliveryMode::arrival;
  if (!terminal().surplus_mode_valid()) {
    SPDLOG_CRITICAL(
        "LngTerminal '{}': unknown surplus_mode '{}' (hard | reroute | "
        "flare)",
        terminal().name,
        terminal().surplus_mode.value_or(""));
    return false;
  }
  // Arrival mode: the stage volume lands in the first block (rate =
  // cargo / first-block duration, so rate × Δ_b1 = cargo).
  const auto landing_hours =
      arrival ? blocks.front().duration() : stage_duration;

  if (stage_delivery > 0.0 && landing_hours > 0.0) {
    const auto delivery_rate = stage_delivery / landing_hours;
    // Contract purchase price [$/m³] on the delivered volume rate × dt:
    // a constant of the objective for these fixed columns.
    // Emissions objective: a fuel purchase costs no tCO2-eq.
    const auto stage_delivery_cost = reported_emission_cost(
        sc.options(), delivery_cost.at(stage.uid()).value_or(0.0), {});

    if (fold_delivery) {
      map_reserve(del_fixed, blocks.size());
    }
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      if (arrival && buid != blocks.front().uid()) {
        continue;
      }
      if (fold_delivery) {
        del_fixed[buid] = delivery_rate;
        lp.add_obj_constant(
            CostHelper::block_ecost(scenario, stage, block, stage_delivery_cost)
            * delivery_rate);
        continue;
      }
      // Fixed-rate delivery: bounds = [rate, rate] (equality)
      const auto dc = lp.add_col(SparseCol {
          .lowb = delivery_rate,
          .uppb = delivery_rate,
          .cost = CostHelper::block_ecost(
              scenario, stage, block, stage_delivery_cost),
          .class_name = Element::class_name.full_name(),
          .variable_name = DeliveryName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      });
      del_cols[buid] = dc;
    }
  }

  // ── Send-out into the attached gas network (`gas_node`) ──────────────
  // Empty without a gas_node.  The gas-side flare draws from the same
  // node balance, so flared LNG passes through the vaporizers.
  auto regas_cols = add_regas_cols(sc, scenario, stage, lp);
  auto flare_cols = add_flare_cols(scenario, stage, lp, sc);

  // ── Call StorageBase::add_to_lp ───────────────────────────────────────
  // - finp = delivery columns (inflow to tank)
  // - fout = the send-out into the gas network (`regas`, empty without a
  //          `gas_node`); the linked generators' consumption is injected
  //          directly into energy_rows after this call (PLP's model)
  // - no drain: the tank never vents liquid; the flare is on the gas
  //   side (`add_flare_cols`)
  // - annual_standing_loss = BOG, charged at `boil_off_handling_cost`
  //   per m³ lost (StorageOptions::standing_loss_cost); off under
  //   `model_options.lossless` (StorageOptions::lossless)

  // Energy-equivalent factor [MWh/m³], filled by validation (mean over
  // the linked generators of 1 / heat_rate); 1 for an unvalidated
  // Planning.
  const double eef = terminal().energy_equivalent_factor.value_or(1.0);

  const StorageOptions opts {
      .use_state_variable = terminal().use_state_variable.value_or(
          storage_state_defaults::lng_terminal.use_state_variable),
      .class_name = Element::class_name.full_name(),
      .variable_uid = uid(),
      .energy_scale = energy_scale,
      .energy_equivalent_factor = eef,
      // BOG handling cost [$/m³_LNG lost]; money only (0 tCO₂-eq in the
      // emissions objective).
      .standing_loss_cost =
          reported_emission_cost(sc.options(), boil_off_handling_cost(), {}),
      .fixed_finp = del_fixed.empty() ? nullptr : &del_fixed,
      // `model_options.lossless`: no boil-off (no fictitious gas loss).
      .lossless = sc.options().lossless(),
  };

  if (!StorageBase::add_to_lp(
          cname,
          ampl_name,
          sc,
          scenario,
          stage,
          lp,
          fcr,
          del_cols,
          [](BlockUid) { return 1.0; },
          regas_cols,
          [](BlockUid) { return 1.0; },
          LinearProblem::DblMax,
          std::nullopt,
          std::nullopt,
          std::nullopt,
          opts))
  {
    SPDLOG_CRITICAL("Failed to add storage constraints for LNG terminal {}",
                    uid());
    return false;
  }

  // ── Generator fuel consumption coupling ───────────────────────────────
  // For each linked generator, inject its fuel consumption into the storage
  // energy balance rows. The energy balance row has the form:
  //   V[t] = V[t-1]×(1-loss) - fcr×fout×dt + fcr×finp×dt - fcr×drain×dt
  // We add:  + fcr × heat_rate × generation × dt
  // (positive = outflow from tank, same sign as fout)
  auto&& energy_rows_map = energy_rows_at(scenario, stage);
  // one-cycle balance on periodic stages (see balance_time_scale_at)
  const double lng_ts = balance_time_scale_at(scenario, stage);
  // PAMPL `lng_terminal.fuel = Σ_g fcr · heat_rate_g · generation_g`
  // [m³/h] — the regasified send-out drawn by the linked generators.
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> fuel_terms;
  // Send-out draw `Σ_g heat_rate_g · P_g` [m³/h] per block.
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> draw_terms;
  // Up-reserve draw `Σ_g heat_rate_g · r_up_g` per block (only with
  // `reserve_sustain_hours`; empty otherwise, so the LP is unchanged).
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> reserve_terms;
  const bool reserve_coupling = terminal().reserve_sustain_hours.has_value();
  if (!terminal().generators.empty()) {
    map_reserve_all(blocks.size(), fuel_terms, draw_terms);
    if (reserve_coupling) {
      map_reserve(reserve_terms, blocks.size());
    }
  }
  const bool use_curve = terminal().use_generator_fuel_curve.value_or(false);
  const double vaporized_per_delivered = 1.0 / (1.0 - regas_fuel_share());
  const double gas_usage =
      reserve_coupling ? terminal().reserve_gas_usage.value_or(0.0) : 0.0;
  const auto provisions_of = [&](const GeneratorLP& gen)
  {
    std::vector<const ReserveProvisionLP*> out;
    if (!reserve_coupling) {
      return out;
    }
    for (const auto& rp : sc.elements<ReserveProvisionLP>()) {
      if (rp.has_generator()
          && &sc.element<GeneratorLP>(rp.generator_sid()) == &gen)
      {
        out.push_back(&rp);
      }
    }
    return out;
  };

  for (const auto& link : terminal().generators) {
    const auto gen_sid = GeneratorLPSId {link.generator};
    const auto& gen = sc.element<GeneratorLP>(gen_sid);

    if (!gen.is_active(stage)) {
      continue;
    }

    // LP-size: a zero heat rate means this generator draws no fuel from
    // the tank, so ``fcr · heat_rate · generation`` is identically 0 in
    // every block.  Skip the link entirely rather than stamping explicit
    // zero coefficients into the energy-balance rows.  Write-out rule:
    // none — the energy-balance row is unchanged (a zero term is the
    // same as no term).
    if (link.heat_rate == 0.0) {
      continue;
    }
    // LNG vaporized per MWh: the plant receives regasified gas, so the
    // vaporizer's own fuel α raises its tank draw to hr / (1 − α).
    const double hr_link = link.heat_rate * vaporized_per_delivered;

    // Tolerant lookup: the generator may have P1-elided some blocks
    // (zero pmax); a missing block contributes no fuel draw.
    auto&& gen_cols = gen.lookup_generation_cols(scenario, stage);
    const auto provisions = provisions_of(gen);
    // Bus balance rows of the generator: the gas a deployment burns
    // (`reserve_gas_usage`) is electricity delivered to that bus, so it
    // is injected there too — otherwise the tank loses gas whose energy
    // never reaches the system (a sink).
    const BIndexHolder<RowIndex>* gen_bus_rows = nullptr;
    if (gas_usage > 0.0 && !provisions.empty()) {
      try {
        gen_bus_rows =
            &sc.element<BusLP>(gen.bus_sid()).balance_rows_at(scenario, stage);
      } catch (const std::exception&) {
        gen_bus_rows = nullptr;
      }
    }
    // Own fuel curve of the generator (`use_generator_fuel_curve`):
    // segments, scalar Generator.heat_rate, or committed no-load fuel.
    const auto* noload_cmt =
        use_curve ? find_noload_fuel_commitment(sc, gen) : nullptr;
    const bool gen_curve = use_curve
        && (gen.has_heat_rate_segments() || noload_cmt != nullptr
            || gen.generator().heat_rate.has_value());

    for (auto&& block : blocks) {
      const auto buid = block.uid();
      const auto gen_col_it = gen_cols.find(buid);
      if (gen_col_it == gen_cols.end()) {
        continue;
      }
      const auto gen_col = gen_col_it->second;
      const auto erow_idx = energy_rows_map.at(buid);

      auto& erow = lp.row_at(erow_idx);
      // fuel consumed = heat_rate × generation [MW] × duration [h]
      // × flow_conversion_rate [m³/(m³/h·h)]
      // Since fcr=1.0 by default, this is heat_rate × generation × duration
      // The energy balance expects outflow as positive coefficient.
      // Up-reserve draw rate: the link heat rate, or (own curve) the top
      // segment's slope — the most a deployed MW can burn.
      double reserve_hr = hr_link;
      if (gen_curve) {
        // link.heat_rate = m³ LNG per fuel unit of the generator curve
        for (const auto& [col, coef] :
             generator_fuel_burn_legs(gen, noload_cmt, scenario, stage, buid))
        {
          const double hr = hr_link * coef;
          erow[col] += fcr * hr * block.duration() * lng_ts;
          fuel_terms[buid].emplace_back(col, fcr * hr);
          draw_terms[buid].emplace_back(col, hr);
        }
        const auto& segs = gen.generator().heat_rate_segments;
        reserve_hr = hr_link
            * (gen.has_heat_rate_segments()
                   ? segs.back()
                   : gen.param_heat_rate(stage.uid(), buid).value_or(0.0));
      } else {
        erow[gen_col] = fcr * hr_link * block.duration() * lng_ts;
        fuel_terms[buid].emplace_back(gen_col, fcr * hr_link);
        draw_terms[buid].emplace_back(gen_col, hr_link);
      }
      for (const auto* rp : provisions) {
        const auto rcol = rp->lookup_up_provision_col(scenario, stage, buid);
        if (!rcol) {
          continue;
        }
        reserve_terms[buid].emplace_back(*rcol, reserve_hr);
        if (gas_usage > 0.0) {
          // expected deployment burnt from the tank (outflow > 0)
          erow[*rcol] +=
              fcr * gas_usage * reserve_hr * block.duration() * lng_ts;
          // ... and delivered to the bus as a MW of generation is.
          if (gen_bus_rows != nullptr) {
            if (const auto bit = gen_bus_rows->find(buid);
                bit != gen_bus_rows->end())
            {
              const double unit = lp.get_coeff(bit->second, gen_col);
              if (unit != 0.0) {
                lp.set_coeff(
                    bit->second,
                    *rcol,
                    lp.get_coeff(bit->second, *rcol) + (gas_usage * unit));
              }
            }
          }
        }
      }
      // Without an explicit `reserve_gas_usage`, the expected deployment
      // of SRMC-priced up reserve (`ur_activation_factor`, no
      // `ur_activation_cost`) is burnt from the tank at the SRMC heat
      // rate: the unit's SRMC holds no fuel, the LNG is priced here
      // (#1214).  With `reserve_gas_usage` set that burn is above.
      if (gas_usage <= 0.0) {
        double srmc_hr = hr_link;
        if (gen_curve) {
          srmc_hr *= link_srmc_heat_rate(gen, std::nullopt, stage.uid(), buid);
        }
        for (const auto& [rcol, coef] : reserve_activation_burn_legs(
                 sc, gen, scenario, stage, buid, srmc_hr))
        {
          erow[rcol] += fcr * coef * block.duration() * lng_ts;
        }
      }
    }
  }

  // The send-out into the gas network (and, through the node, the
  // flare) shares the regasification capacity with the linked
  // generators' draw: one send-out row on the total liquid vaporized.
  for (const auto& [buid, col] : regas_cols) {
    draw_terms[buid].emplace_back(col, 1.0);
  }

  if (room_bound() && stage_delivery > 0.0 && landing_hours > 0.0) {
    add_room_row(scenario, stage, lp, stage_delivery);
  }
  if (landing_hours > 0.0) {
    add_diversion(sc, scenario, stage, lp, stage_delivery, arrival);
  }
  add_sendout_rows(scenario, stage, lp, draw_terms);
  if (reserve_coupling) {
    add_reserve_rows(scenario, stage, lp, draw_terms, reserve_terms);
  }
  add_spot_cargoes(sc, scenario, stage, lp);

  // ── Store column indices ──────────────────────────────────────────────
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (del_fixed.empty()) {
    delivery_cols[st_key] = std::move(del_cols);
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         DeliveryName,
                         scenario,
                         stage,
                         delivery_cols.at(st_key));
  } else {
    // Folded delivery: `lng_terminal.delivery` resolves to the constant
    // rate (offset, no column) and `delivery_sol` is written from it.
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         DeliveryName,
                         scenario,
                         stage,
                         BIndexHolder<ColIndex> {},
                         del_fixed);
    m_delivery_fixed_[st_key] = std::move(del_fixed);
  }
  // `volume` — the tank level [m³] under its physical name; same
  // columns as the storage `energy` attribute (cf. `reservoir.volume`).
  sc.add_ampl_variable(ampl_name,
                       uid(),
                       VolumeName,
                       scenario,
                       stage,
                       energy_cols_at(scenario, stage));
  sc.add_ampl_variable(ampl_name, uid(), FuelName, scenario, stage, fuel_terms);
  // Terminal emissions: keep the gas legs [km³ per unit of column, Δ_b
  // included] of the flare and of the gas regasified (ρ · LNG vaporized,
  // the send-out row terms) for the outputs.  Only reported in the cost
  // objective; in the emissions objective the regas CO₂-eq (vaporizer
  // fuel + terminal fugitives) is charged on the same terms
  // (`reported_emission_cost`, 0 in cost mode); the flare's is in its
  // column cost (add_flare_cols).
  if (const auto ef = regas_emission(); ef.co2 > 0.0 || ef.ch4 > 0.0) {
    const double gas_per_lng = regas_factor();
    BIndexHolder<std::vector<std::pair<ColIndex, double>>> legs;
    for (const auto& block : blocks) {
      const auto it = draw_terms.find(block.uid());
      if (it == draw_terms.end() || it->second.empty()) {
        continue;
      }
      auto& bl = legs[block.uid()];
      for (const auto& [col, coef] : it->second) {
        const double gas = gas_per_lng * coef;  // km³ per unit per hour
        bl.emplace_back(col, gas * block.duration());
        if (const double counted =
                reported_emission_cost(sc.options(),
                                       0.0,
                                       {
                                           .co2 = gas * ef.co2,
                                           .ch4 = gas * ef.ch4,
                                       });
            counted != 0.0)
        {
          lp.col_at(col).cost +=
              CostHelper::block_ecost(scenario, stage, block, counted);
        }
      }
    }
    if (!legs.empty()) {
      m_gas_emission_legs_.regas[st_key] = std::move(legs);
    }
  }
  if (!flare_cols.empty()) {
    BIndexHolder<std::vector<std::pair<ColIndex, double>>> legs;
    for (const auto& block : blocks) {
      if (const auto it = flare_cols.find(block.uid()); it != flare_cols.end())
      {
        legs[block.uid()] = {{it->second, block.duration()}};
      }
    }
    m_gas_emission_legs_.flare[st_key] = std::move(legs);
    m_flare_cols_[st_key] = std::move(flare_cols);
    sc.add_ampl_variable(
        ampl_name, uid(), FlareName, scenario, stage, m_flare_cols_.at(st_key));
  }
  if (!regas_cols.empty()) {
    m_regas_cols_[st_key] = std::move(regas_cols);
    sc.add_ampl_variable(
        ampl_name, uid(), RegasName, scenario, stage, m_regas_cols_.at(st_key));
  }

  return true;
}

/**
 * @brief Adds LNG terminal solution variables to the output context
 */
bool LngTerminalLP::add_to_output(OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;

  out.add_col_sol(cname, DeliveryName, id(), delivery_cols);
  out.add_col_cost(cname, DeliveryName, id(), delivery_cols);
  if (!m_delivery_fixed_.empty()) {
    // `lp_reduction`: the delivery is a folded constant — same
    // `delivery_sol` values, no reduced cost (no column).
    out.add_col_sol_values(cname, DeliveryName, id(), m_delivery_fixed_);
  }
  out.add_col_sol(cname, SpotName, id(), m_spot_cols_);
  out.add_col_cost(cname, SpotName, id(), m_spot_cols_);
  out.add_row_dual(cname, SpotAnnualName, id(), m_spot_annual_rows_);
  out.add_row_dual(cname, RoomName, id(), m_room_rows_);
  out.add_col_sol(cname, DiversionName, id(), m_diversion_cols_);
  out.add_col_cost(cname, DiversionName, id(), m_diversion_cols_);
  out.add_row_dual(cname, SendoutName, id(), m_sendout_rows_);
  out.add_row_dual(cname, ReserveUpEnergyName, id(), m_reserve_energy_rows_);
  out.add_row_dual(cname, ReserveUpSendoutName, id(), m_reserve_sendout_rows_);
  out.add_col_sol(cname, RegasName, id(), m_regas_cols_);
  out.add_col_cost(cname, RegasName, id(), m_regas_cols_);
  out.add_col_sol(cname, FlareName, id(), m_flare_cols_);
  out.add_col_cost(cname, FlareName, id(), m_flare_cols_);
  if (!m_regas_cols_.empty() && out.emit_solution(cname.full_name())) {
    // Gas injected into the attached node [km³/h] = (1 − α) ·
    // regas_factor · regas (net of the vaporizer fuel gas).
    const double rf = (1.0 - regas_fuel_share()) * regas_factor();
    STBIndexHolder<double> injection;
    map_reserve(injection, m_regas_cols_.size());
    for (const auto& [st_key, cols] : m_regas_cols_) {
      BIndexHolder<double> vals;
      map_reserve(vals, cols.size());
      for (const auto& [buid, col] : cols) {
        vals[buid] = rf * out.primal(col);
      }
      injection[st_key] = std::move(vals);
    }
    out.add_col_sol_values(cname, GasInjectionName, id(), injection);
  }
  if (out.emit_solution(cname.full_name())) {
    // Terminal emissions [t per block]: the gas of each leg set
    // (flared / regasified, km³) times its `ReportedEmission`; CO₂-eq
    // with the GWP100 of fossil CH₄.  Reported in the cost objective,
    // counted (`reported_emission_cost`) in the emissions objective.
    const auto write = [&](const auto& legs,
                           const ReportedEmission& ef,
                           std::string_view co2_name,
                           std::string_view ch4_name,
                           std::string_view co2e_name)
    {
      if (legs.empty()) {
        return;
      }
      STBIndexHolder<double> co2;
      STBIndexHolder<double> ch4;
      STBIndexHolder<double> co2e;
      map_reserve_all(legs.size(), co2, ch4, co2e);
      for (const auto& [st_key, blocks] : legs) {
        auto& co2_st = co2[st_key];
        auto& ch4_st = ch4[st_key];
        auto& co2e_st = co2e[st_key];
        map_reserve_all(blocks.size(), co2_st, ch4_st, co2e_st);
        for (const auto& [buid, terms] : blocks) {
          double gas = 0.0;  // km³ burnt in the block
          for (const auto& [col, coef] : terms) {
            gas += coef * out.primal(col);
          }
          co2_st[buid] = ef.co2 * gas;
          ch4_st[buid] = ef.ch4 * gas;
          co2e_st[buid] = ef.co2e() * gas;
        }
      }
      out.add_col_sol_values(cname, co2_name, id(), co2);
      out.add_col_sol_values(cname, ch4_name, id(), ch4);
      out.add_col_sol_values(cname, co2e_name, id(), co2e);
    };
    write(m_gas_emission_legs_.flare,
          flare_emission(),
          FlareCo2Name,
          FlareCh4Name,
          FlareCo2eName);
    write(m_gas_emission_legs_.regas,
          regas_emission(),
          RegasCo2Name,
          RegasCh4Name,
          RegasCo2eName);
  }

  return StorageBase::add_to_output(out, Element::class_name.full_name());
}

}  // namespace gtopt
