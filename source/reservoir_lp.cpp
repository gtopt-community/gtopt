/**
 * @file      reservoir_lp.cpp
 * @brief     Implementation of ReservoirLP class
 * @date      Wed Jul 30 23:22:30 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the ReservoirLP class which provides the linear
 * programming representation of water reservoirs, including their storage
 * constraints and relationships with other system components.
 */

#include <algorithm>
#include <format>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gtopt/active_ref.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/storage_state_defaults.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/warn_once.hpp>
#include <gtopt/water_travel.hpp>
#include <gtopt/waterway_lp.hpp>

namespace gtopt
{

ReservoirLP::ReservoirLP(const Reservoir& preservoir, const InputContext& ic)
    : StorageBase(preservoir, ic, Element::class_name)
    , capacity(ic, Element::class_name, id(), std::move(reservoir().capacity))
{
  // Guard rail: an invalid spill travel-time setting must never be
  // silently read as "no delay" (validate_planning reports the same).
  if (const auto err = water_travel_error(
          std::format("Reservoir '{}' spill", reservoir().name),
          reservoir().spill_water_travel());
      !err.empty())
  {
    throw std::invalid_argument(err);
  }
}

WaterTravelMode ReservoirLP::spill_travel_mode(const SystemContext& sc,
                                               const StageLP& stage) const
{
  return resolve_water_travel_mode(sc,
                                   stage,
                                   reservoir().spill_water_travel(),
                                   reservoir().spill_junction.has_value());
}

/**
 * @brief Adds reservoir constraints to the linear problem
 *
 * @param sc System context containing component relationships
 * @param scenario Current scenario being processed
 * @param stage Current stage being processed
 * @param lp Linear problem to add constraints to
 * @return true if successful, false on error
 *
 * Adds constraints for:
 * - Water extraction from reservoir
 * - Storage capacity limits
 * - Connection to junction balance equations
 */
bool ReservoirLP::is_built(const SystemContext& sc, const StageLP& stage) const
{
  return is_active(stage)
      && sc.element<JunctionLP>(junction_sid()).is_active(stage);
}

/**
 * @brief Build the emin ramp schedule (emin_ramp.hpp) of this reservoir.
 *
 * Runs once per ReservoirLP.  The schedule walks EVERY simulation stage
 * in time order from the first one the reservoir is active in, starting
 * at the case `eini`; it reads only input data (emin, the scenario-minimum
 * inflows, waterway `fmin`, seepage), so each scene / phase LP computes
 * the identical floor — non-anticipative by construction under SDDP.
 */
void ReservoirLP::make_emin_ramp_schedule(const SystemContext& sc)
{
  m_emin_ramp_built_ = true;
  const auto& options = sc.options();
  if (!options.strict_storage_emin()
      || options.emin_ramp(reservoir().emin_ramp) != EminRamp::from_eini)
  {
    return;  // no hard floor, or no ramp: emin as is
  }
  const auto eini_opt = reservoir().eini;
  if (!eini_opt.has_value()) {
    return;  // validate_planning warns: the ramp starts at eini
  }
  if (reservoir().daily_cycle.value_or(
          storage_state_defaults::reservoir.daily_cycle))
  {
    return;  // the level closes every stage: no multi-stage recovery
  }
  const double eini = *eini_opt;
  // Mode: explicit, else `rate` when a rate is given, else `inflow`.
  const auto default_mode = reservoir().emin_ramp_rate.has_value()
      ? EminRampMode::rate
      : EminRampMode::inflow;
  const auto& mode_name = reservoir().emin_ramp_mode;
  const auto mode = mode_name.has_value()
      ? enum_from_name<EminRampMode>(*mode_name).value_or(EminRampMode::rate)
      : default_mode;
  const double rate = reservoir().emin_ramp_rate.value_or(0.0);
  const double fcr = flow_conversion_rate();

  // Blocks in time order from the first active stage.
  struct BlockPos
  {
    const StageLP* stage;
    const BlockLP* block;
  };
  std::vector<BlockPos> pos;
  std::vector<double> emin_v;
  for (const auto& stage : sc.simulation().stages()) {
    if (!is_active(stage)) {
      continue;
    }
    for (const auto& block : stage.blocks()) {
      pos.push_back({.stage = &stage, .block = &block});
      emin_v.push_back(
          std::max(0.0, param_emin(stage.uid(), block.uid()).value_or(0.0)));
    }
  }

  // `inflow` mode: per block, the scenario-minimum exogenous net inflow
  // of the reservoir junction minus the waterway `fmin` leaving it
  // (seepage waterways: max(fmin, seepage), seepage evaluated at the
  // ramp level).  Upstream releases are decisions, not counted.
  std::vector<double> net_v;
  std::vector<const ReservoirSeepageLP*> seepages;
  std::vector<const WaterwayLP*> seep_ways;
  if (mode == EminRampMode::inflow) {
    const auto my_junction = sc.element<JunctionLP>(junction_sid()).uid();
    std::vector<const FlowLP*> flows;
    for (const auto& flow : sc.elements<FlowLP>()) {
      if (flow.has_junction()
          && sc.element<JunctionLP>(flow.junction_sid()).uid() == my_junction)
      {
        flows.push_back(&flow);
      }
    }
    for (const auto& seep : sc.elements<ReservoirSeepageLP>()) {
      if (sc.element<ReservoirLP>(seep.reservoir_sid()).uid() == uid()) {
        seepages.push_back(&seep);
        seep_ways.push_back(&sc.element<WaterwayLP>(seep.waterway_sid()));
      }
    }
    std::vector<const WaterwayLP*> outs;
    for (const auto& way : sc.elements<WaterwayLP>()) {
      if (sc.element<JunctionLP>(way.junction_a_sid()).uid() == my_junction
          && std::ranges::find(seep_ways, &way) == seep_ways.end())
      {
        outs.push_back(&way);
      }
    }
    const auto& scenarios = sc.simulation().scenarios();
    net_v.reserve(pos.size());
    for (const auto& [stage, block] : pos) {
      double q_min =
          scenarios.empty() ? 0.0 : std::numeric_limits<double>::max();
      for (const auto& scenario : scenarios) {
        double q = 0.0;
        for (const auto* flow : flows) {
          // A priced Flow (`fcost`) is a decision band [0, discharge]
          // (#1161), like an upstream release: not counted.
          if (!flow->is_active(*stage) || flow->is_priced()) {
            continue;
          }
          const double d =
              flow->aperture_value(scenario.uid(), stage->uid(), block->uid())
                  .value_or(0.0);
          q += flow->is_input() ? d : -d;
        }
        q_min = std::min(q_min, q);
      }
      double out = 0.0;
      for (const auto* way : outs) {
        if (way->is_active(*stage)) {
          out += std::max(
              0.0, way->param_fmin(stage->uid(), block->uid()).value_or(0.0));
        }
      }
      net_v.push_back(q_min - out);
    }
  }

  // Time base of the level (#1214).  The balance steps a block
  // by its duration, a WEIGHT on a typical-period stage — except under
  // `model_options.periodic_storage`, where a periodic stage's balance
  // runs ONE period on real time steps and the stage-end state is
  // efin = s + n·(x_{N−1} − s) (StorageLP `CycleScaleName`).  There the
  // floor inside the stage grows on real hours, and the next stage starts
  // from that n-fold stage gain (added to its first block's increment).
  const bool periodic_storage = options.periodic_storage();
  const auto real_steps = [&](const StageLP& st)
  {
    return periodic_storage && st.is_periodic()
        && st.period_hours().has_value();
  };
  const StageLP* ramp_stage = nullptr;
  double ramp_stage_start = 0.0;
  const auto delta = [&](std::size_t k, double level)
  {
    const auto& [stage, block] = pos[k];
    double jump = 0.0;
    if (stage != ramp_stage) {
      if (ramp_stage != nullptr && real_steps(*ramp_stage)) {
        jump = (ramp_stage->repetitions() - 1.0) * (level - ramp_stage_start);
      }
      ramp_stage = stage;
      ramp_stage_start = level + jump;
    }
    const double dur =
        real_steps(*stage) ? stage->real_duration(*block) : block->duration();
    if (mode == EminRampMode::rate) {
      return jump + (rate * dur);
    }
    double seep = 0.0;
    for (std::size_t i = 0; i < seepages.size(); ++i) {
      if (!seepages[i]->is_active(*stage)) {
        continue;
      }
      const double fmin = std::max(
          0.0,
          seep_ways[i]->param_fmin(stage->uid(), block->uid()).value_or(0.0));
      seep +=
          std::max(fmin, seepages[i]->max_rate_at(stage->uid(), level + jump));
    }
    return jump + ((net_v[k] - seep) * fcr * dur);
  };
  m_emin_ramp_schedule_ = gtopt::build_emin_ramp(eini, emin_v, delta);
  const auto& sched = m_emin_ramp_schedule_;
  if (!sched.active) {
    return;
  }

  // Per-stage caps.
  for (std::size_t k = 0; k < pos.size(); ++k) {
    auto& entry = m_emin_ramp_[pos[k].stage->uid()];
    if (entry.caps.empty()) {
      entry.start = sched.start_cap(k, eini);
    }
    entry.caps.push_back(sched.caps[k]);
  }

  // Ramp length: logged once per reservoir (every scene / phase LP
  // computes the same schedule).
  if (first_time_key(WarnKey {"Reservoir:emin_ramp", uid()})) {
    const auto mode_str = enum_name(mode);
    if (sched.end_block.has_value()) {
      const auto k = *sched.end_block;
      double hours = 0.0;
      for (std::size_t i = 0; i <= k; ++i) {
        hours += pos[i].block->duration();
      }
      SPDLOG_INFO(
          "Reservoir '{}' uid={}: emin ramp from eini={} ({}) reaches emin={} "
          "at stage uid={} block uid={} after {} h",
          reservoir().name,
          uid(),
          eini,
          mode_str,
          emin_v[k],
          pos[k].stage->uid(),
          pos[k].block->uid(),
          hours);
    } else {
      SPDLOG_WARN(
          "Reservoir '{}' uid={}: emin ramp from eini={} ({}) does not reach "
          "emin within the horizon (last floor {} < emin {}); the floor stays "
          "below emin in every block",
          reservoir().name,
          uid(),
          eini,
          mode_str,
          sched.caps.empty() ? eini : sched.caps.back(),
          emin_v.empty() ? 0.0 : emin_v.back());
    }
  }
}

auto ReservoirLP::emin_ramp_at(const SystemContext& sc, const StageLP& stage)
    -> const EminRampStage*
{
  if (!m_emin_ramp_built_) {
    make_emin_ramp_schedule(sc);
  }
  const auto it = m_emin_ramp_.find(stage.uid());
  return it == m_emin_ramp_.end() ? nullptr : &it->second;
}

bool ReservoirLP::absorbs_uniform_spill(const SystemContext& sc,
                                        const StageLP& stage) const
{
  const bool strict = sc.options().strict_storage_emin();
  const double cap =
      param_capacity(stage.uid()).value_or(LinearProblem::DblMax);
  double top = cap;
  double floor = 0.0;
  for (const auto& block : stage.blocks()) {
    top = std::min(top, param_emax(stage.uid(), block.uid()).value_or(cap));
    if (strict) {
      floor =
          std::max(floor, param_emin(stage.uid(), block.uid()).value_or(0.0));
    }
  }
  const double band = top - floor;
  if (band <= 0.0) {
    return false;
  }

  // Junctions whose fixed inflow reaches this one with no storage between.
  const auto junction_uid = [&sc](const JunctionLPSId& sid)
  { return sc.element<JunctionLP>(sid).uid(); };
  std::vector<std::pair<Uid, Uid>> arcs;
  for (const auto& way : sc.elements<WaterwayLP>()) {
    if (way.has_junction_b()) {
      arcs.emplace_back(junction_uid(way.junction_a_sid()),
                        junction_uid(way.junction_b_sid()));
    }
  }
  for (const auto& tur : sc.elements<TurbineLP>()) {
    if (tur.uses_junctions() && tur.has_junction_b()) {
      arcs.emplace_back(junction_uid(tur.junction_a_sid()),
                        junction_uid(tur.junction_b_sid()));
    }
  }
  std::vector<Uid> stores;
  for (const auto& rsv : sc.elements<ReservoirLP>()) {
    stores.push_back(junction_uid(rsv.junction_sid()));
  }
  std::vector<Uid> reach {
      junction_uid(junction_sid()),
  };
  for (std::size_t k = 0; k < reach.size(); ++k) {
    const auto down = reach[k];
    for (const auto& [from, to] : arcs) {
      if (to == down && !std::ranges::contains(reach, from)
          && !std::ranges::contains(stores, from))
      {
        reach.push_back(from);
      }
    }
  }
  std::vector<const FlowLP*> flows;
  for (const auto& flow : sc.elements<FlowLP>()) {
    // A priced Flow is a decision band, not a fixed inflow.
    if (flow.has_junction() && flow.is_active(stage) && !flow.is_priced()
        && std::ranges::contains(reach, junction_uid(flow.junction_sid())))
    {
      flows.push_back(&flow);
    }
  }

  std::vector<double> hours;
  hours.reserve(stage.blocks().size());
  for (const auto& block : stage.blocks()) {
    hours.push_back(block.duration());
  }
  std::vector<double> volumes(hours.size());
  // Roundoff of the accumulated volumes, relative to the band.
  constexpr double tolerance = 1e-9;
  return std::ranges::all_of(
      sc.simulation().scenarios(),
      [&](const ScenarioLP& scenario)
      {
        std::ranges::fill(volumes, 0.0);
        for (const auto* flow : flows) {
          const double sign = flow->is_input() ? 1.0 : -1.0;
          for (std::size_t b = 0; b < hours.size(); ++b) {
            volumes[b] += sign * hours[b] * flow_conversion_rate()
                * flow->aperture_value(
                          scenario.uid(), stage.uid(), stage.blocks()[b].uid())
                      .value_or(0.0);
          }
        }
        return uniform_spill_volume(volumes, hours) <= band * (1.0 + tolerance);
      });
}

bool ReservoirLP::spill_is_uniform_at(const SystemContext& sc,
                                      const StageLP& stage) const
{
  const auto ref = SpillOmRef::from(reservoir());
  const auto profile = sc.options().reservoir_spill_profile(ref.profile);
  return spill_is_uniform(profile, stage, ref)
      && (profile == SpillProfile::uniform || absorbs_uniform_spill(sc, stage));
}

bool ReservoirLP::add_to_lp(SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp)
{
  static constexpr const auto& cname = Element::class_name;
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!is_active(stage)) {
    return true;
  }

