/**
 * @file      generator_lp.cpp
 * @brief     Implementation of GeneratorLP class for generator LP formulation
 * @date      Tue Apr  1 22:03:55 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the GeneratorLP class, which handles the
 * representation of power generators in linear programming problems. It
 * includes methods to:
 * - Create variables for generation across time blocks
 * - Add capacity constraints
 * - Add bus power balance contributions
 * - Process generation costs in the objective function
 * - Output planning results for generation variables
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>
#include <optional>
#include <ranges>
#include <set>
#include <utility>
#include <vector>

#include <gtopt/active_ref.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacity_profile_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/generator_profile_lp.hpp>
#include <gtopt/inertia_provision_lp.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

namespace
{
/// The dispatch is checked or re-solved with an AC network afterwards.
[[nodiscard]] bool uses_ac_model(const PlanningOptionsLP& options)
{
  const auto& mo = options.model_options();
  return mo.ac_check.value_or(DefaultRef<std::string> {"model", "ac-check"})
      != "off"
      || mo.ac_opf_mode.value_or(
             DefaultRef<std::string> {"model", "ac-opf-mode"})
      != "off";
}
}  // namespace

/**
 * @brief Constructs a GeneratorLP from a Generator
 * @param ic Input context for parameter processing
 * @param generator Generator object to convert to LP representation
 *
 * Creates an LP representation of a generator including time-dependent
 * parameters like minimum/maximum generation limits, loss factors, and costs.
 */
GeneratorLP::GeneratorLP(const Generator& generator, const InputContext& ic)
    : CapacityBase(generator, ic, Element::class_name)
    , pmin(ic, Element::class_name, id(), std::move(object().pmin))
    , pmax(ic, Element::class_name, id(), std::move(object().pmax))
    , lossfactor(ic, Element::class_name, id(), std::move(object().lossfactor))
    , gcost(ic, Element::class_name, id(), std::move(object().gcost))
    , pmin_fcost(ic, Element::class_name, id(), std::move(object().pmin_fcost))
    , heat_rate(ic, Element::class_name, id(), std::move(object().heat_rate))
    , emission_rate(
          ic, Element::class_name, id(), std::move(object().emission_rate))
    , outage_fraction(
          ic, Element::class_name, id(), std::move(object().outage_fraction))
    , fuel_per_block_(
          ic, Element::class_name, id(), std::move(object().fuel_per_block))
{
  // Pre-size the per-segment slack-column vector so add_to_lp can
  // index into it by segment index `k = 1..K-1` (the cheapest
  // segment k=0 rides on the primary `generation_cols` entry).
  if (has_heat_rate_segments()) {
    const auto n_segments = object().heat_rate_segments.size();
    if (n_segments > 1) {
      heat_rate_slack_cols_.resize(n_segments - 1);
    }
  }
  SPDLOG_DEBUG("GeneratorLP created for generator with uid {}", uid());
}

/**
 * @brief Adds generator variables and constraints to the linear problem
 * @param sc System context containing current state
 * @param scenario Scenario being built
 * @param stage Stage being built
 * @param lp Linear problem to add variables and constraints to
 * @return True if successful, false otherwise
 *
 * This method creates:
 * 1. Generation variables for each time block
 * 2. Capacity constraints linking generation to installed capacity
 * 3. Contributions to bus power balance equations
 *
 * It handles:
 * - Time-dependent generation limits
 * - Generator loss factors
 * - Generation costs in the objective function
 * - Capacity constraints when capacity expansion is modeled
 */
bool GeneratorLP::is_built(const SystemContext& sc, const StageLP& stage) const
{
  return is_active(stage) && sc.element<BusLP>(bus_sid()).is_active(stage);
}