  const auto stage_capacity =
      capacity.at(stage.uid()).value_or(LinearProblem::DblMax);

  const auto& junction = sc.element<JunctionLP>(junction_sid());
  if (!junction.is_active(stage)) {
    return true;
  }

  auto&& balance_rows = junction.balance_rows_at(scenario, stage);
  auto&& blocks = stage.blocks();

  // No artificial extraction default.  The extraction column is the net flow
  // into the reservoir junction (``+1`` in the balance row): the positive /
  // ``fmax`` direction is the RELEASE sent downstream, the negative /
  // ``fmin`` direction is the reservoir ACCEPTING (storing) incoming water.
  // The finite bounds come solely from reservoir data (``fmin``/``fmax``),
  // which the topology flow estimator now sets for every reservoir.  When a
  // bound is unset the column is left UNBOUNDED (±DblMax) rather than clamped
  // to a magic ±6000/9000 m³/s — the previous default removed here.  A free
  // (or one-sided-infinite) column is acceptable; per-reservoir data, when
  // present, tightens it.
  const auto fmin = reservoir().fmin.value_or(-LinearProblem::DblMax);
  const auto fmax = reservoir().fmax.value_or(LinearProblem::DblMax);
  const bool structurally_free =
      !reservoir().fmin.has_value() && !reservoir().fmax.has_value();

  // Resolve energy_scale from VariableScaleMap (default 1.0 if not set).
  const double energy_scale = sc.options().variable_scale_map().lookup(
      Element::class_name.full_name(), StorageBase::EnergyName, uid());

  BIndexHolder<ColIndex> rcols;
  map_reserve(rcols, blocks.size());

  // flow_scale is resolved by add_col from the VariableScaleMap metadata.
  // We read back the resolved value from the first column for StorageOptions.
  double flow_scale = 1.0;

  for (auto&& block : blocks) {
    const auto buid = block.uid();

    // LP-size: a reservoir that cannot extract (``fmin == fmax == 0``,
    // a pure pass-through / accumulation node) has a degenerate
    // extraction column fixed at 0.  Its junction-balance and
    // energy-balance coefficients are then dead, so skip the column
    // entirely — mirrors the waterway zero-flow skip.  StorageBase's
    // ``has_fout`` / ``has_finp`` ``.contains(buid)`` checks tolerate
    // the missing block.  Write-out rule: the extraction is
    // written as 0.
    if (sc.options().lp_reduction() && fmin == 0.0 && fmax == 0.0) [[unlikely]]
    {
      add_zero_cell(zero_cells_, scenario, stage, buid);
      continue;
    }

    // rsv_fext: physical flow bounds [m³/s].
    // add_col auto-resolves flow_scale from VariableScaleMap metadata.
    const auto rc = lp.add_col(SparseCol {
        .lowb = fmin,
        .uppb = fmax,
        // Free by design when fmin / fmax are unset: the junction balance
        // (``+1`` here) fixes its value, so the LP_QUALITY FREE-column
        // check does not report it (``validation.warn_structural_free``).
        .structural_free = structurally_free,
        .class_name = Element::class_name.full_name(),
        .variable_name = ExtractionName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    });

    rcols[buid] = rc;
    flow_scale = lp.get_col_scale(rc);

    // The extraction adds flow to the junction balance (in m³/s).
    // Physical coefficient is 1.0; flatten() multiplies by col_scale.
    auto& brow = lp.row_at(balance_rows.at(buid));
    brow[rc] = 1.0;
  }