bool GeneratorLP::add_to_lp(SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) [[unlikely]]
  {
    return false;
  }

  // Resolve via `sc.element<BusLP>` (handles both Uid and Name forms
  // of the JSON-side `bus` SingleId variant — `std::get<Uid>` would
  // throw if the JSON used a string name).
  const auto& bus = sc.element<BusLP>(bus_sid());

  // Register filter metadata (F9) so `sum(generator(all : type="hydro")...)`
  // predicates can be evaluated at row-assembly time.
  // `fuel` is the static `Generator.fuel` reference, published twice so
  // `fuel = "GAS"` (name) and `fuel = 3` (uid) both match; a predicate
  // only ever matches the entry of its own value type.  The per-block
  // `fuel_per_block` override is not a filter key (a sum member set is
  // fixed per stage).
  if (sc.need_ampl_element_metadata(ampl_name, uid())) {
    AmplElementMetadata metadata;
    metadata.reserve(4);
    if (const auto& t = generator().type) {
      metadata.emplace_back(TypeKey, *t);
    }
    metadata.emplace_back(BusKey, ampl_metadata_uid(bus.uid()));
    if (const auto& fuel_ref = generator().fuel; fuel_ref.has_value()) {
      const auto& fuel = sc.element<FuelLP>(FuelLPSId {fuel_ref.value()});
      metadata.emplace_back(FuelKey, std::string {fuel.object().name});
      metadata.emplace_back(FuelKey, ampl_metadata_uid(fuel.uid()));
    }
    sc.register_ampl_element_metadata(ampl_name, uid(), std::move(metadata));
  }

  if (!is_active(stage)) [[unlikely]] {
    return true;
  }

  if (!bus.is_active(stage)) [[unlikely]] {
    // Active generator on an out-of-service bus: nothing to inject into,
    // so it builds nothing (no free supply); said once per element.
    warn_ref_once(Element::class_name.full_name(),
                  uid(),
                  "generator (bus out of service)",
                  bus.uid());
    return true;
  }

  auto&& [opt_capacity, capacity_col] = capacity_and_col(stage, lp);
  const double stage_capacity = opt_capacity.value_or(LinearProblem::DblMax);

  // ── Resolve fuel parameters (PLEXOS-style FK + heat-rate model) ─────
  // When `Generator.fuel` is set together with either `heat_rate`
  // (per-(stage, block) scalar/list) or `heat_rate_segments`
  // (piecewise), the per-MWh fuel cost is derived as
  // `fuel.price × heat_rate_slope` and added to the existing `gcost`
  // (treated as a non-combustion variable adder).  When `fuel` is
  // unset, the fuel-derived cost is zero and the column carries
  // `gcost` alone (legacy behaviour).
  //
  // Per-(stage, block) override: when ``Generator.fuel_per_block`` is
  // set (Issue #510 Phase 1), the per-block resolved Fuel supersedes
  // the static ``Generator.fuel`` for that cell — its stage price
  // drives the cost coefficient.  Cells whose resolved uid is the
  // sentinel ``0`` (or absent from ``fuel_array``) fall back to the
  // static fuel.  When ``fuel_per_block`` is unset, the per-block
  // cache stays empty and the cost path is byte-for-byte legacy.
  const FuelLP* static_fuel_lp = nullptr;
  if (const auto& fuel_ref = generator().fuel; fuel_ref.has_value()) {
    static_fuel_lp = &sc.element<FuelLP>(FuelLPSId {fuel_ref.value()});
  }
  const Uid static_fuel_uid =
      (static_fuel_lp != nullptr) ? static_fuel_lp->uid() : Uid {0};

  // Per-block fuel override cache.  Empty when ``fuel_per_block`` is
  // unset; otherwise holds (uid, FuelLP*) for every distinct uid that
  // appears in the schedule at this stage.  Sized for small N
  // (typically 2-3 fuels per generator).  The fuel PRICE is now
  // per-(stage, block) (Fuel.price upgraded to OptTBRealFieldSched), so
  // it is resolved per block in ``resolve_block_fuel`` rather than
  // cached once per stage.
  struct PerBlockFuelEntry
  {
    Uid uid;
    const FuelLP* fuel_lp;
  };
  std::vector<PerBlockFuelEntry> per_block_fuels;
  if (has_fuel_per_block()) {
    std::set<Uid> seen_uids;
    for (auto&& blk : stage.blocks()) {
      const auto opt = param_fuel_per_block(stage.uid(), blk.uid());
      if (!opt.has_value() || opt.value() == Uid {0}) {
        continue;
      }
      if (!seen_uids.insert(opt.value()).second) {
        continue;
      }
      const auto* flp = &sc.element<FuelLP>(FuelLPSId {SingleId {opt.value()}});
      per_block_fuels.push_back({
          .uid = opt.value(),
          .fuel_lp = flp,
      });
    }
  }

  // Resolves the effective (FuelLP*, per-block price) at a given block.
  // Falls back to the static fuel when no per-block override is set OR
  // the override cell is the sentinel uid 0.  The price is read
  // per-(stage, block); a scalar / per-stage `Fuel.price` broadcasts to
  // every block, so the legacy single-value behaviour is preserved.
  // Hot-path: when ``per_block_fuels`` is empty the lambda
  // short-circuits to the static fuel.
  const auto resolve_block_fuel =
      [&](BlockUid buid) -> std::pair<const FuelLP*, double>
  {
    const FuelLP* flp = static_fuel_lp;
    if (!per_block_fuels.empty()) {
      if (const auto opt = param_fuel_per_block(stage.uid(), buid);
          opt.has_value() && opt.value() != Uid {0})
      {
        const auto it = std::ranges::find_if(per_block_fuels,
                                             [u = opt.value()](const auto& f)
                                             { return f.uid == u; });
        if (it != per_block_fuels.end()) {
          flp = it->fuel_lp;
        }
      }
    }
    const double price = (flp != nullptr)
        ? flp->param_price(stage.uid(), buid).value_or(0.0)
        : 0.0;
    return {flp, price};
  };

  const auto& hr_segs = generator().heat_rate_segments;
  const auto& pmax_segs_arr = generator().pmax_segments;
  const bool has_pw = has_heat_rate_segments();

  // Per-MWh cost of segment k (cheapest first, k = 0), evaluated at a
  // given (stage, block) gcost / heat_rate / fuel price.  All three
  // coefficients (`gcost`, `heat_rate`, `lossfactor`) are
  // per-(stage, block); fuel price varies per block when
  // ``fuel_per_block`` is set, else per-stage.
  const auto slope_cost_per_mwh =
      [](double price, double hr_slope, double block_gcost)
  { return (price * hr_slope) + block_gcost; };

  // Effective slope for the primary `generation` column at a given
  // block.  When piecewise: slope of the cheapest segment; otherwise
  // scalar heat rate (or 0 when no fuel/heat_rate is configured).
  //
  // Emissions-mode override (issue #519): when
  // ``model_options.objective_mode = "emissions"``, the LP minimizes
  // Σ (emission_rate × generation) instead of dispatch cost.  Zero
  // out the dispatch-cost slope here; the per-MWh emission cost is
  // injected by ``EmissionSourceLP::add_to_lp``, which adds
  // ``w_z × weight × (1 − capture) × rate`` straight onto this
  // generation column (w_z = ``emission_objective_weight``: the zone
  // price relative to the reference zone, 1 when unset).  The piecewise
  // heat-rate slack fuel costs below are zeroed too (unless
  // `emission_slack_zone = "none"`); every other penalty (demand fail, soft
  // pmin, cap slack, …) stays in the objective, read as tCO2-eq.
  // Net effect: the LP minimizes CO2eq (plus those residual terms),
  // and ``Reservoir/water_value_dual`` /
  // ``Battery/energy_dual`` carry the carbon shadow price of stored
  // water / energy directly.
  const bool emissions_mode = sc.options().is_emissions_objective();
  const bool zero_segment_fuel_cost =
      emissions_mode && !sc.options().is_legacy_emissions_objective();
  const auto primary_slope_cost_at = [&](const FuelLP* block_fuel_lp,
                                         double block_fuel_price,
                                         double block_gcost,
                                         double block_heat_rate)
  {
    if (emissions_mode) {
      return 0.0;
    }
    if (has_pw) {
      return slope_cost_per_mwh(block_fuel_price, hr_segs.front(), block_gcost);
    }
    if (block_fuel_lp != nullptr) {
      return slope_cost_per_mwh(block_fuel_price, block_heat_rate, block_gcost);
    }
    return block_gcost;
  };

  const auto& balance_rows = bus.balance_rows_at(scenario, stage);
  // LinDistFlow reactive balance (empty under the DC model).
  const auto& qbalance_rows = bus.qbalance_rows_at(scenario, stage);
  BIndexHolder<ColIndex> qcols;
  // Inverter capability (q_capability_pu / s_rating_pu / volt_var):
  // only where the bus has a reactive balance.
  const bool inverter = generator().has_inverter() && !qbalance_rows.empty();
  // A unit that holds voltage or gives reactive power does so at zero
  // active output too (a synchronous condenser with pmax = 0): its column
  // says that it is in service, also to the AC check and the AC-OPF.
  const bool reactive_unit =
      (generator().qmin.has_value() || generator().qmax.has_value()
       || generator().vset.has_value() || generator().has_inverter())
      && (!qbalance_rows.empty() || uses_ac_model(sc.options()));
  if (inverter) {
    check_inverter(scenario, stage, opt_capacity, capacity_col.has_value());
  }
  const auto& blocks = stage.blocks();
  if (inverter
      || (!qbalance_rows.empty()
          && (generator().qmin.has_value() || generator().qmax.has_value())))
  {
    map_reserve(qcols, blocks.size());
  }

  BIndexHolder<ColIndex> gcols;
  BIndexHolder<ColIndex> ucols;  // soft-pmin `unserved` slack columns
  BIndexHolder<RowIndex> crows;
  map_reserve(gcols, blocks.size());
  // `crows` is populated only on the expansion branch
  // (`if (capacity_col)` below).  For generators without
  // expansion (the majority at CEN-scale), the reserved buckets
  // would be allocated and discarded.
  if (capacity_col) {
    map_reserve(crows, blocks.size());
  }

  const auto guid = uid();
  // Pre-compute st_key here (used both by the block loop's heat-rate
  // slack stash AND by the post-loop AMPL registration / output
  // bookkeeping).
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  // The heat_rate + heat_rate_segments conflict warning is once per
  // element process-wide (`warn_once_per_key`); this local flag only
  // avoids formatting the dedupe key again on every block.
  bool warned_heat_rate_and_segments = false;

  // A committed unit that is out (zero pmax) in only some blocks keeps
  // its [0, 0] columns there: the commitment rows hang on them.  Without
  // `Pmin·u ≤ p = 0` the unit would stay "on" through the outage (no start
  // afterwards, inertia and status credit in it), and without the rows of
  // a whole stage out its shutdown cost and min down time are lost.
  // "Some" is within the phase for a chronological stage (its stages are
  // linked), else within the stage.  Evaluated once, at the first zero
  // block.
  std::optional<bool> keep_zero_blocks;
  const auto keeps_zero_blocks = [&]
  {
    if (!keep_zero_blocks.has_value()) {
      const auto commits_this = [&](const CommitmentLP& cm)
      {
        return cm.targets_generator() && cm.is_active(stage)
            && sc.element<GeneratorLP>(cm.generator_sid()).uid() == guid;
      };
      const auto available = [&](const StageLP& st)
      {
        if (!is_active(st)) {
          return false;
        }
        const double cap = st.uid() == stage.uid() || capacity_col.has_value()
            ? stage_capacity
            : capacity_at(st);
        return std::ranges::any_of(
            st.blocks(),
            [&](const BlockLP& b)
            {
              const double out =
                  outage_fraction.optval(st.uid(), b.uid()).value_or(0.0);
              return sc.block_maxmin_at(st, b, pmax, pmin, cap).first
                  * (1.0 - out)
                  > 0.0;
            });
      };
      keep_zero_blocks =
          std::ranges::any_of(sc.elements<CommitmentLP>(), commits_this)
          && (available(stage)
              || (stage.is_chronological()
                  && std::ranges::any_of(sc.system().phase().stages(),
                                         available)));
    }
    return *keep_zero_blocks;
  };

  // `lp_reduction`: a block where the profile of the unit is 0 (a solar
  // plant at night) is a block with pmax = 0 and gets no column.  Only for
  // the plain unit: with a capacity column, an inverter or a reactive
  // balance the column has other uses.
  upper_folds_.erase(st_key);
  zero_profile_blocks_.erase(st_key);
  const bool zero_profile_skip = sc.options().lp_reduction_of_scenario_data()
      && opt_capacity.has_value() && !capacity_col && qbalance_rows.empty()
      && !reactive_unit;
  if (zero_profile_skip && !m_closing_profiles_.has_value()) {
    m_closing_profiles_ = find_closing_profiles(sc);
  }
  BIndexHolder<double> zero_profile_blocks;

  // Marginal cost [$/MWh] of a block without a column: the unit is
  // available at 0 MW, its cost is still data of the case.
  const auto stash_zero_block_cost = [&](BlockUid buid)
  {
    const auto vom =
        gcost.optval(scenario.uid(), stage.uid(), buid).value_or(0.0);
    const auto [fuel_lp, fuel_price] = resolve_block_fuel(buid);
    const auto srmc = primary_slope_cost_at(
        fuel_lp,
        fuel_price,
        vom,
        heat_rate.optval(stage.uid(), buid).value_or(0.0));
    vom_cost_values_[st_key][buid] = vom;
    fuel_cost_values_[st_key][buid] = srmc - vom;
    srmc_values_[st_key][buid] = srmc;
  };

  for (auto&& block : blocks) {
    const auto buid = block.uid();

    auto [block_pmax, block_pmin] =
        sc.block_maxmin_at(stage, block, pmax, pmin, stage_capacity);

    // A generator column has lower bound max(0, pmin): a negative pmin
    // is clamped, so the unit can never absorb power (e.g. a feeder
    // source meant to export).  Say so instead of clamping silently
    // (also covers file-backed pmin, which the sanity check skips).
    if (const auto raw_pmin = pmin.at(stage.uid(), buid);
        raw_pmin.has_value() && raw_pmin.value() < 0.0) [[unlikely]]
    {
      warn_once_per_key(
          WarnKey {"Generator:negative_pmin", guid},
          "Generator '{}' (uid {}): pmin = {:g} < 0 is clamped to 0 — a "
          "generator cannot absorb power; model export or consumption "
          "with a Demand sink_price (export price) or a Battery.  Logged "
          "once per element.",
          object().name,
          guid,
          raw_pmin.value());
    }

    // Maintenance outage (`outage_fraction` f, default unset = none):
    // only `1 − f` of the unit is available — both bounds scale, and
    // the expansion capacity row below becomes `gen ≤ (1 − f)·capacity`.
    double block_avail = 1.0;
    if (const auto f = outage_fraction.optval(stage.uid(), buid)) {
      if (!std::isfinite(*f) || *f < 0.0 || *f > 1.0) {
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = "outage_fraction",
                    .detail = std::format(
                        "block {}: outage_fraction = {} must be in [0, 1]",
                        buid,
                        *f),
                });
      }
      block_avail = 1.0 - *f;
      block_pmax *= block_avail;
      block_pmin *= block_avail;
      available_fraction_[st_key][buid] = block_avail;
    }

    // P1 LP-size: when both bounds are zero generation is fixed at
    // zero — the LP column, the bus-balance coefficient, and the
    // (gen ≤ capacity) capacity row are all degenerate.  Skip the
    // whole block (saves 1 col + up to 1 row per offline-gen block).
    // This is the SOURCE elimination: dropping the generation column
    // here cascades into the robust consumers (commitment, reserve,
    // inertia) creating no u/v/w/provision for the unit (a committed
    // unit: only when it is out for the whole phase).  Gated by
    // `--no-lp-reduction` for un-reduced diagnostic LPs.
    // An inverter keeps its reactive capability at zero active output
    // (a PV inverter at night), so its block is never skipped.
    if (sc.options().lp_reduction() && block_pmax == 0.0 && block_pmin == 0.0
        && !reactive_unit && !keeps_zero_blocks()) [[unlikely]]
    {
      add_zero_cell(zero_cells_, scenario, stage, buid);
      stash_zero_block_cost(buid);
      continue;
    }
    if (zero_profile_skip && block_pmin == 0.0
        && has_zero_profile(sc, scenario, stage, buid))
    {
      zero_profile_blocks[buid] = 0.0;
      stash_zero_block_cost(buid);
      continue;
    }

    const auto balance_row = balance_rows.at(buid);

    SPDLOG_DEBUG(
        "GeneratorLP::add_to_lp: gen {} stage {} block {} pmin {} "
        "pmax {} capacity {}",
        guid,
        stage.uid(),
        block.uid(),
        block_pmin,
        block_pmax,
        stage_capacity);

    const auto block_ctx =
        make_block_context(scenario.uid(), stage.uid(), block.uid());

    // Per-(stage, block) cost coefficients; fall back to 0 when unset.
    // `gcost` may also vary by scenario (3-D array or a file with a
    // `scenario` column); a TB input ignores the scenario uid.
    const auto block_gcost =
        gcost.optval(scenario.uid(), stage.uid(), block.uid()).value_or(0.0);
    const auto block_heat_rate =
        heat_rate.optval(stage.uid(), block.uid()).value_or(0.0);
    const auto block_lossfactor =
        lossfactor.optval(stage.uid(), block.uid()).value_or(0.0);

    // Validation: scalar `heat_rate` and `heat_rate_segments` are
    // mutually exclusive — earlier validate_planning has already
    // emitted the user-facing error; defensively short-circuit here.
    if (has_pw && block_heat_rate > 0.0 && !warned_heat_rate_and_segments)
        [[unlikely]]
    {
      warned_heat_rate_and_segments = true;  // build the key once per call
      warn_once_per_key(
          WarnKey {"Generator:heat_rate_and_segments", uid()},
          "GeneratorLP uid={}: both `heat_rate` and `heat_rate_segments` "
          "are set — using segments, ignoring scalar heat_rate.  Logged "
          "once per element.",
          uid());
    }

    const auto [block_fuel_lp, block_fuel_price] = resolve_block_fuel(buid);
    const auto block_primary_slope_cost = primary_slope_cost_at(
        block_fuel_lp, block_fuel_price, block_gcost, block_heat_rate);

    // ── Per-block resolved fuel uid (for `Generator/fuel_sol.parquet`) ──
    // Only stashed when ``fuel_per_block`` is set — without it, the
    // static ``Generator.fuel`` already carries the constant uid in
    // the JSON (no per-block parquet needed).  Records the sentinel
    // 0 ONLY when the per-block cell is unspecified AND the static
    // fuel is unset — that combination should be rare since it means
    // the gen has fuel_per_block declared but neither a static
    // fallback nor a per-block override at this cell.
    if (has_fuel_per_block()) {
      const auto opt_uid = param_fuel_per_block(stage.uid(), buid);
      const Uid resolved_uid = opt_uid.value_or(Uid {0});
      const Uid effective_uid =
          (resolved_uid != Uid {0}) ? resolved_uid : static_fuel_uid;
      fuel_uid_values_[st_key][buid] = static_cast<double>(effective_uid);
    }

    // Soft-`pmin`: when `pmin_fcost` is set (> 0) and there is a real
    // floor (`block_pmin > 0`), relax the hard lower bound to 0 and
    // enforce the floor via an `unserved` slack + `pmin_soft` row
    // (added below).  This keeps a forced-dispatch / must-run floor
    // economically honoured while remaining feasible if a transmission
    // / commitment / ramp limit drives the unit below `pmin`.
    const auto block_pmin_fcost = pmin_fcost.optval(stage.uid(), block.uid());
    const bool soft_pmin =
        block_pmin > 0.0 && block_pmin_fcost.value_or(0.0) > 0.0;

    // Create generation variable for this time block.  Cost on the
    // primary column carries the cheapest-segment slope (or scalar
    // heat rate, or plain gcost when no fuel is set).
    const auto gcol = lp.add_col({
        .lowb = soft_pmin ? 0.0 : block_pmin,
        .uppb = block_pmax,
        .cost = CostHelper::block_ecost(
            scenario, stage, block, block_primary_slope_cost),
        .class_name = Element::class_name.full_name(),
        .variable_name = GenerationName,
        .variable_uid = guid,
        .context = block_ctx,
    });
    gcols[buid] = gcol;

    // ── Stash per-block cost-stack components (physical $/MWh) ─────────
    // VOM = block_gcost; Fuel = primary slope minus VOM (heat_rate ·
    // fuel.price); SRMC = primary slope = VOM + Fuel.  Emitted later
    // as `Generator/{vom_cost,fuel_cost,srmc}_sol.parquet` for the
    // dispatch-cost-stack analysis (Path A — source-schedule
    // reconstruction; no LP scaling involved).
    vom_cost_values_[st_key][buid] = block_gcost;
    fuel_cost_values_[st_key][buid] = block_primary_slope_cost - block_gcost;
    srmc_values_[st_key][buid] = block_primary_slope_cost;

    // Add generator output to the bus power balance equation
    // Factor (1-lossfactor) accounts for generator losses
    auto& brow = lp.row_at(balance_row);
    brow[gcol] = 1 - block_lossfactor;

    // ── LinDistFlow reactive injection ───────────────────────────────
    if (const auto qit = qbalance_rows.find(buid); qit != qbalance_rows.end()) {
      const auto& g = generator();
      const auto& mo = sc.options().model_options();
      // `ldf_use_vset`: the unit holds its bus at w = vset²
      if (g.vset.has_value()
          && mo.ldf_use_vset.value_or(
              DefaultRef<Bool> {"model", "ldf-use-vset"}))
      {
        const auto& wc = bus.vsq_cols_at(scenario, stage);
        if (const auto wit = wc.find(buid); wit != wc.end()) {
          const double w = *g.vset * *g.vset;
          lp.set_col_lowb(wit->second, w);
          lp.set_col_uppb(wit->second, w);
        }
      }
      // `ldf_use_smax`: (P, Q) inside the capability polygon
      // cos θ_k·P + sin θ_k·Q ≤ smax (circumscribing the circle)
      const bool cap_poly = g.smax.has_value() && *g.smax > 0.0
          && mo.ldf_use_smax.value_or(
              DefaultRef<Bool> {"model", "ldf-use-smax"});
      const int nsides = std::max(sc.options().mva_polygon_sides(), 4);
      const double smax_r = cap_poly
          ? *g.smax * sc.options().mva_polygon_radius_factor(nsides)
          : 0.0;
      const auto add_capability = [&](std::optional<ColIndex> qc, double ratio)
      {
        for (int k = 0; k < nsides; ++k) {
          const double th = 2.0 * std::numbers::pi * k / nsides;
          const double cp = std::cos(th) + (qc ? 0.0 : std::sin(th) * ratio);
          const double sq = std::sin(th);
          auto row =
              SparseRow {
                  .class_name = Element::class_name.full_name(),
                  .constraint_name = SmaxName,
                  .variable_uid = guid,
                  .context =
                      make_block_context(scenario.uid(), stage.uid(), buid, k),
              }
                  .less_equal(smax_r);
          if (std::abs(cp) > 1e-12) {
            row[gcol] = cp;
          }
          if (qc && std::abs(sq) > 1e-12) {
            row[*qc] = sq;
          }
          if (!row.cmap.empty()) {
            std::ignore = lp.add_row(std::move(row));
          }
        }
      };
      if (inverter) {
        if (const auto qcol = add_inverter(sc,
                                           scenario,
                                           stage,
                                           block,
                                           lp,
                                           gcol,
                                           qit->second,
                                           opt_capacity,
                                           capacity_col,
                                           block_avail))
        {
          qcols[buid] = *qcol;
        }
      } else if (g.qmin.has_value() || g.qmax.has_value()) {
        const auto qcol = lp.add_col({
            .lowb = g.qmin.value_or(-LinearProblem::DblMax),
            .uppb = g.qmax.value_or(LinearProblem::DblMax),
            .class_name = Element::class_name.full_name(),
            .variable_name = QgenName,
            .variable_uid = guid,
            .context = block_ctx,
        });
        lp.row_at(qit->second)[qcol] = 1.0;
        qcols[buid] = qcol;
        if (cap_poly) {
          add_capability(qcol, 0.0);
        }
      } else if (g.power_factor.has_value()) {
        const double ratio = reactive_ratio(*g.power_factor);
        if (ratio != 0.0) {
          lp.row_at(qit->second)[gcol] = ratio;
        }
        if (cap_poly) {
          add_capability(std::nullopt, ratio);
        }
      } else if (cap_poly) {
        add_capability(std::nullopt, 0.0);
      }
    }

    // Add capacity constraint if capacity expansion is modeled
    // Ensures generation <= installed capacity
    if (capacity_col) {
      auto crow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = CapacityName,
              .variable_uid = guid,
              .context = block_ctx,
          }
              .greater_equal(0);
      crow[*capacity_col] = block_avail;
      crow[gcol] = -1;

      crows[buid] = lp.add_row(std::move(crow));
    }

    // ── Soft-`pmin` floor ──────────────────────────────────────────────
    // `generation + unserved ≥ pmin`, `unserved ≥ 0` priced at
    // `pmin_fcost`.  The slack is capped at `block_pmin` (the largest
    // possible shortfall, since `generation ≥ 0`).  Whenever the unit
    // can physically reach `pmin` the LP drives `unserved` to 0; under
    // congestion it pays `pmin_fcost · (pmin − generation)` instead of
    // going infeasible.
    if (soft_pmin) {
      const auto ucol = lp.add_col({
          .lowb = 0.0,
          .uppb = block_pmin,
          .cost = CostHelper::block_ecost(
              scenario, stage, block, block_pmin_fcost.value_or(0.0)),
          .class_name = Element::class_name.full_name(),
          .variable_name = UnservedName,
          .variable_uid = guid,
          .context = block_ctx,
      });
      auto srow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = PminSoftName,
              .variable_uid = guid,
              .context = block_ctx,
          }
              .greater_equal(block_pmin);
      srow[gcol] = 1.0;
      srow[ucol] = 1.0;
      [[maybe_unused]] const auto srow_idx = lp.add_row(std::move(srow));
      ucols[buid] = ucol;
    }

    // ── Piecewise heat-rate slacks ────────────────────────────────────
    // For each higher segment k = 1..K-1 add a slack `s_k ≥ 0` with
    // marginal cost `(h_k − h_{k-1}) × fuel.price` ($/MWh) and a kink
    // row `p − s_k ≤ pmax_segments[k-1]`.  Convexity (strictly
    // increasing heat rates) lets the LP pick segments in order
    // without any binary or SOS-2; convexity is enforced separately
    // in validate_planning.
    if (has_pw && hr_segs.size() > 1) {
      const auto K = hr_segs.size();
      // Resize the row / breakpoint trackers once per (gen, stage,
      // block) entry — CommitmentLP retro-fits the kink rows with
      // the ``-pmax_segs[k-1] · u`` term so the LP-relax tightens as
      // ``u`` drops (without this, the piecewise stays at full
      // capacity even when ``u`` is fractional — the regression that
      // accompanied the move of piecewise from Commitment to
      // Generator).
      if (heat_rate_kink_rows_.size() < K - 1) {
        heat_rate_kink_rows_.resize(K - 1);
      }
      if (heat_rate_kink_breakpoints_.size() < K - 1) {
        heat_rate_kink_breakpoints_.assign(
            pmax_segs_arr.begin(),
            pmax_segs_arr.begin() + static_cast<std::ptrdiff_t>(K - 1));
      }
      for (std::size_t k = 1; k < K; ++k) {
        const double marginal_slope = hr_segs[k] - hr_segs[k - 1];
        // Piecewise slack uses the per-block resolved fuel price so
        // per-block fuel switching threads through every segment of
        // the heat-rate curve (not just the cheapest / primary segment).
        // The emissions objective drops this fuel cost like the
        // primary slope (the fuel-basis emission is charged
        // on the slack by EmissionSourceLP); `emission_slack_zone =
        // "none"` keeps it (the earlier objective).
        const double slack_cost_per_mwh =
            zero_segment_fuel_cost ? 0.0 : block_fuel_price * marginal_slope;
        // Disambiguate the per-segment slack/kink (same class+var+uid)
        // by stamping the segment index into the BlockExContext —
        // mirrors how commitment_lp.cpp segments its piecewise rows.
        const auto seg_ctx = make_block_context(
            scenario.uid(), stage.uid(), buid, static_cast<int>(k));
        const auto s_col = lp.add_col({
            .lowb = 0.0,
            .uppb = LinearProblem::DblMax,
            .cost = CostHelper::block_ecost(
                scenario, stage, block, slack_cost_per_mwh),
            .class_name = Element::class_name.full_name(),
            .variable_name = HeatRateSlackName,
            .variable_uid = guid,
            .context = seg_ctx,
        });

        // Kink row: gcol − s_col ≤ pmax_segments[k-1].
        // The breakpoint pmax_segments[k-1] is the cumulative MW at
        // the END of segment (k-1) (= start of segment k).  When p
        // exceeds the breakpoint, s_col ≥ p − breakpoint and the
        // marginal cost above kicks in.
        auto kink_row =
            SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = HeatRateKinkName,
                .variable_uid = guid,
                .context = seg_ctx,
            }
                .less_equal(pmax_segs_arr[k - 1]);
        kink_row[gcol] = 1.0;
        kink_row[s_col] = -1.0;
        const auto krow = lp.add_row(std::move(kink_row));

        // Stash the slack col per segment index for output / cap
        // refactoring later.
        heat_rate_slack_cols_[k - 1][st_key][buid] = s_col;
        // Stash the kink row index so CommitmentLP can retro-fit the
        // u-gating coefficient (see commitment_lp.cpp).
        heat_rate_kink_rows_[k - 1][st_key][buid] = krow;
      }
    }
  }

  // Store generation and capacity rows for output (st_key was
  // pre-computed before the block loop).
  if (!gcols.empty()) {
    generation_cols[st_key] = std::move(gcols);
    // Register PAMPL-visible columns with the variable registry.
    sc.add_ampl_variable(ampl_name,
                         guid,
                         GenerationName,
                         scenario,
                         stage,
                         generation_cols.at(st_key));
  }
  if (!zero_profile_blocks.empty()) {
    zero_profile_blocks_[st_key] = std::move(zero_profile_blocks);
  }
  if (!crows.empty()) {
    capacity_rows[st_key] = std::move(crows);
  }
  if (!qcols.empty()) {
    qgen_cols[st_key] = std::move(qcols);
    // `generator.qgen` in user constraints (registration only).
    sc.add_ampl_variable(
        ampl_name, guid, QgenName, scenario, stage, qgen_cols.at(st_key));
  }
  if (!ucols.empty()) {
    unserved_cols[st_key] = std::move(ucols);
    // `unserved` is the soft-pmin shortfall slack — an internal LP column
    // (kept for output and the pmin_soft row) with no user-constraint use
    // case, so it is NOT registered as an AMPL attribute.
  }

  // `capainst` is registered centrally by CapacityBase::add_to_lp.

  return true;
}