  // Energy-equivalent factor [MWh/hm³]: filled by validation
  // (`fill_energy_equivalent_factors`); 1 only for a Planning that never
  // went through validation (direct PlanningLP construction in tests).
  const double eef = reservoir().energy_equivalent_factor.value_or(1.0);
  // Water-value dual hint of the balance row (row scaling only, read
  // when `lp_matrix_options.water_dual_target > 0`): the water value of
  // one hm³ at VOLL (`demand_fail_cost`; 0 = no hint) × 5 MWh/hm³,
  // decoupled from the energy factor so the row scaling does not move
  // when validation fills the factor.  The raw `demand_fail_cost`, not
  // the `elastic_voll` with its fallback price: a scaling hint, where 0 = no
  // hint.
  const double legacy_hint = sc.options().demand_fail_cost()
      * Reservoir::default_mean_production_factor;

  const auto* const ramp = emin_ramp_at(sc, stage);
  const StorageOptions opts {
      .use_state_variable = reservoir().use_state_variable.value_or(
          storage_state_defaults::reservoir.use_state_variable),
      .daily_cycle = reservoir().daily_cycle.value_or(
          storage_state_defaults::reservoir.daily_cycle),
      .cycle_at_eini = true,
      .cycle_close =
          cycle_close_at(reservoir().cycle_close, to_size(stage.stage_index())),
      .prev_close_none = to_size(stage.stage_index()) > 0
          && cycle_close_at(reservoir().cycle_close,
                            to_size(stage.stage_index()) - 1)
              == CycleClose::none,
      .cycle_window_hours = reservoir().cycle_window.value_or(0.0),
      .cycle_bounds = periodic_bounds_at(reservoir().periodic_bounds,
                                         to_size(stage.stage_index()))
                          .value_or(sc.options().reservoir_periodic_bounds()),
      .cap_margin = sc.options().storage_cap_margin(),
      .class_name = Element::class_name.full_name(),
      .variable_uid = uid(),
      .energy_scale = energy_scale,
      .flow_scale = flow_scale,
      .energy_equivalent_factor = eef,
      .water_value_hint = reservoir().water_value_hint.value_or(legacy_hint),
      .dual_scale = reservoir().dual_scale.value_or(1.0),
      .integration = sc.options().storage_integration(
          reservoir().storage_integration, /*reservoir=*/true),
      .emin_ramp_caps = ramp != nullptr ? std::span<const double> {ramp->caps}
                                        : std::span<const double> {},
      .emin_ramp_start = ramp != nullptr
          ? ramp->start
          : std::numeric_limits<double>::infinity(),
  };
  // Spill O&M cost (spill_om_cost.hpp) on top of the user's
  // `spillway_cost`; only when the drain exists (`spillway_cost` set).
  // 0 (option off) leaves the cost untouched (byte-identical LP).
  const auto drain_cost = spillway_cost().transform(
      [&](double c)
      {
        return c
            + spill_om_flow_cost(SpillOmRef::from(reservoir()),
                                 sc.options().spill_om_cost());
      });
  if (!StorageBase::add_to_lp(
          cname,
          ampl_name,
          sc,
          scenario,
          stage,
          lp,
          flow_conversion_rate(),
          rcols,
          [](BlockUid) { return 1.0; },
          rcols,
          [](BlockUid) { return 1.0; },
          stage_capacity,
          std::nullopt,
          drain_cost,
          spillway_capacity(),
          opts))
  {
    SPDLOG_CRITICAL("Failed to add storage constraints for reservoir {}",
                    uid());

    return false;
  }