auto GeneratorLP::find_closing_profiles(const SystemContext& sc) const
    -> ClosingProfiles
{
  const auto is_self = [&](const SingleId& sid)
  {
    if (const auto* const ref_uid = std::get_if<Uid>(&sid)) {
      return *ref_uid == uid();
    }
    const auto* const ref_name = std::get_if<Name>(&sid);
    return ref_name != nullptr && *ref_name == generator().name;
  };

  const bool needs_column =
      std::ranges::any_of(
          sc.elements<CommitmentLP>(),
          [&](const CommitmentLP& cm)
          { return cm.targets_generator() && is_self(cm.generator_sid()); })
      || std::ranges::any_of(
          sc.elements<ReserveProvisionLP>(),
          [&](const ReserveProvisionLP& rp)
          { return rp.has_generator() && is_self(rp.generator_sid()); })
      || std::ranges::any_of(sc.elements<InertiaProvisionLP>(),
                             [&](const InertiaProvisionLP& ip)
                             { return is_self(ip.generator_sid()); });

  ClosingProfiles out;
  if (needs_column) {
    return out;
  }
  for (const auto& [i, prof] : enumerate(sc.elements<GeneratorProfileLP>())) {
    if (is_self(prof.generator_sid())) {
      out.generator_profiles.push_back(static_cast<std::size_t>(i));
    }
  }
  for (const auto& [i, prof] : enumerate(sc.elements<CapacityProfileLP>())) {
    const auto& p = prof.profile_element();
    if (p.owner_kind == ProfileOwnerKind::Generator && is_self(p.owner)) {
      out.capacity_profiles.push_back(static_cast<std::size_t>(i));
    }
  }
  return out;
}

bool GeneratorLP::has_zero_profile(const SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   BlockUid buid) const
{
  if (!m_closing_profiles_.has_value()) {
    return false;
  }
  const auto any_zero = [&](const auto& profiles, const auto& positions)
  {
    return std::ranges::any_of(
        positions,
        [&](std::size_t i)
        {
          const auto& prof = profiles[i];
          return prof.is_active(stage)
              && prof.profile_value(scenario.uid(), stage.uid(), buid) == 0.0;
        });
  };
  return any_zero(sc.elements<GeneratorProfileLP>(),
                  m_closing_profiles_->generator_profiles)
      || any_zero(sc.elements<CapacityProfileLP>(),
                  m_closing_profiles_->capacity_profiles);
}

std::optional<BoundFold> GeneratorLP::fold_upper_bound(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid,
    double value,
    LinearProblem& lp) const
{
  if (!sc.options().lp_reduction_of_scenario_data()) {
    return std::nullopt;
  }
  const auto gcol = lookup_generation_col(scenario, stage, buid);
  if (!gcol.has_value() || !(value >= lp.get_col_lowb(*gcol))) {
    return std::nullopt;
  }
  const BoundFold fold {
      .col = *gcol,
      .value = value,
      .tightens = value < lp.get_col_uppb(*gcol),
  };
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!upper_folds_[st_key].emplace(buid, fold).second) {
    return std::nullopt;
  }
  if (fold.tightens) {
    lp.defer_col_uppb(fold.col, fold.value);
  }
  return fold;
}