  // PLP-style spill routing: when the reservoir specifies an optional
  // `spill_junction`, also wire the drain column into that junction's
  // per-block balance row with coefficient +1 (m³/s as inflow).  This
  // mirrors PLP's `qv` chain (qv28 appears in COLBUN's balance AND in
  // the downstream MACHICURA junction balance via SerVer).  When unset
  // the drain remains a pure storage sink — matching PLP behaviour for
  // reservoirs whose `SerVer = 0`.
  if (const auto& spill_junction_uid = reservoir().spill_junction;
      spill_junction_uid.has_value())
  {
    const auto& spill_junction =
        sc.element<JunctionLP>(JunctionLPSId {*spill_junction_uid});
    if (spill_junction.is_active(stage)) {
      const auto& spill_balance_rows =
          spill_junction.balance_rows_at(scenario, stage);
      const auto routing = spill_travel_mode(sc, stage);
      if (const auto* dcols_ptr = find_drain_cols(scenario, stage);
          dcols_ptr != nullptr && routing == WaterTravelMode::none)
      {
        for (auto&& block : blocks) {
          const auto buid = block.uid();
          auto& sbrow = lp.row_at(spill_balance_rows.at(buid));
          sbrow[dcols_ptr->at(buid)] = 1.0;
        }
      } else if (dcols_ptr != nullptr) {
        // Spill travel time: the arrival (not the spill) credits the
        // spill junction (WaterTravelRoute, shared with Waterway).
        WaterTravelRoute::SourceCols sources;
        map_reserve(sources, dcols_ptr->size());
        for (const auto& [buid, col] : *dcols_ptr) {
          sources[buid] = {col};
        }
        const auto spill_sid = JunctionLPSId {*spill_junction_uid};
        m_spill_route_.add_to_lp(
            sc,
            scenario,
            stage,
            lp,
            {
                .class_name = Element::class_name,
                .uid = uid(),
                .names = &water_travel_spill_names,
                .buffer_classes = &reservoir_spill_buffer_classes,
                .mode = routing,
                .travel_time = reservoir().spill_travel_time.value_or(0.0),
                .buffers = reservoir().spill_travel_buffers.value_or(1),
                .initial_transit_flow = reservoir().spill_initial_transit_flow,
            },
            sources,
            spill_balance_rows,
            1.0,
            [this, &sc, spill_sid](const StageLP& s)
            {
              return is_built(sc, s)
                  && sc.element<JunctionLP>(spill_sid).is_active(s);
            });
      }
    } else {
      // Spill junction out of service: the drain stays a pure storage
      // sink this stage (spilled water leaves the system, as with no
      // `spill_junction`).  Said once per reservoir.
      warn_ref_once(Element::class_name.full_name(),
                    uid(),
                    "spill routing (spill_junction out of service: the "
                    "spill leaves the system)",
                    spill_junction.uid());
    }
  }