void GeneratorLP::check_inverter(const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 std::optional<double> capacity,
                                 bool has_capacity_col) const
{
  const auto& g = generator();
  const auto bad =
      [&](const std::string& field, double value, const std::string& expected)
  {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = field,
                .value = std::format("{}", value),
                .expected = expected,
            });
  };
  if (g.q_capability_pu && !(*g.q_capability_pu >= 0.0)) {
    bad("q_capability_pu", *g.q_capability_pu, ">= 0");
  }
  if (g.s_rating_pu && !(*g.s_rating_pu > 0.0)) {
    bad("s_rating_pu", *g.s_rating_pu, "> 0");
  }
  if (!capacity && !has_capacity_col) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "capacity",
                .value = "unset",
                .expected = "a capacity or an expansion on the generator",
                .detail = "q_capability_pu / s_rating_pu / volt_var scale "
                          "with the generator capacity",
            });
  }
  if (const auto& vv = g.volt_var) {
    if (!(vv->slope.value_or(0.0) >= 0.0)) {
      bad("volt_var.slope", vv->slope.value_or(0.0), ">= 0");
    }
    if (!(vv->v_ref.value_or(1.0) > 0.0)) {
      bad("volt_var.v_ref", vv->v_ref.value_or(1.0), "> 0");
    }
    if (!(vv->deadband.value_or(0.0) >= 0.0)) {
      bad("volt_var.deadband", vv->deadband.value_or(0.0), ">= 0");
    }
    if (has_capacity_col) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "volt_var",
                  .expected = "a generator without expansion",
                  .detail = "the droop slope·C·(w − w_ref) is bilinear in "
                            "an expansion column; give the generator a "
                            "fixed `capacity`",
              });
    }
  }
}

std::optional<ColIndex> GeneratorLP::add_inverter(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const BlockLP& block,
    LinearProblem& lp,
    ColIndex gcol,
    RowIndex qbalance_row,
    std::optional<double> capacity,
    std::optional<ColIndex> capacity_col,
    double avail)
{
  // ── Inverter reactive capability (LinDistFlow) ─────────────────────
  //   capability:  |Q| ≤ q·C                (C = capacity column or value)
  //   rating:      cos θ_k·P + sin θ_k·Q ≤ s·C,  θ_k = 2πk/n
  //   volt-var:    Q = −slope·C·d,  d = (w − v_ref²)/(2·v_ref)
  //                (dead band δ: d = m + e⁺ − e⁻, |m| ≤ δ, two binaries)
  // C carries the block availability (1 − outage_fraction).
  const auto& g = generator();
  const auto buid = block.uid();
  const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
  const auto cname = Element::class_name.full_name();
  const double cap = avail * capacity.value_or(0.0);
  const bool fixed_pf = g.power_factor.has_value() && !g.q_capability_pu
      && !g.volt_var && !g.qmin && !g.qmax;

  std::optional<ColIndex> qcol;
  if (!fixed_pf) {
    double lowb = g.qmin.value_or(-LinearProblem::DblMax);
    double uppb = g.qmax.value_or(LinearProblem::DblMax);
    if (g.q_capability_pu && !capacity_col) {
      lowb = std::max(lowb, -*g.q_capability_pu * cap);
      uppb = std::min(uppb, *g.q_capability_pu * cap);
    }
    qcol = lp.add_col({
        .lowb = lowb,
        .uppb = uppb,
        .class_name = cname,
        .variable_name = QgenName,
        .variable_uid = uid(),
        .context = ctx,
    });
    lp.row_at(qbalance_row)[*qcol] = 1.0;
    if (g.q_capability_pu && capacity_col) {
      for (const int side : {1, -1}) {
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = QcapName,
                .variable_uid = uid(),
                .context = make_block_context(
                    scenario.uid(), stage.uid(), buid, side > 0 ? 0 : 1),
            }
                .less_equal(0.0);
        row[*qcol] = side;
        row[*capacity_col] = -*g.q_capability_pu * avail;
        std::ignore = lp.add_row(std::move(row));
      }
    }
  }

  // Q as a linear expression: the column, or ratio·P (fixed pf).
  const double pf_ratio = fixed_pf ? reactive_ratio(*g.power_factor) : 0.0;
  if (fixed_pf && pf_ratio != 0.0) {
    lp.row_at(qbalance_row)[gcol] = pf_ratio;
  }

  if (g.s_rating_pu) {
    const int sides = sc.options().mva_polygon_sides();
    const int n = sides >= 3 ? sides : 8;
    // `mva_polygon_inscribed`: the rating radius shrinks by cos(π/n)
    const double s_pu =
        *g.s_rating_pu * sc.options().mva_polygon_radius_factor(n);
    for (int k = 0; k < n; ++k) {
      const double th = 2.0 * std::numbers::pi * k / n;
      const double c = std::cos(th);
      const double sn = std::sin(th);
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = SratingName,
              .variable_uid = uid(),
              .context =
                  make_block_context(scenario.uid(), stage.uid(), buid, k),
          }
              .less_equal(capacity_col ? 0.0 : s_pu * cap);
      double pcoef = std::abs(c) > 1e-12 ? c : 0.0;
      if (std::abs(sn) > 1e-12) {
        if (qcol) {
          row[*qcol] = sn;
        } else {
          pcoef += sn * pf_ratio;
        }
      }
      if (pcoef != 0.0) {
        row[gcol] = pcoef;
      }
      if (capacity_col) {
        row[*capacity_col] = -s_pu * avail;
      }
      if (row.size() > 0) {
        std::ignore = lp.add_row(std::move(row));
      }
    }
  }

  if (const auto& vv = g.volt_var; vv && qcol) {
    const auto& bus = sc.element<BusLP>(bus_sid());
    const auto& wcols = bus.vsq_cols_at(scenario, stage);
    const auto wit = wcols.find(buid);
    if (wit != wcols.end()) {
      const double vref = vv->v_ref.value_or(1.0);
      const double kq = vv->slope.value_or(0.0) * cap;  // MVAr / p.u.
      const double db = vv->deadband.value_or(0.0);
      const auto wcol = wit->second;
      // Q + kq·d = 0 with d = w/(2·vref) − vref/2.
      auto row =
          SparseRow {
              .class_name = cname,
              .constraint_name = VoltVarName,
              .variable_uid = uid(),
              .context = ctx,
          }
              .equal(db > 0.0 ? 0.0 : kq * vref / 2.0);
      row[*qcol] = 1.0;
      if (db <= 0.0) {
        if (kq != 0.0) {
          row[wcol] = kq / (2.0 * vref);
        }
        std::ignore = lp.add_row(std::move(row));
      } else {
        // d = m + e⁺ − e⁻:  w/(2·vref) − m − e⁺ + e⁻ = vref/2
        const double w_lo = lp.get_col_lowb(wcol);
        const double w_hi = std::min(lp.get_col_uppb(wcol), 2.25);
        const double big = std::max({std::abs(w_hi - (vref * vref)),
                                     std::abs(w_lo - (vref * vref)),
                                     2.0 * vref * db})
            / (2.0 * vref);
        const auto add = [&](double lo, double hi, bool integer, int idx)
        {
          return lp.add_col({
              .lowb = lo,
              .uppb = hi,
              .is_integer = integer,
              .class_name = cname,
              .variable_name = integer ? VvSelName : VvDevName,
              .variable_uid = uid(),
              .context =
                  make_block_context(scenario.uid(), stage.uid(), buid, idx),
          });
        };
        const auto mcol = add(-db, db, false, 0);
        const auto epos = add(0.0, big, false, 1);
        const auto eneg = add(0.0, big, false, 2);
        const auto zpos = add(0.0, 1.0, true, 0);
        const auto zneg = add(0.0, 1.0, true, 1);
        row[epos] = kq;
        row[eneg] = -kq;
        std::ignore = lp.add_row(std::move(row));
        auto split =
            SparseRow {
                .class_name = cname,
                .constraint_name = VvDevName,
                .variable_uid = uid(),
                .context =
                    make_block_context(scenario.uid(), stage.uid(), buid, 0),
            }
                .equal(vref / 2.0);
        split[wcol] = 1.0 / (2.0 * vref);
        split[mcol] = -1.0;
        split[epos] = -1.0;
        split[eneg] = 1.0;
        std::ignore = lp.add_row(std::move(split));
        // e± ≤ big·z±;  z⁺ = 1 → m = δ;  z⁻ = 1 → m = −δ.
        const auto sel_row = [&](int idx, double lo, double hi)
        {
          return SparseRow {
              .class_name = cname,
              .constraint_name = VvSelName,
              .variable_uid = uid(),
              .context =
                  make_block_context(scenario.uid(), stage.uid(), buid, idx),
          }
              .bound(lo, hi);
        };
        auto r0 = sel_row(0, -LinearProblem::DblMax, 0.0);
        r0[epos] = 1.0;
        r0[zpos] = -big;
        std::ignore = lp.add_row(std::move(r0));
        auto r1 = sel_row(1, -LinearProblem::DblMax, 0.0);
        r1[eneg] = 1.0;
        r1[zneg] = -big;
        std::ignore = lp.add_row(std::move(r1));
        auto r2 = sel_row(2, -db, LinearProblem::DblMax);
        r2[mcol] = 1.0;
        r2[zpos] = -2.0 * db;
        std::ignore = lp.add_row(std::move(r2));
        auto r3 = sel_row(3, -LinearProblem::DblMax, db);
        r3[mcol] = 1.0;
        r3[zneg] = 2.0 * db;
        std::ignore = lp.add_row(std::move(r3));
      }
    }
  }
  return qcol;
}