  if (const auto mode =
          sc.options().reservoir_spill_mode(reservoir().spill_mode);
      mode != SpillMode::free)
  {
    add_overflow_spill(scenario, stage, lp, mode == SpillMode::overflow_mip);
  } else if (const auto* dcols = find_drain_cols(scenario, stage);
             dcols != nullptr && spill_is_uniform_at(sc, stage))
  {
    add_uniform_spill(
        lp, Element::class_name.full_name(), uid(), scenario, stage, *dcols);
  }

  // storing the indices for this scenario and stage
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  extraction_cols[st_key] = std::move(rcols);

  // Register reservoir-specific PAMPL columns.  Storage-generic variables
  // (energy/drain/eini/efin/soft_emin) are registered centrally by
  // StorageBase::add_to_lp.
  sc.add_ampl_variable(ampl_name,
                       uid(),
                       ExtractionName,
                       scenario,
                       stage,
                       extraction_cols.at(st_key));
  // `volume` is the reservoir-natural name of the storage `energy`
  // column (documented PAMPL attribute); same columns, same scale.
  sc.add_ampl_variable(ampl_name,
                       uid(),
                       VolumeName,
                       scenario,
                       stage,
                       energy_cols_at(scenario, stage));

  return true;
}

std::optional<RowIndex> ReservoirLP::last_cycle_level_row(
    const ScenarioLP& scenario,
    const StageLP& stage,
    const LinearProblem& lp,
    BlockUid buid,
    ColIndex ecol) const
{
  // `add_col` stored the open bound as the solver's infinity (1e20, 1e30),
  // not as `DblMax`.
  if (!is_infinity(lp.get_col_uppb(ecol), lp.infinity())) {
    return std::nullopt;  // the column carries the limits
  }
  return find_cycle_shift_row(scenario, stage, buid);
}

/**
 * Overflow-only spill (`spill_mode = "overflow"`).
 *
 * The physical law is `drain_b > 0 ⇒ e_b = crest_b` (an uncontrolled
 * spillway discharges only the water above its crest).  Its graph is not
 * convex, so no LP can encode it exactly without an objective term (see
 * docs/formulation/mathematical-formulation.md, "Overflow-only spill").
 * This emits the tightest valid LP description, with no cost:
 *
 *   e_b ≤ crest_b                               (column bound)
 *   drain_b · (crest_b − L_b) ≤ Q · (e_b − L_b)   (convex-hull row)
 *
 * `Q` = the drain's upper bound (spillway capacity, m³/s), `L_b` = the lower
 * bound of `e_b`.  The row is the secant of the overflow law between the
 * empty (`e_b = L_b`, no spill) and the full (`e_b = crest_b`, spill up to
 * Q) reservoir: every physical overflow schedule stays feasible, and the
 * drain vanishes as the storage approaches its floor.
 *
 * On a periodic stage with `PeriodicBounds::last` the law reads the level
 * of the last cycle, `x_b + (n − 1)·(x_{N−1} − s)`: `level` below is the
 * expression of its `cycle_shift` row in place of the column `e_b`.  With
 * `PeriodicBounds::none` it reads the stage-end level in every block.
 */