/**
 * @brief Adds generator output results to the output context
 * @param out Output context to add results to
 * @return True if successful, false otherwise
 *
 * Processes planning results for:
 * - Generation variables (primal solution and costs)
 * - Capacity constraint dual values (shadow prices)
 * - Capacity-related outputs via base class
 */
bool GeneratorLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();

  const auto pid = id();
  // Primary dispatch + marginal-unit signal: kept on the default
  // `solution` / `reduced_cost` gates — every downstream consumer
  // (gtopt_marginal_units, gtopt_check_output, gtopt_compare,
  // gtopt_results_summary) reads at least one of these.
  if (zero_profile_blocks_.empty()) {
    out.add_col_sol(cname, GenerationName, pid, generation_cols);
  } else {
    // `lp_reduction`: 0 where a zero profile left no column.
    auto generation = zero_profile_blocks_;
    for (const auto& [st_key, cols] : generation_cols) {
      auto& values = generation[st_key];
      for (const auto& [buid, col] : cols) {
        values[buid] = out.primal(col);
      }
    }
    out.add_col_sol_values(cname, GenerationName, pid, generation);
  }
  out.add_col_sol_zeros(cname, GenerationName, pid, zero_cells_);
  if (!qgen_cols.empty()) {
    out.add_col_sol(cname, QgenName, pid, qgen_cols);
  }
  if (upper_folds_.empty() || !out.has_col_costs()) {
    out.add_col_cost(cname, GenerationName, pid, generation_cols);
  } else {
    // `lp_reduction`: the dual of a row taken as the column bound goes to
    // the element that owns the row, not to the reduced cost.
    STBIndexHolder<double> costs;
    map_reserve(costs, generation_cols.size());
    for (const auto& [st_key, cols] : generation_cols) {
      const auto f_it = upper_folds_.find(st_key);
      auto& values = costs[st_key];
      map_reserve(values, cols.size());
      for (const auto& [buid, col] : cols) {
        double cost = out.cost(col);
        if (f_it != upper_folds_.end()) {
          if (const auto it = f_it->second.find(buid); it != f_it->second.end())
          {
            cost -= it->second.row_dual(out.primal(col), cost);
          }
        }
        values[buid] = cost;
      }
    }
    out.add_col_cost_values(cname, GenerationName, pid, costs);
  }

  // ── Extras (opt-in via `--write-out ...,extras:Generator`) ─────────
  //
  // The capacity-row dual is the shadow price on `gen <= pmax`; useful
  // for capacity-expansion audits but unused by the dispatch /
  // marginal-unit pipelines.  Heat-rate slack primals + reduced costs
  // are per-segment piecewise diagnostics: marginal-unit attribution
  // uses `srmc_sol` (kept under `solution` below), which already
  // encodes the active segment's slope.  No current consumer reads
  // either set.
  out.add_row_dual_extras(cname, CapacityName, pid, capacity_rows);
  for (const auto& scols : heat_rate_slack_cols_) {
    out.add_col_sol_extras(cname, HeatRateSlackName, pid, scols);
    out.add_col_cost_extras(cname, HeatRateSlackName, pid, scols);
  }

  // ── PLEXOS-aligned per-MWh dispatch cost stack ($/MWh) ─────────────
  //
  //   Generator/srmc_sol.parquet      — VOM + Fuel = active-segment
  //                                    cost coefficient on the
  //                                    `generation` column, matches
  //                                    PLEXOS `SRMC` (Short-Run
  //                                    Marginal Cost).  Used by
  //                                    `gtopt_marginal_units` for
  //                                    piecewise / time-varying SRMC
  //                                    attribution.
  //   Generator/vom_cost_sol.parquet  — VOM part of the SRMC [$/MWh]:
  //                                    the per-MWh coefficient
  //                                    `gcost(s, t, b)` (PLEXOS `VOM
  //                                    Charge`), NOT multiplied by the
  //                                    dispatch.
  //   Generator/fuel_cost_sol.parquet — fuel part of the SRMC [$/MWh]:
  //                                    the active-segment coefficient
  //                                    minus `gcost` (`heat_rate ·
  //                                    fuel.price`), NOT multiplied by
  //                                    the dispatch.
  //
  // VOM and fuel are demoted to `extras`: `srmc_sol` already gives the
  // active-segment marginal cost (`srmc = vom + fuel`), and total
  // operational cost is `srmc · dispatch · duration` — neither
  // decomposition is needed by any current consumer.  Anyone who
  // wants the accounting split opts in via `--write-out
  // ...,extras:Generator`.  SRMC stays on the default `solution` gate.
  out.add_col_sol_values(cname, "srmc", pid, srmc_values_);
  if (!available_fraction_.empty()) {
    // Applied maintenance outage fraction f = 1 − available, per block.
    STBIndexHolder<double> outage;
    map_reserve(outage, available_fraction_.size());
    for (const auto& [st_key, bvals] : available_fraction_) {
      auto& ost = outage[st_key];
      map_reserve(ost, bvals.size());
      for (const auto& [buid, avail] : bvals) {
        ost[buid] = 1.0 - avail;
      }
    }
    out.add_col_sol_values(cname, OutageFractionName, pid, outage);
  }
  out.add_col_sol_values_extras(cname, "vom_cost", pid, vom_cost_values_);
  out.add_col_sol_values_extras(cname, "fuel_cost", pid, fuel_cost_values_);

  // ── Per-block resolved fuel uid (Issue #510 Phase 1) ──────────────
  // Emitted as `Generator/fuel_sol.parquet` ONLY when
  // `has_fuel_per_block()` is true (i.e. ``fuel_uid_values_`` was
  // populated during ``add_to_lp``).  Skipping the call when the
  // stash is empty satisfies acceptance criterion #4 — for the legacy
  // single-fuel case the static ``Generator.fuel`` uid is already in
  // the input JSON, so a constant per-block parquet would be pure
  // redundancy.
  if (!fuel_uid_values_.empty()) {
    out.add_col_sol_values(cname, "fuel", pid, fuel_uid_values_);
  }

  // ── Usage accounting (`options.output_usage_metrics`) ─────────────
  //
  //   Generator/usage_on_sol   — 1 when the unit generates (p > ε) in the
  //                              block, else 0 (× block hours = operating
  //                              hours).
  //   Generator/usage_ramp_sol — |p_b − p_{b−1}| [MW] on chronological
  //                              stages (ramp mileage); the first block
  //                              of a stage has no predecessor in the
  //                              cell and reads 0.
  //
  // Both are nonlinear in the solution (indicator, absolute value), so
  // they cannot be rebuilt from `generation_sol` aggregates downstream.
  if (out.options().output_usage_metrics()) {
    add_usage_to_output(out);
  }

  return CapacityBase::add_to_output(out);
}