void ReservoirLP::add_overflow_spill(const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     LinearProblem& lp,
                                     bool exact_mip)
{
  const auto* dcols = find_drain_cols(scenario, stage);
  if (dcols == nullptr) {
    return;  // no drain (spillway_capacity == 0): nothing to restrict
  }
  const auto& ecols = energy_cols_at(scenario, stage);
  const auto end_level = has_free_cycle_levels(scenario, stage)
      ? find_efin_col(scenario, stage)
      : std::nullopt;
  const auto crest = reservoir().spill_crest;
  auto& rows = spill_overflow_rows[{scenario.uid(), stage.uid()}];

  for (auto&& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto dit = dcols->find(buid);
    const auto eit = ecols.find(buid);
    if (dit == dcols->end() || eit == ecols.end()) {
      continue;
    }
    const auto dcol = dit->second;
    const auto ecol = end_level.value_or(eit->second);

    // Crest: the overflow level, never above emax.  Water above a crest
    // below emax would spill, so the storage is capped there.
    const auto level_row =
        last_cycle_level_row(scenario, stage, lp, buid, ecol);
    const double emax_b =
        level_row ? lp.row_at(*level_row).uppb : lp.get_col_uppb(ecol);
    const double crest_b = std::min(crest.value_or(emax_b), emax_b);
    if (crest_b < emax_b) {
      if (level_row) {
        lp.row_at(*level_row).uppb = crest_b;
      } else {
        lp.set_col_uppb(ecol, crest_b);
      }
    }

    const double q_cap = lp.get_col_uppb(dcol);
    const double low_b =
        level_row ? lp.row_at(*level_row).lowb : lp.get_col_lowb(ecol);
    // row += factor · level
    const auto add_level = [&](SparseRow& target, double factor)
    {
      if (!level_row) {
        target[ecol] += factor;
        return;
      }
      for (const auto& [col, coeff] : lp.row_at(*level_row).cmap) {
        target[col] += factor * coeff;
      }
    };
    const double span = crest_b - low_b;
    const auto unbounded = [&lp](double v)
    { return is_infinity(v, lp.infinity()); };
    if (unbounded(q_cap) || unbounded(crest_b) || unbounded(low_b)
        || span <= 0.0)
    {
      // Unbounded spillway or a degenerate storage range: the hull is
      // not finite — only the crest cap applies.
      warn_once_per_key(
          WarnKey {"Reservoir:spill_overflow", uid()},
          "Reservoir uid={}: spill_mode=overflow needs a finite "
          "spillway_capacity and a finite crest (spill_crest or emax) above "
          "the storage floor; only the crest cap applies.  Logged once per "
          "reservoir.",
          uid());
      continue;
    }

    const auto block_ctx =
        make_block_context(scenario.uid(), stage.uid(), block.uid());
    if (exact_mip) {
      // Exact disjunction: y_b = 1 ⇔ at the crest; drain only then.
      //   drain_b ≤ Q·y_b,   e_b ≥ L_b + (crest_b − L_b)·y_b
      // Projecting y_b out of the LP relaxation gives the hull row below.
      const auto ycol = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = 1.0,
          .class_name = Element::class_name.full_name(),
          .variable_name = SpillOnName,
          .variable_uid = uid(),
          .context = block_ctx,
      }
                                       .integer());
      auto cap_row =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = SpillOverflowName,
              .variable_uid = uid(),
              .context = block_ctx,
          }
              .less_equal(0.0);
      cap_row[dcol] = 1.0;
      cap_row[ycol] = -q_cap;
      rows[buid] = lp.add_row(std::move(cap_row));
      auto lvl_row =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = SpillCrestName,
              .variable_uid = uid(),
              .context = block_ctx,
          }
              .greater_equal(low_b);
      add_level(lvl_row, 1.0);
      lvl_row[ycol] = -span;
      [[maybe_unused]] const auto lr = lp.add_row(std::move(lvl_row));
      continue;
    }

    auto row =
        SparseRow {
            .class_name = Element::class_name.full_name(),
            .constraint_name = SpillOverflowName,
            .variable_uid = uid(),
            .context = block_ctx,
        }
            .less_equal(-q_cap * low_b / span);
    row[dcol] = 1.0;
    add_level(row, -q_cap / span);
    rows[buid] = lp.add_row(std::move(row));
  }
}

/**
 * @brief Adds reservoir solution variables to the output context
 *
 * @param out Output context to write results to
 * @return true if successful, false on error
 *
 * Outputs the solution values for:
 * - Water extraction flows
 * - Storage variables
 * - Associated costs
 */
bool ReservoirLP::add_to_output(OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;

  // Extraction columns have .scale = flow_scale; auto-descaled by
  // LinearInterface's get_col_sol() / get_col_cost().
  out.add_col_sol(cname, ExtractionName, id(), extraction_cols);
  out.add_col_sol_zeros(cname, ExtractionName, id(), zero_cells_);
  out.add_col_cost(cname, ExtractionName, id(), extraction_cols);
  // Spill travel time (empty unless a spill travel time is active).
  m_spill_route_.add_to_output(
      out, cname.full_name(), id(), water_travel_spill_names);
  if (!spill_overflow_rows.empty()) {
    out.add_row_dual(cname, SpillOverflowName, id(), spill_overflow_rows);
  }
  if (!spill_inflow_rows.empty()) {
    out.add_row_dual(cname, SpillInflowName, id(), spill_inflow_rows);
  }

  // Publish the per-block volume-balance dual under `water_value`
  // rather than the storage-generic `energy` stem.  See
  // `ReservoirLP::WaterValueName` for the rationale.
  return StorageBase::add_to_output(
      out, Element::class_name.full_name(), WaterValueName);
}

/**
 * Inflow cap of the overflow spill (overflow modes only):
 *
 *   drain_b ≤ Σ_{k ∈ in(j)} c_k · x_k + D_b  (row `spill_inflow`)
 *
 * `in(j)` = every term of the reservoir junction's balance row with a
 * positive coefficient except the reservoir's own extraction (natural
 * inflows, incoming waterways, upstream spill routed here, ...).  `D_b` =
 * the fixed inflows `lp_reduction` folded into the balance RHS
 * (`FlowLP::lookup_folded_discharge`): they have no column in the row.
 *
 * Validity.  The junction balance is `Σ_in + ext_b − Σ_out = 0` and the
 * storage balance `e_b = a·e_{b−1} − fcr·dt·(ext_b + drain_b) − …` (other
 * storage terms are losses).  Under the overflow law a block that spills
 * ends at the crest, `e_b = C_b`; with `a ≤ 1` and `e_{b−1} ≤ C_b`:
 *   fcr·dt·(ext_b + drain_b) ≤ a·e_{b−1} − C_b ≤ 0
 *   ⇒ drain_b ≤ −ext_b = Σ_in − Σ_out ≤ Σ_in   (Σ_out ≥ 0).
 * A block that does not spill satisfies the row whenever Σ_in ≥ 0.  So
 * the row is emitted only when every other balance term is sign-definite
 * (lower bound ≥ 0) and the previous storage column cannot exceed the
 * crest (`uppb(e_{b−1}) ≤ C_b`); otherwise the block is skipped.  With
 * `PeriodicBounds::last` the same holds on the last cycle: its first
 * block starts from `s + (n − 1)·Δ`, between the stage start and end, so
 * under the larger of their two caps.  With `PeriodicBounds::none` no block
 * has a level to compare, so there are no such rows.
 */
void ReservoirLP::add_overflow_inflow_cap(const SystemContext& sc,
                                          const ScenarioLP& scenario,
                                          const StageLP& stage,
                                          LinearProblem& lp)
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!spill_overflow_rows.contains(st_key)) {
    return;  // free mode, or no drain
  }
  if (has_free_cycle_levels(scenario, stage)) {
    return;
  }
  const auto* dcols = find_drain_cols(scenario, stage);
  const auto* xcols = find_extraction_cols(scenario, stage);
  const auto& junction = sc.element<JunctionLP>(junction_sid());
  const auto* brows = junction.find_balance_rows(scenario, stage);
  if (dcols == nullptr || brows == nullptr) {
    return;
  }
  const auto& ecols = energy_cols_at(scenario, stage);
  auto& rows = spill_inflow_rows[st_key];

  std::vector<const FlowLP*> junction_flows;
  for (const auto& flow : sc.elements<FlowLP>()) {
    if (flow.has_junction()
        && sc.element<JunctionLP>(flow.junction_sid()).uid() == junction.uid())
    {
      junction_flows.push_back(&flow);
    }
  }

  // Cap of the level before the block.
  auto prev_cap =
      find_eini_col(scenario, stage)
          .transform([&](ColIndex c) { return lp.get_col_uppb(c); });
  const auto efin_col = find_efin_col(scenario, stage);
  bool first = true;
  for (auto&& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto dit = dcols->find(buid);
    const auto eit = ecols.find(buid);
    const auto bit = brows->find(buid);
    if (dit == dcols->end() || eit == ecols.end() || bit == brows->end()) {
      prev_cap.reset();
      continue;
    }
    const auto ecol = eit->second;
    const auto level_row =
        last_cycle_level_row(scenario, stage, lp, buid, ecol);
    const double crest_b =
        level_row ? lp.row_at(*level_row).uppb : lp.get_col_uppb(ecol);
    if (level_row && first && prev_cap && efin_col) {
      // the last cycle starts between the stage start and the stage end
      prev_cap = std::max(*prev_cap, lp.get_col_uppb(*efin_col));
    }
    first = false;
    const bool prev_ok = prev_cap.has_value() && *prev_cap <= crest_b;
    prev_cap = crest_b;
    if (!prev_ok) {
      continue;
    }

    std::optional<ColIndex> xcol;
    if (xcols != nullptr) {
      if (const auto xit = xcols->find(buid); xit != xcols->end()) {
        xcol = xit->second;
      }
    }

    // Folded flows count exactly as their columns would: an input adds to
    // the inflow, a negative discharge makes the term signed.
    bool valid = true;
    double folded_inflow = 0.0;
    for (const auto* flow : junction_flows) {
      const double d =
          flow->lookup_folded_discharge(scenario, stage, buid).value_or(0.0);
      if (d < 0.0) {
        valid = false;
      } else if (flow->is_input()) {
        folded_inflow += d;
      }
    }

    auto row =
        SparseRow {
            .class_name = Element::class_name.full_name(),
            .constraint_name = SpillInflowName,
            .variable_uid = uid(),
            .context = make_block_context(scenario.uid(), stage.uid(), buid),
        }
            .greater_equal(-folded_inflow);
    for (const auto& [col, coeff] : lp.row_at(bit->second).cmap) {
      if (xcol == col || coeff == 0.0) {
        continue;
      }
      if (lp.get_col_lowb(col) < 0.0) {
        valid = false;  // a signed term could act as inflow or outflow
        break;
      }
      if (coeff > 0.0) {
        row[col] = coeff;
      }
    }
    if (!valid) {
      warn_once_per_key(
          WarnKey {"Reservoir:spill_inflow", uid()},
          "Reservoir uid={}: spill_mode overflow inflow cap skipped (a "
          "junction-balance term can be negative).  Logged once per "
          "reservoir.",
          uid());
      continue;
    }
    row[dit->second] -= 1.0;
    rows[buid] = lp.add_row(std::move(row));
  }
}

}  // namespace gtopt