void GeneratorLP::add_usage_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  // Cell scene / phase only (no cross-collection reach).
  const auto& cell_scene = out.cell_scene();
  const auto& cell_phase = out.cell_phase();

  STBIndexHolder<double> on_values;
  STBIndexHolder<double> ramp_values;
  for (const auto& scenario : cell_scene.scenarios()) {
    for (const auto& stage : cell_phase.stages()) {
      const auto& cols = lookup_generation_cols(scenario, stage);
      const auto st_key = std::tuple {scenario.uid(), stage.uid()};
      if (cols.empty() && !zero_cells_.contains(st_key)
          && !zero_profile_blocks_.contains(st_key))
      {
        continue;
      }
      auto& on_st = on_values[st_key];
      auto& ramp_st = ramp_values[st_key];
      const bool chrono = stage.is_chronological();
      map_reserve(on_st, stage.blocks().size());
      if (chrono) {
        map_reserve(ramp_st, stage.blocks().size());
      }
      std::optional<double> prev;
      for (const auto& block : stage.blocks()) {
        const auto buid = block.uid();
        // An elided column (zero-pmax or zero-profile block) is a unit at
        // 0 MW: off, and it still ramps down to 0.
        const auto it = cols.find(buid);
        const double p = it != cols.end() ? out.primal(it->second) : 0.0;
        on_st[buid] = p > usage_on_threshold ? 1.0 : 0.0;
        if (chrono) {
          ramp_st[buid] = prev ? std::abs(p - *prev) : 0.0;
          prev = p;
        }
      }
    }
  }
  out.add_col_sol_values(cname, UsageOnName, id(), on_values);
  out.add_col_sol_values(cname, UsageRampName, id(), ramp_values);
}

auto GeneratorLP::fuel_burn_legs(const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 BlockUid buid) const
    -> std::vector<std::pair<ColIndex, double>>
{
  std::vector<std::pair<ColIndex, double>> legs;
  const auto gcol = lookup_generation_col(scenario, stage, buid);
  if (!gcol) {
    return legs;
  }
  if (has_heat_rate_segments()) {
    const auto& hr_segs = generator().heat_rate_segments;
    legs.reserve(hr_segs.size());
    legs.emplace_back(*gcol, hr_segs.front());
    for (std::size_t k = 1; k < hr_segs.size(); ++k) {
      if (k - 1 >= heat_rate_slack_cols_.size()) {
        break;
      }
      if (const auto s_col =
              lookup_inner(heat_rate_slack_cols_[k - 1], scenario, stage, buid))
      {
        legs.emplace_back(*s_col, hr_segs[k] - hr_segs[k - 1]);
      }
    }
    return legs;
  }
  const auto hr = heat_rate.optval(stage.uid(), buid).value_or(0.0);
  if (hr != 0.0) {
    legs.emplace_back(*gcol, hr);
  }
  return legs;
}

}  // namespace gtopt
