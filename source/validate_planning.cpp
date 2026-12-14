/**
 * @file      validate_planning.cpp
 * @brief     Semantic validation of a parsed Planning object
 * @date      Wed Mar 19 00:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements referential integrity, range, and completeness checks
 * that run after JSON parsing but before LP construction.
 */

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <format>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/battery.hpp>
#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/build_lifetime.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/cycle_close.hpp>
#include <gtopt/datacenter.hpp>
#include <gtopt/datacenter_priority.hpp>
#include <gtopt/demand_emin_mode.hpp>
#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/flow.hpp>
#include <gtopt/gas_enums.hpp>
#include <gtopt/generator_enums.hpp>
#include <gtopt/geo_point.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/reservoir_seepage_check.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/risk_measure.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/storage_integration.hpp>
#include <gtopt/storage_state_defaults.hpp>
#include <gtopt/transition_integrality.hpp>
#include <gtopt/units.hpp>
#include <gtopt/user_constraint_enums.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/validation/check_runner.hpp>
#include <gtopt/validation/report.hpp>
#include <gtopt/water_travel.hpp>

namespace gtopt
{

namespace
{

/// `[first, last)` block range of @p stg clamped to @p nblocks.
///
/// `count_block` defaults to `std::dynamic_extent` ("every remaining
/// block"): `first_block + count_block` would then wrap around to
/// `first_block - 1` and silently skip the stage, so the unset count is
/// mapped to the end explicitly (same rule as the bounds Resolver).
[[nodiscard]] constexpr auto stage_block_range(const Stage& stg,
                                               std::size_t nblocks) noexcept
    -> std::pair<std::size_t, std::size_t>
{
  const std::size_t first = std::min<std::size_t>(stg.first_block, nblocks);
  const std::size_t last = (stg.count_block == std::dynamic_extent)
      ? nblocks
      : first + std::min<std::size_t>(stg.count_block, nblocks - first);
  return {first, last};
}

/// Helper: format a SingleId for error messages.
[[nodiscard]] auto format_single_id(const SingleId& sid) -> std::string
{
  return std::visit(
      [](const auto& val) -> std::string
      {
        if constexpr (std::is_same_v<std::decay_t<decltype(val)>, Uid>) {
          return std::format("uid={}", val);
        } else {
          return std::format("name=\"{}\"", val);
        }
      },
      sid);
}

/// O(1) membership over an element array's uids and names.  Built once per
/// array (see `IdIndexCache`) so referential-integrity validation runs in
/// O(elements) instead of O(elements × targets): on a large system
/// (case3375wp, 3375 buses) the old per-reference linear scan of `bus_array`
/// via `std::ranges::any_of` was ~9% of LP-build wall time, all on the
/// single-threaded load path.
struct ElementIdIndex
{
  std::unordered_set<Uid> uids;
  // Views into the array elements' `name` strings; the array outlives the
  // index (both are call-scoped in `check_referential_integrity`).
  std::unordered_set<std::string_view> names;

  template<typename Elem>
  explicit ElementIdIndex(const Array<Elem>& arr)
  {
    uids.reserve(arr.size());
    names.reserve(arr.size());
    for (const auto& e : arr) {
      uids.insert(e.uid);
      names.insert(std::string_view {e.name});
    }
  }

  /// True iff `sid` (a uid- or name-form reference) matches an element.
  [[nodiscard]] auto contains(const SingleId& sid) const -> bool
  {
    return std::visit(
        [this](const auto& val) -> bool
        {
          if constexpr (std::is_same_v<std::decay_t<decltype(val)>, Uid>) {
            return uids.contains(val);
          } else {
            return names.contains(std::string_view {val});
          }
        },
        sid);
  }
};

/// Lazily builds and memoises one `ElementIdIndex` per target array, keyed by
/// the array's address.  Scoped to a single `check_referential_integrity`
/// call, so the addresses are stable and never reused across `System`s.
class IdIndexCache
{
public:
  template<typename Elem>
  [[nodiscard]] auto index_for(const Array<Elem>& arr) -> const ElementIdIndex&
  {
    const auto* key = static_cast<const void*>(&arr);
    if (const auto it = m_indices_.find(key); it != m_indices_.end()) {
      return it->second;
    }
    return m_indices_.emplace(key, ElementIdIndex {arr}).first->second;
  }

private:
  std::unordered_map<const void*, ElementIdIndex> m_indices_;
};

/// Check whether a SingleId names a synthetic ``<battery>_gen`` discharge
/// generator that ``System::expand_batteries`` will materialise at LP-build
/// time (it is absent from ``generator_array`` during pre-build validation).
/// Only name-form ids can match; uid-form ids never name a synthetic gen.
[[nodiscard]] inline auto synthetic_battery_member_exists(
    const SingleId& sid,
    const Array<Battery>& batteries,
    std::string_view suffix) -> bool
{
  return std::visit(
      [&batteries, suffix](const auto& val) -> bool
      {
        if constexpr (std::is_same_v<std::decay_t<decltype(val)>, Uid>) {
          return false;
        } else {
          const std::string_view name {val};
          if (!name.ends_with(suffix)) {
            return false;
          }
          const auto base = name.substr(0, name.size() - suffix.size());
          return std::ranges::any_of(
              batteries, [&base](const auto& b) { return b.name == base; });
        }
      },
      sid);
}

[[nodiscard]] inline auto synthetic_battery_gen_exists(
    const SingleId& sid, const Array<Battery>& batteries) -> bool
{
  return synthetic_battery_member_exists(sid, batteries, "_gen");
}

/// `check_referential_integrity` partitions: generators, demands, lines,
/// the rest; `kAllRefParts` runs them all (the serial order).
inline constexpr std::size_t kRefParts = 4;
inline constexpr std::size_t kAllRefParts = kRefParts;

/// Validate referential integrity of all components.
void check_referential_integrity(ValidationResult& result,
                                 const System& sys,
                                 std::size_t part = kAllRefParts)
{
  // One O(1) membership index per target array, built on first use, so the
  // checks below run in O(elements) instead of O(elements × targets).  The
  // generic lambda keeps `check_ref` call sites identical to the former free
  // function that linearly scanned `arr` per reference.
  IdIndexCache cache;
  const auto check_ref = [&cache](ValidationResult& res,
                                  const SingleId& sid,
                                  const auto& arr,
                                  std::string_view owner_kind,
                                  std::string_view owner_name,
                                  std::string_view field_name,
                                  std::string_view target_kind)
  {
    if (!cache.index_for(arr).contains(sid)) {
      res.errors.push_back(
          std::format("{} '{}': {} references non-existent {} ({})",
                      owner_kind,
                      owner_name,
                      field_name,
                      target_kind,
                      format_single_id(sid)));
    }
  };

  // Partitions (see `kRefParts`): 0 generators, 1 demands, 2 lines,
  // 3 every other reference.  Each part has its own index cache.
  const auto in_part = [part](std::size_t k)
  { return part == kAllRefParts || part == k; };

  // Generator.bus -> Bus
  for (const auto& gen : in_part(0) ? std::span {sys.generator_array}
                                    : std::span<const Generator> {})
  {
    check_ref(
        result, gen.bus, sys.bus_array, "Generator", gen.name, "bus", "Bus");
  }

  // Demand.bus -> Bus
  for (const auto& dem :
       in_part(1) ? std::span {sys.demand_array} : std::span<const Demand> {})
  {
    check_ref(result, dem.bus, sys.bus_array, "Demand", dem.name, "bus", "Bus");
  }

  // Line.bus_a, Line.bus_b -> Bus
  for (const auto& line :
       in_part(2) ? std::span {sys.line_array} : std::span<const Line> {})
  {
    check_ref(
        result, line.bus_a, sys.bus_array, "Line", line.name, "bus_a", "Bus");
    check_ref(
        result, line.bus_b, sys.bus_array, "Line", line.name, "bus_b", "Bus");
    if (line.kvl_big_m.has_value() && *line.kvl_big_m <= 0.0) {
      result.errors.push_back(std::format(
          "Line '{}': kvl_big_m must be > 0 when set (got {}); it bounds "
          "|θ_a − θ_b| across the unbuilt candidate line",
          line.name,
          *line.kvl_big_m));
    }
  }

  if (!in_part(3)) {
    return;
  }

  // Turbine.waterway -> Waterway, Turbine.flow -> Flow (alternative),
  // Turbine.generator -> Generator (all paths require generator).
  //
  // Critical invariant: a turbine MUST carry an electrical generator
  // and MUST connect to either a waterway or a flow.  Without the
  // generator there is no MW output to dispatch; without a waterway
  // or flow there is no water volume to convert.  Either omission
  // produces a silently-broken LP — `TurbineLP::add_to_lp` logs
  // a `WARN` and returns false, leaving the model with a registered
  // turbine that contributes no constraints or columns.  Promote
  // both omissions to errors at the validation gate so the user
  // sees the problem before the solver burns CPU on a degenerate
  // LP.
  for (const auto& turb : sys.turbine_array) {
    if (turb.waterway.has_value()) {
      check_ref(result,
                turb.waterway.value(),
                sys.waterway_array,
                "Turbine",
                turb.name,
                "waterway",
                "Waterway");
    }
    if (turb.flow.has_value()) {
      check_ref(result,
                turb.flow.value(),
                sys.flow_array,
                "Turbine",
                turb.name,
                "flow",
                "Flow");
    }
    // Built-in waterway mode: the turbine carries its own flow arc
    // between junction_a and (optionally) junction_b.  junction_a is the
    // intake; junction_b, when present, is the downstream junction —
    // unset means the turbined flow drains out of the system.
    if (turb.junction_a.has_value()) {
      check_ref(result,
                turb.junction_a.value(),
                sys.junction_array,
                "Turbine",
                turb.name,
                "junction_a",
                "Junction");
    }
    if (turb.junction_b.has_value()) {
      check_ref(result,
                turb.junction_b.value(),
                sys.junction_array,
                "Turbine",
                turb.name,
                "junction_b",
                "Junction");
    }
    if (!turb.waterway.has_value() && !turb.flow.has_value()
        && !turb.junction_a.has_value())
    {
      result.errors.push_back(std::format(
          "Turbine '{}' has none of waterway, flow or junction_a set "
          "(at least one is required to drive the water-to-power conversion)",
          turb.name));
    }
    check_ref(result,
              turb.generator,
              sys.generator_array,
              "Turbine",
              turb.name,
              "generator",
              "Generator");
  }

  // Pump.waterway -> Waterway, Pump.demand -> Demand
  for (const auto& pump : sys.pump_array) {
    check_ref(result,
              pump.waterway,
              sys.waterway_array,
              "Pump",
              pump.name,
              "waterway",
              "Waterway");
    check_ref(result,
              pump.demand,
              sys.demand_array,
              "Pump",
              pump.name,
              "demand",
              "Demand");
  }

  // Flow.junction -> Junction (optional in flow-turbine mode)
  for (const auto& flow : sys.flow_array) {
    if (flow.junction.has_value()) {
      check_ref(result,
                flow.junction.value(),
                sys.junction_array,
                "Flow",
                flow.name,
                "junction",
                "Junction");
    }
  }

  // Waterway.junction_a -> Junction (required), .junction_b -> Junction
  // (OPTIONAL: unset means outflow / drain mode — the flow leaves the
  // system at junction_a, no downstream credit).
  for (const auto& ww : sys.waterway_array) {
    check_ref(result,
              ww.junction_a,
              sys.junction_array,
              "Waterway",
              ww.name,
              "junction_a",
              "Junction");
    if (ww.junction_b.has_value()) {
      check_ref(result,
                ww.junction_b.value(),
                sys.junction_array,
                "Waterway",
                ww.name,
                "junction_b",
                "Junction");
    }
    if (auto err = water_travel_error(ww); !err.empty()) {
      result.errors.push_back(std::move(err));
    }
  }

  // Water travel time on the other water links: Turbine built-in
  // outlet, Reservoir spill, FlowRight return / bypass.
  for (const auto& tur : sys.turbine_array) {
    if (auto err = water_travel_error(tur); !err.empty()) {
      result.errors.push_back(std::move(err));
    }
    // Regulation pond: regulation_volume vs regulation_hours × capacity.
    if (const auto vol = regulation_pond_volume(tur); !vol) {
      result.errors.push_back(vol.error());
    }
  }
  for (const auto& rsv : sys.reservoir_array) {
    if (auto err =
            water_travel_error(std::format("Reservoir '{}' spill", rsv.name),
                               rsv.spill_water_travel());
        !err.empty())
    {
      result.errors.push_back(std::move(err));
    }
  }
  for (const auto& fr : sys.flow_right_array) {
    if (auto err = water_travel_error(fr); !err.empty()) {
      result.errors.push_back(std::move(err));
    }
  }

  // Converter.battery -> Battery, generator -> Generator, demand -> Demand
  for (const auto& conv : sys.converter_array) {
    check_ref(result,
              conv.battery,
              sys.battery_array,
              "Converter",
              conv.name,
              "battery",
              "Battery");
    check_ref(result,
              conv.generator,
              sys.generator_array,
              "Converter",
              conv.name,
              "generator",
              "Generator");
    check_ref(result,
              conv.demand,
              sys.demand_array,
              "Converter",
              conv.name,
              "demand",
              "Demand");
  }

  // Reservoir.junction -> Junction
  for (const auto& res : sys.reservoir_array) {
    check_ref(result,
              res.junction,
              sys.junction_array,
              "Reservoir",
              res.name,
              "junction",
              "Junction");
  }

  // Generator.fuel -> Fuel (optional FK)
  for (const auto& gen : sys.generator_array) {
    if (gen.fuel.has_value()) {
      check_ref(result,
                gen.fuel.value(),
                sys.fuel_array,
                "Generator",
                gen.name,
                "fuel",
                "Fuel");
    }
  }

  // Commitment.fuel was removed on 2026-05-20.  Fuel FK validation
  // for the dispatch-cost path now happens on Generator (see the
  // Generator.fuel branch above).

  // ── P0 referential checks added 2026-05-20 ────────────────────────
  //
  // All of the following elements have foreign-key fields that used to
  // be silently accepted at validation time and then either crashed at
  // LP-build (when the lookup throws) or — worse — emitted a
  // `SPDLOG_WARN` + `return false` from the *_lp.cpp ``add_to_lp``,
  // leaving a registered element that contributes no constraints or
  // columns to the LP.  Promote every such case to a hard validation
  // error so the user sees the broken model before the solver runs.
  // See the matching audit notes in `validate_planning - <element>` test
  // SUBCASEs.

  // EmissionSource: generator (optional), zone (required),
  // emission (required).  `emission_source_lp.cpp:79` used to
  // silently skip a source without a generator.
  for (const auto& src : sys.emission_source_array) {
    if (src.generator.has_value()) {
      check_ref(result,
                src.generator.value(),
                sys.generator_array,
                "EmissionSource",
                src.name,
                "generator",
                "Generator");
    }
    check_ref(result,
              src.zone,
              sys.emission_zone_array,
              "EmissionSource",
              src.name,
              "zone",
              "EmissionZone");
    check_ref(result,
              src.emission,
              sys.emission_array,
              "EmissionSource",
              src.name,
              "emission",
              "Emission");
  }

  // GeneratorProfile.generator -> Generator (required).
  for (const auto& gp : sys.generator_profile_array) {
    check_ref(result,
              gp.generator,
              sys.generator_array,
              "GeneratorProfile",
              gp.name,
              "generator",
              "Generator");
  }

  // DemandProfile.demand -> Demand (required).
  for (const auto& dp : sys.demand_profile_array) {
    check_ref(result,
              dp.demand,
              sys.demand_array,
              "DemandProfile",
              dp.name,
              "demand",
              "Demand");
  }

  // ReserveProvision.generator -> Generator (required).
  // `reserve_zones` is an array of `ReserveZone` ids/names — each
  // entry must resolve.
  for (const auto& rp : sys.reserve_provision_array) {
    // Accept both real generators and the synthetic ``<battery>_gen``
    // discharge generators created by ``expand_batteries`` (BESS reserve
    // provision from ``SSCC_Activation_BESS.csv`` targets these).
    // Exactly one source: a generator (or a battery, resolved to its
    // `<battery>_gen` by expand_batteries) or a capacitor bank.
    const int sources = (rp.generator.has_value() ? 1 : 0)
        + (rp.capacitor.has_value() ? 1 : 0)
        + (rp.battery.has_value() && !rp.generator.has_value() ? 1 : 0);
    if (sources != 1) {
      result.errors.push_back(std::format(
          "ReserveProvision '{}': needs exactly one of generator, battery "
          "or capacitor",
          rp.name));
    }
    if (rp.generator
        && !cache.index_for(sys.generator_array).contains(*rp.generator)
        && !synthetic_battery_gen_exists(*rp.generator, sys.battery_array))
    {
      result.errors.push_back(
          std::format("ReserveProvision '{}': generator references "
                      "non-existent Generator ({})",
                      rp.name,
                      format_single_id(*rp.generator)));
    }
    if (rp.capacitor) {
      check_ref(result,
                *rp.capacitor,
                sys.capacitor_array,
                "ReserveProvision",
                rp.name,
                "capacitor",
                "Capacitor");
    }
    if (rp.battery && !rp.generator) {
      check_ref(result,
                *rp.battery,
                sys.battery_array,
                "ReserveProvision",
                rp.name,
                "battery",
                "Battery");
    }
    for (const auto& rz_id : rp.reserve_zones) {
      check_ref(result,
                rz_id,
                sys.reserve_zone_array,
                "ReserveProvision",
                rp.name,
                "reserve_zones",
                "ReserveZone");
    }
  }

  // ReserveZone dynamic-requirement references (planes mode).  The
  // contingency sets accept the synthetic ``<battery>_gen`` /
  // ``<battery>_dem`` elements created by ``expand_batteries``.
  for (const auto& rz : sys.reserve_zone_array) {
    const auto check_unit = [&](const SingleId& sid,
                                const auto& arr,
                                std::string_view suffix,
                                std::string_view field,
                                std::string_view target)
    {
      if (!cache.index_for(arr).contains(sid)
          && !synthetic_battery_member_exists(sid, sys.battery_array, suffix))
      {
        result.errors.push_back(
            std::format("ReserveZone '{}': {} references non-existent {} ({})",
                        rz.name,
                        field,
                        target,
                        format_single_id(sid)));
      }
    };
    for (const auto& sid : rz.contingency_generators) {
      check_unit(sid,
                 sys.generator_array,
                 "_gen",
                 "contingency_generators",
                 "Generator");
    }
    for (const auto& sid : rz.contingency_demands) {
      check_unit(
          sid, sys.demand_array, "_dem", "contingency_demands", "Demand");
    }
    for (const auto& sid : rz.demands) {
      check_unit(sid, sys.demand_array, "_dem", "demands", "Demand");
    }
    for (const auto& sid : rz.flow_lines) {
      check_ref(result,
                sid,
                sys.line_array,
                "ReserveZone",
                rz.name,
                "flow_lines",
                "Line");
    }
    for (const auto* groups : {&rz.urcontingencies, &rz.drcontingencies}) {
      for (const auto& cg : *groups) {
        for (const auto& sid : cg.generators) {
          check_unit(sid,
                     sys.generator_array,
                     "_gen",
                     "contingency generators",
                     "Generator");
        }
        for (const auto& sid : cg.demands) {
          check_unit(
              sid, sys.demand_array, "_dem", "contingency demands", "Demand");
        }
        for (const auto& sid : cg.lines) {
          check_ref(result,
                    sid,
                    sys.line_array,
                    "ReserveZone",
                    rz.name,
                    "contingency lines",
                    "Line");
        }
      }
    }
    if (const auto& iz = rz.inertia_zone; iz.has_value()) {
      check_ref(result,
                iz.value(),
                sys.inertia_zone_array,
                "ReserveZone",
                rz.name,
                "inertia_zone",
                "InertiaZone");
    }
    if (const auto sense = rz.requirement_sense.value_or("ge");
        sense != "ge" && sense != "eq")
    {
      result.errors.push_back(
          std::format("ReserveZone '{}': requirement_sense '{}' must be 'ge' "
                      "or 'eq'",
                      rz.name,
                      sense));
    }
    if (const auto load_term = rz.load_term.value_or("exogenous");
        load_term != "exogenous" && load_term != "endogenous_generation")
    {
      result.errors.push_back(
          std::format("ReserveZone '{}': load_term '{}' must be 'exogenous' or "
                      "'endogenous_generation'",
                      rz.name,
                      load_term));
    }
  }

  // InertiaZone.requirement_credits[].generators -> Generator.
  for (const auto& iz : sys.inertia_zone_array) {
    for (const auto& cr : iz.requirement_credits) {
      for (const auto& sid : cr.generators) {
        check_ref(result,
                  sid,
                  sys.generator_array,
                  "InertiaZone",
                  iz.name,
                  "requirement_credits generators",
                  "Generator");
      }
    }
  }

  // InertiaProvision.generator -> Generator (required).
  // `inertia_zones` is the analogous array reference.
  for (const auto& ip : sys.inertia_provision_array) {
    check_ref(result,
              ip.generator,
              sys.generator_array,
              "InertiaProvision",
              ip.name,
              "generator",
              "Generator");
    for (const auto& iz_id : ip.inertia_zones) {
      check_ref(result,
                iz_id,
                sys.inertia_zone_array,
                "InertiaProvision",
                ip.name,
                "inertia_zones",
                "InertiaZone");
    }
  }

  // SimpleCommitment.generator -> Generator (required).
  for (const auto& sc : sys.simple_commitment_array) {
    check_ref(result,
              sc.generator,
              sys.generator_array,
              "SimpleCommitment",
              sc.name,
              "generator",
              "Generator");
  }

  // LineCommitment.line -> Line (required FK), plus per-row sanity
  // checks introduced by issue #509 §"Validation".  The presence of a
  // LineCommitment row makes the referenced Line a switching candidate,
  // so an unresolved FK silently leaves the LP without OTS on that
  // line — exactly the asymmetry we want to surface as a hard error.
  for (const auto& lc : sys.line_commitment_array) {
    check_ref(result,
              lc.line,
              sys.line_array,
              "LineCommitment",
              lc.name,
              "line",
              "Line");

    if (lc.kvl_big_m.has_value() && lc.kvl_big_m.value() <= 0.0) {
      result.errors.push_back(std::format(
          "LineCommitment '{}': kvl_big_m must be > 0 when set (got {}); "
          "a non-positive big-M makes the KVL disjunction unbounded "
          "and the LP-relaxation trivially feasible (issue #509)",
          lc.name,
          lc.kvl_big_m.value()));
    }

    if (lc.initial_status.has_value()) {
      const auto v = lc.initial_status.value();
      if (v != 0.0 && v != 1.0) {
        result.errors.push_back(std::format(
            "LineCommitment '{}': initial_status must be 0 or 1 (got {})",
            lc.name,
            v));
      }
    }
  }

  // ReservoirProductionFactor.turbine -> Turbine,
  //                         .reservoir -> Reservoir (both required).
  // The production-factor row drives the water-to-MW LP coefficient;
  // either invalid FK silently breaks SDDP dispatch.
  for (const auto& rpf : sys.reservoir_production_factor_array) {
    check_ref(result,
              rpf.turbine,
              sys.turbine_array,
              "ReservoirProductionFactor",
              rpf.name,
              "turbine",
              "Turbine");
    check_ref(result,
              rpf.reservoir,
              sys.reservoir_array,
              "ReservoirProductionFactor",
              rpf.name,
              "reservoir",
              "Reservoir");
  }

  // ReservoirSeepage.waterway -> Waterway, .reservoir -> Reservoir
  // (both required).  Seepage flow + reservoir-balance row depend on
  // both FKs resolving.
  for (const auto& seep : sys.reservoir_seepage_array) {
    check_ref(result,
              seep.waterway,
              sys.waterway_array,
              "ReservoirSeepage",
              seep.name,
              "waterway",
              "Waterway");
    check_ref(result,
              seep.reservoir,
              sys.reservoir_array,
              "ReservoirSeepage",
              seep.name,
              "reservoir",
              "Reservoir");
  }

  // ── P1 referential checks added 2026-05-20 ────────────────────────
  //
  // Optional FKs that should still be VALIDATED when set.  Today an
  // invalid `bus` or `reservoir` uid on these structs just silently
  // produces a wrong dispatch because the lookup gates the
  // corresponding LP branch on `has_value()` but never on lookup
  // success.

  // Battery.bus -> Bus (optional FK).  When set, `System::expand_batteries()`
  // auto-generates the discharge Generator + charge Demand + Converter
  // wired to this bus.  Invalid uid here leaves the expansion silently
  // wired to a non-existent bus.
  // Battery.source_generator -> Generator (optional FK).  When set,
  // `expand_batteries()` creates an internal bus and re-routes the
  // source generator to it.  Invalid uid → wrong internal-bus wiring.
  for (const auto& bat : sys.battery_array) {
    if (bat.bus.has_value()) {
      check_ref(result,
                bat.bus.value(),
                sys.bus_array,
                "Battery",
                bat.name,
                "bus",
                "Bus");
    }
    if (bat.source_generator.has_value()) {
      check_ref(result,
                bat.source_generator.value(),
                sys.generator_array,
                "Battery",
                bat.name,
                "source_generator",
                "Generator");
    }
  }

  // VolumeRight.reservoir -> Reservoir (optional FK, consumptive source).
  // VolumeRight.right_reservoir -> VolumeRight (optional FK, hierarchical
  // parent / child volume balance).  Each branch in `volume_right_lp.cpp`
  // gates on `has_value()` but never on lookup success; invalid uid =
  // silent contribution to wrong reservoir or wrong parent right.
  for (const auto& vr : sys.volume_right_array) {
    if (vr.reservoir.has_value()) {
      check_ref(result,
                vr.reservoir.value(),
                sys.reservoir_array,
                "VolumeRight",
                vr.name,
                "reservoir",
                "Reservoir");
    }
    if (vr.right_reservoir.has_value()) {
      check_ref(result,
                vr.right_reservoir.value(),
                sys.volume_right_array,
                "VolumeRight",
                vr.name,
                "right_reservoir",
                "VolumeRight");
    }
  }

  // ReservoirDischargeLimit: the flow source is exactly one of ``waterway``
  // (classic Waterway flow column) or ``turbine`` (built-in waterway turbine
  // owning its own flow column).  The discharge-limit piecewise row binds
  // that flow to the reservoir's volume state, so neither set is meaningless
  // and both set is ambiguous — flag both omissions.
  for (const auto& rdl : sys.reservoir_discharge_limit_array) {
    if (rdl.waterway.has_value()) {
      check_ref(result,
                rdl.waterway.value(),
                sys.waterway_array,
                "ReservoirDischargeLimit",
                rdl.name,
                "waterway",
                "Waterway");
    }
    if (rdl.turbine.has_value()) {
      check_ref(result,
                rdl.turbine.value(),
                sys.turbine_array,
                "ReservoirDischargeLimit",
                rdl.name,
                "turbine",
                "Turbine");
    }
    const auto scope = rdl.applies_to
        ? enum_from_name<DischargeLimitScope>(*rdl.applies_to)
        : std::optional {DischargeLimitScope::turbine};
    if (!scope) {
      result.errors.push_back(std::format(
          "ReservoirDischargeLimit '{}': applies_to '{}' must be 'turbine' "
          "or 'net_drawdown'",
          rdl.name,
          *rdl.applies_to));
    }
    const bool net_drawdown = scope == DischargeLimitScope::net_drawdown;
    if (!net_drawdown && !rdl.waterway.has_value() && !rdl.turbine.has_value())
    {
      result.errors.push_back(std::format(
          "ReservoirDischargeLimit '{}' has neither a waterway nor a turbine "
          "reference set (exactly one is required to bind the flow column)",
          rdl.name));
    } else if (rdl.waterway.has_value() && rdl.turbine.has_value()) {
      result.errors.push_back(std::format(
          "ReservoirDischargeLimit '{}' has both waterway and turbine set — "
          "exactly one is required",
          rdl.name));
    }
    check_ref(result,
              rdl.reservoir,
              sys.reservoir_array,
              "ReservoirDischargeLimit",
              rdl.name,
              "reservoir",
              "Reservoir");
  }
}

/// Validate fuel/heat-rate schema rules: mutual exclusion (scalar vs
/// piecewise), shape consistency (pmax_segments and heat_rate_segments
/// must have equal length), and strict-increasing convexity on the
/// piecewise slopes (so the LP picks the cheapest segment first by
/// construction — see `GeneratorAttrs::heat_rate_segments` docstring).
/// Every value a (stage, block) real schedule can take, when it is given
/// inline (scalar or nested array); a file-backed schedule yields nothing.
[[nodiscard]] std::vector<double> inline_values(const OptTBRealFieldSched& f)
{
  std::vector<double> out;
  if (!f.has_value()) {
    return out;
  }
  if (const auto* r = std::get_if<Real>(&*f)) {
    out.push_back(*r);
  } else if (const auto* v = std::get_if<std::vector<std::vector<Real>>>(&*f)) {
    for (const auto& row : *v) {
      out.insert(out.end(), row.begin(), row.end());
    }
  }
  return out;
}

/// True when the schedule is set and not identically 0 (a file-backed
/// schedule counts as non-zero).
[[nodiscard]] bool nonzero_sched(const OptTBRealFieldSched& f)
{
  if (!f.has_value()) {
    return false;
  }
  if (std::holds_alternative<FileSched>(*f)) {
    return true;
  }
  return std::ranges::any_of(inline_values(f),
                             [](double x) { return x != 0.0; });
}

/// ReserveZone plane-based requirements:
///  - support: a plane term whose support is missing (inertia_coef with no
///    inertia source, contingency_coef with no candidate, flow_coef with
///    no flow_lines) would silently vanish — an error under
///    constraint_mode strict / debug, a warning otherwise;
///  - contingency_coef must be ≥ 0;
///  - `requirement_sense: "eq"` with planes: R absorbs any excess, so a
///    surplus cost has no effect (the column is not built) — warning;
///  - dispatch coupling (`model_options.reserve_coupling`).
/// Contradictory storage flags: `daily_cycle` (the level closes within
/// each stage / typical period, not a state) and `use_state_variable`
/// (the level is carried across stages / phases) cannot both hold; the
/// LP applies `daily_cycle` (StorageLP: `daily_cycle ? false :
/// use_state_variable`), so the state request is silently void.  Both
/// explicit: error.  An explicit state against the default daily_cycle
/// (Battery): warn, so a Battery meant as a state storage (pumped
/// hydro, long-duration BESS) sets daily_cycle = false.  An explicit
/// daily_cycle with the class-default state is no contradiction.
void check_storage_cycle_flags(ValidationResult& result,
                               const Planning& planning)
{
  const auto check =
      [&](std::string_view cls, const auto& arr, StorageStateDefaults dflt)
  {
    for (const auto& st : arr) {
      // An explicit `use_state_variable = true` with an explicit cyclic
      // closure is a contradiction in the data, not a default: error.
      if (st.daily_cycle.value_or(false)
          && st.use_state_variable.value_or(false))
      {
        result.errors.push_back(std::format(
            "{} '{}': daily_cycle = true and use_state_variable = true "
            "contradict — a cyclic storage closes its level per stage / "
            "period and carries no state; set use_state_variable = false "
            "(or daily_cycle = false for a state storage)",
            cls,
            st.name));
        continue;
      }
      // A state requested explicitly against a default daily_cycle (the
      // Battery default): warn.  Both defaults never contradict, and an
      // explicit daily_cycle with the class-default state is no request
      // for a state: the cycle applies, nothing to warn.
      if (st.daily_cycle.value_or(dflt.daily_cycle)
          && st.use_state_variable.value_or(false))
      {
        result.warnings.push_back(std::format(
            "{} '{}': daily_cycle = true{} and use_state_variable = true "
            "contradict — the storage is cyclic (closes its level per "
            "stage / period, not a state) and use_state_variable has no "
            "effect; set daily_cycle = false for a state storage",
            cls,
            st.name,
            st.daily_cycle ? "" : " (default)"));
      }
    }
  };
  const auto& sys = planning.system;
  check("Battery", sys.battery_array, storage_state_defaults::battery);
  check("Reservoir", sys.reservoir_array, storage_state_defaults::reservoir);
  // `cycle_window` closes the level inside a closing stage: it needs a
  // storage without a state variable (error when the state is explicit,
  // warning when it is the default, since the window is then void).
  const auto check_window =
      [&](std::string_view cls, const auto& arr, StorageStateDefaults dflt)
  {
    for (const auto& st : arr) {
      if (st.cycle_window.value_or(0.0) <= 0.0) {
        continue;
      }
      const bool daily = st.daily_cycle.value_or(dflt.daily_cycle);
      if (daily) {
        continue;  // daily_cycle has no state: the window applies
      }
      if (st.use_state_variable.value_or(false)) {
        result.errors.push_back(std::format(
            "{} '{}': cycle_window = {} h and use_state_variable = true "
            "contradict — the window closes the level, a state storage "
            "carries it; set use_state_variable = false",
            cls,
            st.name,
            *st.cycle_window));
      } else if (st.use_state_variable.value_or(dflt.use_state_variable)) {
        result.warnings.push_back(std::format(
            "{} '{}': cycle_window = {} h and the default "
            "use_state_variable = true contradict — the window has no "
            "effect on a state storage; set use_state_variable = false",
            cls,
            st.name,
            *st.cycle_window));
      }
    }
  };
  check_window("Battery", sys.battery_array, storage_state_defaults::battery);
  check_window(
      "Reservoir", sys.reservoir_array, storage_state_defaults::reservoir);
  check("ThermalStorage",
        sys.thermal_storage_array,
        storage_state_defaults::thermal_storage);
  check("HydrogenStorage",
        sys.hydrogen_storage_array,
        storage_state_defaults::hydrogen_storage);
  check("AmmoniaStorage",
        sys.ammonia_storage_array,
        storage_state_defaults::ammonia_storage);
  check("CommodityStorage",
        sys.commodity_storage_array,
        storage_state_defaults::commodity_storage);
  check("AllowancePool",
        sys.allowance_pool_array,
        storage_state_defaults::allowance_pool);
}

/// `cycle_close` of Battery / Reservoir: the names must be valid
/// (error); a value on a storage with a state variable has no effect, and
/// a relaxed close (`le` / `none`) on the first stage of a later phase
/// acts on a free start level (unless the previous stage is `none`,
/// which carries its end level into the phase), so the storage may
/// start full and create energy (warnings).
void check_storage_cycle_close(ValidationResult& result,
                               const Planning& planning)
{
  const auto& sim = planning.simulation;
  // Active stages in order; true for the first stage of a phase other
  // than the first (its start level is free without a state variable).
  std::vector<bool> later_phase_start;
  {
    std::vector<bool> starts(sim.stage_array.size(), false);
    bool first = true;
    for (const auto& ph : sim.phase_array) {
      if (!ph.is_active()) {
        continue;
      }
      if (!first && ph.first_stage < starts.size()) {
        starts[ph.first_stage] = true;
      }
      first = false;
    }
    for (std::size_t i = 0; i < sim.stage_array.size(); ++i) {
      if (sim.stage_array[i].is_active()) {
        later_phase_start.push_back(starts[i]);
      }
    }
  }
  const auto& first_phase = later_phase_start;  // active-stage count
  const auto check =
      [&](std::string_view cls, const auto& arr, StorageStateDefaults dflt)
  {
    for (const auto& st : arr) {
      if (!st.cycle_close) {
        continue;
      }
      if (const auto bad = first_invalid_cycle_close(st.cycle_close);
          !bad.empty())
      {
        result.errors.push_back(
            std::format("{} '{}': invalid cycle_close '{}' (expected: "
                        "equal, le, none)",
                        cls,
                        st.name,
                        bad));
        continue;
      }
      if (const auto* per_stage =
              std::get_if<std::vector<Name>>(&*st.cycle_close);
          per_stage != nullptr && per_stage->size() > first_phase.size())
      {
        result.warnings.push_back(std::format(
            "{} '{}': cycle_close has {} entries for {} active stage(s); "
            "the extra entries are ignored",
            cls,
            st.name,
            per_stage->size(),
            first_phase.size()));
      }
      if (storage_carries_state(st, dflt)) {
        result.warnings.push_back(std::format(
            "{} '{}': cycle_close has no effect on a storage with a state "
            "variable (no close row); it applies with daily_cycle = true "
            "or use_state_variable = false",
            cls,
            st.name));
        continue;
      }
      for (std::size_t t = 1; t < later_phase_start.size(); ++t) {
        const auto mode = cycle_close_at(st.cycle_close, t);
        if (later_phase_start[t] && mode && *mode != CycleClose::equal
            && cycle_close_at(st.cycle_close, t - 1) != CycleClose::none)
        {
          result.warnings.push_back(std::format(
              "{} '{}': cycle_close '{}' at active stage {} (first stage of "
              "a later phase): the start level there is free (no state "
              "variable, previous stage not 'none'), so a relaxed close "
              "lets the storage start full and discharge energy it never "
              "stored",
              cls,
              st.name,
              enum_name(*mode),
              t));
          break;
        }
      }
    }
  };
  check("Battery",
        planning.system.battery_array,
        storage_state_defaults::battery);
  check("Reservoir",
        planning.system.reservoir_array,
        storage_state_defaults::reservoir);
}

/// `model_options.periodic_storage`: guard rails for the periodic-stage
/// storage rules (see ModelOptions::periodic_storage).
void check_periodic_storage(ValidationResult& result, const Planning& planning)
{
  if (!planning.options.model_options.periodic_storage.value_or(
          PlanningOptionsLP::default_periodic_storage))
  {
    return;
  }
  const auto& stages = planning.simulation.stage_array;
  if (std::ranges::none_of(stages,
                           [](const Stage& st) { return st.is_periodic(); }))
  {
    result.warnings.emplace_back(
        "model_options.periodic_storage = true has no effect: no stage is "
        "periodic (set Stage.period_hours, sampling = \"point\" or "
        "periodic = true)");
    return;
  }
  // daily_cycle batteries on periodic stages: the start level of every
  // periodic stage is free (the period wraps), so `eini` / `efin` do not
  // apply there.
  for (const auto& bat : planning.system.battery_array) {
    if (bat.daily_cycle.value_or(true) && (bat.eini || bat.efin)) {
      result.warnings.push_back(std::format(
          "Battery '{}': daily_cycle on periodic stages with "
          "periodic_storage — the start level of each typical period is "
          "free, eini / efin are ignored there",
          bat.name));
    }
  }
}

/// `model_options.prev_stage_link` must name a `PrevStageLink` value.
void check_prev_stage_link(ValidationResult& result, const Planning& planning)
{
  const auto& link = planning.options.model_options.prev_stage_link;
  if (link && !enum_from_name<PrevStageLink>(*link)) {
    result.errors.push_back(std::format(
        "model_options.prev_stage_link '{}' must be 'stage', 'none', "
        "'period' or 'phase'",
        *link));
  }
}

void check_reserve_planes(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto cmode =
      planning.options.constraint_mode.value_or(ConstraintMode::strict);
  const bool strict = cmode != ConstraintMode::normal;
  const auto coupling =
      planning.options.model_options.reserve_coupling.value_or(
          PlanningOptionsLP::default_reserve_coupling);
  if (coupling != "warn" && coupling != "error" && coupling != "off") {
    result.errors.push_back(
        std::format("model_options.reserve_coupling '{}' must be 'warn', "
                    "'error' or 'off'",
                    coupling));
  }
  const auto support_issue = [&](std::string msg)
  {
    msg += strict ? " (constraint_mode=strict; the term would be dropped)"
                  : " — the term is dropped (constraint_mode=normal)";
    (strict ? result.errors : result.warnings).push_back(std::move(msg));
  };

  for (const auto& rz : sys.reserve_zone_array) {
    if (!rz.has_dynamic_requirement()) {
      continue;
    }
    const auto any_plane = [&](auto member)
    {
      const auto in = [&](const auto& planes)
      {
        return std::ranges::any_of(planes,
                                   [&](const ReserveRequirementPlane& p)
                                   { return nonzero_sched(p.*member); });
      };
      return in(rz.urreq_planes) || in(rz.drreq_planes);
    };

    // ── Support ─────────────────────────────────────────────────────
    const auto inertia_term = rz.inertia_term.value_or("commitment");
    const bool exo_given =
        inertia_term == "exogenous" && rz.system_inertia.has_value();
    if (any_plane(&ReserveRequirementPlane::inertia_coef) && !exo_given) {
      bool has_provision = false;
      if (rz.inertia_zone.has_value()) {
        for (const auto& ip : sys.inertia_provision_array) {
          for (const auto& z : ip.inertia_zones) {
            const auto matches = [&](const auto& a, const auto& b)
            {
              if (a.index() == b.index()) {
                return a == b;
              }
              return true;  // name vs uid: resolved later, assume present
            };
            if (matches(z, *rz.inertia_zone)) {
              has_provision = true;
            }
          }
        }
      }
      if (!has_provision) {
        support_issue(std::format(
            "ReserveZone '{}': a requirement plane sets inertia_coef but the "
            "zone has no inertia source ({})",
            rz.name,
            rz.inertia_zone.has_value()
                ? "its inertia_zone has no InertiaProvision"
                : "no inertia_zone, and no system_inertia with "
                  "inertia_term 'exogenous'"));
      }
    }
    const auto any_dir =
        [&](const Array<ReserveRequirementPlane>& planes, auto member)
    {
      return std::ranges::any_of(planes,
                                 [&](const ReserveRequirementPlane& p)
                                 { return nonzero_sched(p.*member); });
    };
    if (any_dir(rz.urreq_planes, &ReserveRequirementPlane::contingency_coef)
        && rz.contingency_generators.empty() && rz.urcontingencies.empty())
    {
      support_issue(std::format(
          "ReserveZone '{}': an up-requirement plane sets contingency_coef "
          "but there is no up contingency candidate "
          "(contingency_generators / urcontingencies)",
          rz.name));
    }
    if (any_dir(rz.drreq_planes, &ReserveRequirementPlane::contingency_coef)
        && rz.contingency_demands.empty() && rz.drcontingencies.empty())
    {
      support_issue(std::format(
          "ReserveZone '{}': a down-requirement plane sets contingency_coef "
          "but there is no down contingency candidate "
          "(contingency_demands / drcontingencies)",
          rz.name));
    }
    if (any_plane(&ReserveRequirementPlane::flow_coef) && rz.flow_lines.empty())
    {
      support_issue(std::format(
          "ReserveZone '{}': a requirement plane sets flow_coef but the zone "
          "lists no flow_lines",
          rz.name));
    }

    // ── contingency_coef ≥ 0 ────────────────────────────────────────
    for (const auto* planes : {&rz.urreq_planes, &rz.drreq_planes}) {
      for (const auto& p : *planes) {
        const auto vals = inline_values(p.contingency_coef);
        if (std::ranges::any_of(vals, [](double x) { return x < 0.0; })) {
          result.errors.push_back(std::format(
              "ReserveZone '{}': contingency_coef must be >= 0 (a negative "
              "coefficient turns the largest unit into a requirement "
              "credit)",
              rz.name));
        }
      }
    }

    // ── eq sense with planes ────────────────────────────────────────
    if (rz.requirement_sense.value_or("ge") == "eq"
        && (rz.ursurplus_cost.has_value() || rz.drsurplus_cost.has_value()))
    {
      result.warnings.push_back(std::format(
          "ReserveZone '{}': requirement_sense 'eq' with requirement planes: "
          "the requirement R is a free column above its planes and absorbs "
          "any excess provision, so ursurplus_cost / drsurplus_cost has no "
          "effect (no surplus column is built)",
          rz.name));
    }

    // ── Dispatch coupling ───────────────────────────────────────────
    if (coupling == "off") {
      continue;
    }
    std::vector<std::string> channels;
    if (rz.load_term.value_or("exogenous") == "endogenous_generation"
        && any_plane(&ReserveRequirementPlane::demand_coef))
    {
      channels.emplace_back(
          "load_term 'endogenous_generation' (D = Σ generation)");
    }
    if (any_plane(&ReserveRequirementPlane::flow_coef)
        && !rz.flow_lines.empty())
    {
      channels.emplace_back("flow_coef on flow_lines (corridor flow)");
    }
    if (inertia_term == "endogenous"
        && any_plane(&ReserveRequirementPlane::inertia_coef))
    {
      channels.emplace_back(
          "inertia_term 'endogenous' (I = Σ pf·r with r ≤ p)");
    }
    if (inertia_term == "commitment"
        && any_plane(&ReserveRequirementPlane::inertia_coef)
        && (std::ranges::any_of(sys.commitment_array,
                                [](const Commitment& c)
                                { return c.relax.value_or(false); })
            || std::ranges::any_of(sys.simple_commitment_array,
                                   [](const SimpleCommitment& c)
                                   { return c.relax.value_or(false); })))
    {
      channels.emplace_back(
          "inertia_term 'commitment' (the default) with a relaxed "
          "Commitment (u is continuous: pmin·u ≤ p earns I_c/pmin per MW; "
          "remedy: inertia_term \"exogenous\" with system_inertia, or an "
          "integer Commitment)");
    }
    const auto uses_cont =
        any_plane(&ReserveRequirementPlane::contingency_coef);
    if (uses_cont) {
      const bool line_cont = std::ranges::any_of(rz.urcontingencies,
                                                 [](const ReserveContingency& c)
                                                 { return !c.lines.empty(); })
          || std::ranges::any_of(rz.drcontingencies,
                                 [](const ReserveContingency& c)
                                 { return !c.lines.empty(); });
      if (line_cont) {
        channels.emplace_back("line contingencies (signed line flow)");
      }
      if (rz.contingency_includes_reserve.value_or(false)) {
        channels.emplace_back("contingency_includes_reserve (C ≥ a·(p + r))");
      }
    }
    if (channels.empty()) {
      continue;
    }
    std::string list;
    for (const auto& c : channels) {
      list += list.empty() ? c : "; " + c;
    }
    auto msg = std::format(
        "ReserveZone '{}': the requirement couples to dispatch through {}.  "
        "The plane dual μ then enters the LMP of every bus that reaches the "
        "coupled column as a β·μ $/MWh credit (β = plane coefficient × "
        "column sensitivity), which can price buses negative.  See "
        "docs/formulation/mathematical-formulation.md §5.9 (requirement "
        "coupling).  Set model_options.reserve_coupling to 'off' to silence "
        "or 'error' to reject.",
        rz.name,
        list);
    (coupling == "error" ? result.errors : result.warnings)
        .push_back(std::move(msg));
  }
}

/// Offline (cold) up reserve (`ReserveProvision.offline`): the gate
/// `r ≤ urmax·(1 − u)` lives on the unit's commitment status, so a unit
/// without Commitment / SimpleCommitment would offer it unconditionally
/// (error in strict / debug, warning otherwise); a Min-Provision floor
/// `urmin > 0` (which needs u = 1) contradicts it (error).
void check_offline_provisions(ValidationResult& result,
                              const Planning& planning)
{
  const auto& sys = planning.system;
  const bool strict =
      planning.options.constraint_mode.value_or(ConstraintMode::strict)
      != ConstraintMode::normal;
  const auto gen_uid = [&](const SingleId& sid) -> std::optional<Uid>
  {
    for (const auto& g : sys.generator_array) {
      if ((std::holds_alternative<Uid>(sid) && std::get<Uid>(sid) == g.uid)
          || (std::holds_alternative<Name>(sid)
              && std::get<Name>(sid) == g.name))
      {
        return g.uid;
      }
    }
    return std::nullopt;
  };
  for (const auto& rp : sys.reserve_provision_array) {
    if (!rp.offline.value_or(false)) {
      continue;
    }
    if (nonzero_sched(rp.urmin)) {
      result.errors.push_back(std::format(
          "ReserveProvision '{}': offline (cold) up reserve is offered only "
          "while the unit is off, but urmin > 0 forces it on — infeasible",
          rp.name));
    }
    const auto gu = gen_uid(rp.generator_id());
    if (!gu) {
      continue;  // dangling reference: reported elsewhere
    }
    const bool committed =
        std::ranges::any_of(sys.commitment_array,
                            [&](const auto& c)
                            { return gen_uid(c.generator) == gu; })
        || std::ranges::any_of(sys.simple_commitment_array,
                               [&](const auto& c)
                               { return gen_uid(c.generator) == gu; });
    if (!committed) {
      auto msg = std::format(
          "ReserveProvision '{}': offline (cold) up reserve needs a "
          "Commitment on its generator — without a "
          "status column the reserve is offered whether the unit is on or "
          "off",
          rp.name);
      (strict ? result.errors : result.warnings).push_back(std::move(msg));
    }
  }
}

void check_heat_rate(ValidationResult& result, const System& sys)
{
  for (const auto& gen : sys.generator_array) {
    const bool has_scalar = gen.heat_rate.has_value();
    const bool has_pieces =
        !gen.heat_rate_segments.empty() || !gen.pmax_segments.empty();

    if (has_scalar && has_pieces) {
      result.errors.push_back(std::format(
          "Generator '{}': `heat_rate` (scalar) and `heat_rate_segments` / "
          "`pmax_segments` (piecewise) are mutually exclusive — set exactly "
          "one.",
          gen.name));
    }

    if (has_pieces) {
      if (gen.pmax_segments.size() != gen.heat_rate_segments.size()) {
        result.errors.push_back(
            std::format("Generator '{}': `pmax_segments` (size {}) and "
                        "`heat_rate_segments` "
                        "(size {}) must have equal length.",
                        gen.name,
                        gen.pmax_segments.size(),
                        gen.heat_rate_segments.size()));
      }

      // Strictly increasing pmax breakpoints — required for the
      // piecewise [P̄_{k-1}, P̄ₖ] decomposition to be well-defined.
      for (std::size_t k = 1; k < gen.pmax_segments.size(); ++k) {
        if (!(gen.pmax_segments[k] > gen.pmax_segments[k - 1])) {
          result.errors.push_back(std::format(
              "Generator '{}': pmax_segments must be strictly increasing — "
              "pmax_segments[{}] = {} is not > pmax_segments[{}] = {}.",
              gen.name,
              k,
              gen.pmax_segments[k],
              k - 1,
              gen.pmax_segments[k - 1]));
          break;
        }
      }

      // Strictly increasing heat-rate slopes — convexity precondition.
      for (std::size_t k = 1; k < gen.heat_rate_segments.size(); ++k) {
        if (!(gen.heat_rate_segments[k] > gen.heat_rate_segments[k - 1])) {
          result.errors.push_back(std::format(
              "Generator '{}': heat_rate_segments must be strictly increasing "
              "for the piecewise cost to be convex — heat_rate_segments[{}] = "
              "{} is not > heat_rate_segments[{}] = {}.",
              gen.name,
              k,
              gen.heat_rate_segments[k],
              k - 1,
              gen.heat_rate_segments[k - 1]));
          break;
        }
      }
    }
  }

  // Commitment.pmax_segments / heat_rate_segments were removed on
  // 2026-05-20.  The piecewise-curve validation above (on Generator)
  // is the only path now.

  // ── P2 fuel/heat-rate pairing (added 2026-05-20) ────────────────────
  //
  // The LP-side coefficient is
  //   slope_cost_per_mwh = stage_fuel_price * heat_rate + block_gcost
  // (see `source/generator_lp.cpp:138-153`).  When either factor is
  // missing the code silently falls back to `block_gcost`, which is
  // almost never the user's intent:
  //
  //   * fuel set, no heat_rate (and no heat_rate_segments)
  //       → fuel_price coefficient drops to 0 → fuel cost ignored
  //   * heat_rate (or heat_rate_segments) set, no fuel
  //       → no per-fuel pricing applied → heat_rate ignored
  //
  // Both cases are flagged as warnings (not errors).  The LP still
  // solves, but the resulting dispatch ignores half of the user's
  // declared cost structure — better to surface the disagreement at
  // the validation gate than to track it down post-solve.
  for (const auto& gen : sys.generator_array) {
    const bool has_fuel = gen.fuel.has_value();
    const bool has_heat_rate =
        gen.heat_rate.has_value() || !gen.heat_rate_segments.empty();
    if (has_fuel && !has_heat_rate) {
      result.warnings.push_back(std::format(
          "Generator '{}': fuel='{}' set but no heat_rate or "
          "heat_rate_segments — fuel price will be ignored at the LP "
          "(per-MWh cost falls back to gcost only).  Set heat_rate or "
          "heat_rate_segments to consume the fuel price.",
          gen.name,
          format_single_id(gen.fuel.value())));
    } else if (has_heat_rate && !has_fuel) {
      result.warnings.push_back(std::format(
          "Generator '{}': heat_rate set but no fuel — heat_rate will "
          "be ignored at the LP (per-MWh cost falls back to gcost only). "
          "Set a fuel reference to consume the heat_rate.",
          gen.name));
    }
  }

  // Commitment.fuel / pmax_segments / heat_rate_segments were removed
  // on 2026-05-20.  The dispatch-cost fuel + heat-rate pairing now
  // lives entirely on Generator, validated above.
}

// ── Positivity helpers ────────────────────────────────────────────────
//
// Water-right, line, and waterway magnitudes must be physically
// positive (zero allowed when explicitly called out; negative is
// always a schema bug).  These helpers walk the FieldSched variant
// (scalar / vector / file) and report any negative scalar value
// found.  FileSched entries are skipped — they resolve at
// load-time and the file loader is responsible for its own checks.

enum class Positivity : std::uint8_t
{
  strict,  ///< value must be > 0
  non_negative,  ///< value must be >= 0
  /// Line limit fields: NaN = "unset in this cell" (allowed), else >= 0.
  limit_non_negative,
  /// PLEXOS signed ``Min *`` limits: NaN allowed, else <= 0.
  limit_non_positive,
  /// Fractions / per-unit factors: value must be in [0, 1].
  unit_interval,
};

[[nodiscard]] constexpr bool violates(double v, Positivity p) noexcept
{
  switch (p) {
    case Positivity::strict:
      return !(v > 0.0);
    case Positivity::limit_non_negative:
      return v < 0.0;
    case Positivity::limit_non_positive:
      return v > 0.0;
    case Positivity::unit_interval:
      return std::isnan(v) || v < 0.0 || v > 1.0;
    case Positivity::non_negative:
    default:
      return !(v >= 0.0);
  }
}

[[nodiscard]] constexpr std::string_view positivity_name(Positivity p) noexcept
{
  switch (p) {
    case Positivity::strict:
      return "> 0";
    case Positivity::limit_non_positive:
      return "<= 0 (PLEXOS signed Min value)";
    case Positivity::unit_interval:
      return "in [0, 1]";
    case Positivity::non_negative:
    case Positivity::limit_non_negative:
    default:
      return ">= 0";
  }
}

template<typename Vec>
void check_vector_positive(ValidationResult& result,
                           const Vec& values,
                           Positivity p,
                           std::string_view owner_kind,
                           std::string_view owner_name,
                           std::string_view field_name)
{
  if constexpr (std::is_arithmetic_v<
                    std::remove_cvref_t<decltype(values.front())>>)
  {
    for (const auto& [i, v_raw] : enumerate(values)) {
      const auto v = static_cast<double>(v_raw);
      if (violates(v, p)) {
        result.errors.push_back(std::format("{} '{}': {}[{}] = {} must be {}",
                                            owner_kind,
                                            owner_name,
                                            field_name,
                                            i,
                                            v,
                                            positivity_name(p)));
        return;  // one error per field is enough
      }
    }
  } else {
    // Nested vector (TBReal / STBReal).  Recurse one level.
    for (const auto& sub : values) {
      check_vector_positive(result, sub, p, owner_kind, owner_name, field_name);
    }
  }
}

/// Check a FieldSched<Real, ...> variant for positivity.
/// FileSched (string) entries are skipped — those resolve at load-time.
template<typename FieldSched>
void check_field_positive(ValidationResult& result,
                          const FieldSched& fs,
                          Positivity p,
                          std::string_view owner_kind,
                          std::string_view owner_name,
                          std::string_view field_name)
{
  std::visit(
      [&](const auto& val)
      {
        using T = std::remove_cvref_t<decltype(val)>;
        if constexpr (std::is_same_v<T, Real>) {
          if (violates(static_cast<double>(val), p)) {
            result.errors.push_back(std::format("{} '{}': {} = {} must be {}",
                                                owner_kind,
                                                owner_name,
                                                field_name,
                                                val,
                                                positivity_name(p)));
          }
        } else if constexpr (std::is_same_v<T, FileSched>) {
          // Filename reference — defer validation to load-time.
        } else {
          check_vector_positive(
              result, val, p, owner_kind, owner_name, field_name);
        }
      },
      fs);
}

/// Check an optional FieldSched field.  Skips when unset.
template<typename OptFieldSched>
void check_opt_field_positive(ValidationResult& result,
                              const OptFieldSched& opt,
                              Positivity p,
                              std::string_view owner_kind,
                              std::string_view owner_name,
                              std::string_view field_name)
{
  if (!opt.has_value()) {
    return;
  }
  check_field_positive(result, *opt, p, owner_kind, owner_name, field_name);
}

/// True when any value of a FieldSched is strictly positive.  File
/// references (resolved at load time) count as "unknown" → false.
template<typename FieldSched>
[[nodiscard]] bool field_has_positive(const FieldSched& fs)
{
  bool positive = false;
  const auto scan = [&positive](this const auto& self, const auto& val) -> void
  {
    using T = std::remove_cvref_t<decltype(val)>;
    if constexpr (std::is_arithmetic_v<T>) {
      positive = positive || static_cast<double>(val) > 0.0;
    } else if constexpr (std::is_same_v<T, FileSched>) {
      // Unknown until load time.
    } else {
      for (const auto& sub : val) {
        self(sub);
      }
    }
  };
  std::visit(scan, fs);
  return positive;
}

/// True when a user-constraint expression references FlowRight `fr`
/// (`flow_right('name')`, `flow_right("name")` or `flow_right(uid)`).
[[nodiscard]] bool expression_references_flow_right(std::string_view expr,
                                                    const FlowRight& fr)
{
  const auto has = [expr](const std::string& needle)
  { return expr.contains(needle); };
  return has(std::format("flow_right('{}')", fr.name))
      || has(std::format("flow_right(\"{}\")", fr.name))
      || has(std::format("flow_right({})", fr.uid));
}

/// A FlowRight whose `uvalue` REWARDS flow (> 0), with no `junction_a`
/// and no user constraint referencing it, collects the reward without
/// moving any water — a phantom benefit (e.g. the former Maule
/// Res. 105 right).  Report it as an error.
void check_flow_right_anchoring(ValidationResult& result, const System& sys)
{
  for (const auto& fr : sys.flow_right_array) {
    if (fr.junction_a.has_value() || !fr.uvalue.has_value()
        || !field_has_positive(*fr.uvalue))
    {
      continue;
    }
    const bool referenced = std::ranges::any_of(
        sys.user_constraint_array,
        [&fr](const UserConstraint& uc)
        { return expression_references_flow_right(uc.expression, fr); });
    if (!referenced) {
      result.errors.push_back(std::format(
          "FlowRight '{}': positive uvalue (a reward) with no junction_a "
          "and no user constraint referencing it — the LP would collect "
          "the reward without moving water.  Attach it to a junction or "
          "tie it to a physical flow with a user constraint.",
          fr.name));
    }
  }
}

/// A `bound_rule` with no segments evaluates to its `cap` (or 0 when no
/// cap is set) for every volume — a silently constant right that the
/// author almost certainly did not mean.  Report it as a warning.
void check_bound_rules(ValidationResult& result, const System& sys)
{
  const auto warn_empty = [&result](std::string_view cls,
                                    std::string_view name,
                                    const std::optional<RightBoundRule>& rule)
  {
    if (rule.has_value() && rule->segments.empty()) {
      result.warnings.push_back(std::format(
          "{} '{}': bound_rule has no segments — it evaluates to {} for "
          "every volume",
          cls,
          name,
          rule->cap.has_value() ? std::format("its cap {}", *rule->cap)
                                : std::string {"0"}));
    }
  };
  for (const auto& vr : sys.volume_right_array) {
    warn_empty("VolumeRight", vr.name, vr.bound_rule);
  }
  for (const auto& fr : sys.flow_right_array) {
    warn_empty("FlowRight", fr.name, fr.bound_rule);
  }

  // The reservoir references of a `reservoir_volume` rule: the
  // `reservoirs` sum list must be non-empty, free of duplicates, every
  // entry an existing reservoir, and exclusive with the single
  // `reservoir` field.  A set single `reservoir` must exist too.
  const auto sid_label = [](const SingleId& sid) -> std::string
  {
    if (const auto* n = std::get_if<Name>(&sid)) {
      return std::format("'{}'", *n);
    }
    return std::format("uid {}", std::get<Uid>(sid));
  };
  const auto find_rsv = [&sys](const SingleId& sid) -> const Reservoir*
  {
    const auto it = std::ranges::find_if(
        sys.reservoir_array,
        [&sid](const Reservoir& r)
        {
          const auto* n = std::get_if<Name>(&sid);
          return n != nullptr ? r.name == *n : r.uid == std::get<Uid>(sid);
        });
    return it != sys.reservoir_array.end() ? &*it : nullptr;
  };
  const auto check_refs = [&](std::string_view cls,
                              std::string_view name,
                              const std::optional<RightBoundRule>& rule)
  {
    if (!rule.has_value() || !axis_uses_reservoir(rule->axis)) {
      return;
    }
    const bool single_set = !std::holds_alternative<Uid>(rule->reservoir)
        || std::get<Uid>(rule->reservoir) != unknown_uid;
    if (!rule->reservoirs.has_value()) {
      if (single_set && find_rsv(rule->reservoir) == nullptr) {
        result.errors.push_back(
            std::format("{} '{}': bound_rule references an unknown "
                        "reservoir {}",
                        cls,
                        name,
                        sid_label(rule->reservoir)));
      }
      return;
    }
    const auto& list = *rule->reservoirs;
    if (single_set) {
      result.errors.push_back(
          std::format("{} '{}': bound_rule sets both \"reservoir\" and "
                      "\"reservoirs\"; use one (\"reservoirs\" sums the listed "
                      "volumes)",
                      cls,
                      name));
    }
    if (list.empty()) {
      result.errors.push_back(std::format(
          "{} '{}': bound_rule \"reservoirs\" is an empty list; list the "
          "reservoirs whose volumes are summed",
          cls,
          name));
      return;
    }
    std::vector<const Reservoir*> seen;
    seen.reserve(list.size());
    for (const auto& sid : list) {
      const auto* rsv = find_rsv(sid);
      if (rsv == nullptr) {
        result.errors.push_back(
            std::format("{} '{}': bound_rule \"reservoirs\" references an "
                        "unknown reservoir {}",
                        cls,
                        name,
                        sid_label(sid)));
        continue;
      }
      if (std::ranges::contains(seen, rsv)) {
        result.errors.push_back(std::format(
            "{} '{}': bound_rule \"reservoirs\" lists reservoir '{}' "
            "more than once (its volume would be counted twice)",
            cls,
            name,
            rsv->name));
        continue;
      }
      seen.push_back(rsv);
    }
  };
  // `months` / `combine` describe how an `fmin_rule` floor meets the
  // element's own fmin; a `bound_rule` (a cap) has neither.
  const auto check_fmin_only = [&](std::string_view cls,
                                   std::string_view name,
                                   const std::optional<RightBoundRule>& rule)
  {
    if (!rule.has_value()) {
      return;
    }
    if (rule_has_months(*rule)) {
      result.errors.push_back(std::format(
          "{} '{}': bound_rule segments carry \"months\"; the month filter "
          "is only supported on fmin_rule",
          cls,
          name));
    }
    if (rule->combine != RuleCombine::replace) {
      result.errors.push_back(std::format(
          "{} '{}': bound_rule sets \"combine\"; it is only supported on "
          "fmin_rule",
          cls,
          name));
    }
  };
  for (const auto& vr : sys.volume_right_array) {
    check_refs("VolumeRight", vr.name, vr.bound_rule);
    check_fmin_only("VolumeRight", vr.name, vr.bound_rule);
  }
  for (const auto& fr : sys.flow_right_array) {
    check_refs("FlowRight", fr.name, fr.bound_rule);
    check_fmin_only("FlowRight", fr.name, fr.bound_rule);
  }
}

/// Check positivity of flow-right / volume-right / line / waterway fields.
void check_positivity(ValidationResult& result, const System& sys)
{
  // FlowRight: fmin, target, fmax must be >= 0 (consumptive flow).
  for (const auto& fr : sys.flow_right_array) {
    check_opt_field_positive(result,
                             fr.fmin,
                             Positivity::non_negative,
                             "FlowRight",
                             fr.name,
                             "fmin");
    check_opt_field_positive(result,
                             fr.target,
                             Positivity::non_negative,
                             "FlowRight",
                             fr.name,
                             "target");
    check_opt_field_positive(result,
                             fr.fmax,
                             Positivity::non_negative,
                             "FlowRight",
                             fr.name,
                             "fmax");
    // Non-consumptive rights return the served flow to `junction_b`;
    // without it there is nowhere to credit the flow, so the right would
    // silently behave as consumptive.  Require the pairing explicitly.
    if (fr.consumptive.has_value() && !*fr.consumptive
        && !fr.junction_b.has_value())
    {
      result.errors.push_back(
          std::format("FlowRight '{}': consumptive=false requires 'junction_b' "
                      "to return the served flow to the river",
                      fr.name));
    }
    // Opt-in pass-through bypass arc: needs both endpoints, a
    // non-negative capacity, and it is the only thing that gives a
    // consumptive right's `junction_b` a meaning.
    if (fr.bypass_fmax.has_value() && *fr.bypass_fmax < 0.0) {
      result.errors.push_back(
          std::format("FlowRight '{}': bypass_fmax must be >= 0 (got {})",
                      fr.name,
                      *fr.bypass_fmax));
    }
    if (fr.bypass_requested()
        && (!fr.junction_a.has_value() || !fr.junction_b.has_value()))
    {
      result.warnings.push_back(
          std::format("FlowRight '{}': bypass requested but 'junction_a' and "
                      "'junction_b' are not both set — no bypass arc is built",
                      fr.name));
    }
    if (fr.junction_b.has_value() && !fr.bypass_requested()
        && fr.consumptive.value_or(true))
    {
      result.warnings.push_back(std::format(
          "FlowRight '{}': 'junction_b' is set but the right is consumptive "
          "and no bypass is requested — 'junction_b' has no effect (set "
          "'use_bypass': true for a pass-through arc, or "
          "'consumptive': false to return the served flow)",
          fr.name));
    }
  }

  // Generator maintenance outage fraction: a share of the unit, [0, 1].
  for (const auto& gen : sys.generator_array) {
    check_opt_field_positive(result,
                             gen.outage_fraction,
                             Positivity::unit_interval,
                             "Generator",
                             gen.name,
                             "outage_fraction");
  }

  // VolumeRight: storage and demand magnitudes must be >= 0.
  for (const auto& vr : sys.volume_right_array) {
    check_opt_field_positive(result,
                             vr.emin,
                             Positivity::non_negative,
                             "VolumeRight",
                             vr.name,
                             "emin");
    check_opt_field_positive(result,
                             vr.emax,
                             Positivity::non_negative,
                             "VolumeRight",
                             vr.name,
                             "emax");
    check_opt_field_positive(result,
                             vr.demand,
                             Positivity::non_negative,
                             "VolumeRight",
                             vr.name,
                             "demand");
    check_opt_field_positive(result,
                             vr.fmax,
                             Positivity::non_negative,
                             "VolumeRight",
                             vr.name,
                             "fmax");
    if (vr.eini.has_value() && *vr.eini < 0.0) {
      result.errors.push_back(std::format(
          "VolumeRight '{}': eini = {} must be >= 0", vr.name, *vr.eini));
    }
    if (vr.efin.has_value() && *vr.efin < 0.0) {
      result.errors.push_back(std::format(
          "VolumeRight '{}': efin = {} must be >= 0", vr.name, *vr.efin));
    }
  }

  // Line: transfer capacities must be >= 0 (direction is encoded
  // separately in bus_a/bus_b).
  for (const auto& line : sys.line_array) {
    check_opt_field_positive(result,
                             line.tmax_ab,
                             Positivity::limit_non_negative,
                             "Line",
                             line.name,
                             "tmax_ab");
    check_opt_field_positive(result,
                             line.tmax_ba,
                             Positivity::limit_non_negative,
                             "Line",
                             line.name,
                             "tmax_ba");
    // PLEXOS limit fields: every one optional (NaN cell = unset).
    for (const auto& [f, name, p] :
         {
             std::tuple {
                 &line.max_flow, "max_flow", Positivity::limit_non_negative},
             std::tuple {
                 &line.min_flow, "min_flow", Positivity::limit_non_positive},
             std::tuple {&line.max_rating,
                         "max_rating",
                         Positivity::limit_non_negative},
             std::tuple {&line.min_rating,
                         "min_rating",
                         Positivity::limit_non_positive},
             std::tuple {&line.overload_max_rating,
                         "overload_max_rating",
                         Positivity::limit_non_negative},
             std::tuple {&line.overload_min_rating,
                         "overload_min_rating",
                         Positivity::limit_non_positive},
             std::tuple {&line.outage_max_rating,
                         "outage_max_rating",
                         Positivity::limit_non_negative},
             std::tuple {&line.outage_min_rating,
                         "outage_min_rating",
                         Positivity::limit_non_positive},
             std::tuple {
                 &line.units_out, "units_out", Positivity::limit_non_negative},
             std::tuple {&line.limit_penalty,
                         "limit_penalty",
                         Positivity::limit_non_negative},
             std::tuple {&line.conductor_rating_ab,
                         "conductor_rating_ab",
                         Positivity::limit_non_negative},
             std::tuple {&line.conductor_rating_ba,
                         "conductor_rating_ba",
                         Positivity::limit_non_negative},
             std::tuple {&line.equipment_rating_ab,
                         "equipment_rating_ab",
                         Positivity::limit_non_negative},
             std::tuple {&line.equipment_rating_ba,
                         "equipment_rating_ba",
                         Positivity::limit_non_negative},
             std::tuple {&line.security_limit_ab,
                         "security_limit_ab",
                         Positivity::limit_non_negative},
             std::tuple {&line.security_limit_ba,
                         "security_limit_ba",
                         Positivity::limit_non_negative},
             std::tuple {&line.ste_rating_ab,
                         "ste_rating_ab",
                         Positivity::limit_non_negative},
             std::tuple {&line.ste_rating_ba,
                         "ste_rating_ba",
                         Positivity::limit_non_negative},
             std::tuple {&line.lte_rating_ab,
                         "lte_rating_ab",
                         Positivity::limit_non_negative},
             std::tuple {&line.lte_rating_ba,
                         "lte_rating_ba",
                         Positivity::limit_non_negative},
         })
    {
      check_opt_field_positive(result, *f, p, "Line", line.name, name);
    }
    // PLEXOS aliases: give one name, not both.
    const auto alias = [&](bool a_set, bool b_set, std::string_view what)
    {
      if (a_set && b_set) {
        result.errors.push_back(std::format(
            "Line '{}': {} are aliases; give only one", line.name, what));
      }
    };
    alias(line.tmax_ab.has_value(),
          line.max_flow.has_value(),
          "tmax_ab and max_flow");
    alias(line.tmax_ba.has_value(),
          line.min_flow.has_value(),
          "tmax_ba and min_flow (= -tmax_ba)");
    alias(line.overload_penalty.has_value(),
          line.limit_penalty.has_value(),
          "overload_penalty and limit_penalty");
  }

  // Waterway (hydro flow): fmin and fmax must be >= 0.  Negative flow
  // would invert the direction, which should be expressed by swapping
  // junction_a/junction_b instead.  fmax == 0 is legal: it means the
  // flow is pinned at 0 (matches PLP's VertMax=0 → qv_k ∈ [0,0] on
  // the vertimiento waterway — see plpcnfce.dat + leecnfce.f:342-343).
  for (const auto& ww : sys.waterway_array) {
    check_opt_field_positive(
        result, ww.fmin, Positivity::non_negative, "Waterway", ww.name, "fmin");
    check_opt_field_positive(
        result, ww.fmax, Positivity::non_negative, "Waterway", ww.name, "fmax");
  }

  // Commitment operation wear adders: start wear and the hourly wear
  // `a` are costs (>= 0); `wear_load_cost` (b) may be negative and is
  // checked against Pmax in the LP builder.
  for (const auto& cm : sys.commitment_array) {
    check_opt_field_positive(result,
                             cm.startup_wear_cost,
                             Positivity::non_negative,
                             "Commitment",
                             cm.name,
                             "startup_wear_cost");
    check_opt_field_positive(result,
                             cm.wear_hour_cost,
                             Positivity::non_negative,
                             "Commitment",
                             cm.name,
                             "wear_hour_cost");
  }

  // LineCommitment energised-hour cost (PSPS ignition-risk price): a
  // negative value would PAY the LP to keep a line closed — no
  // physical meaning, and it would mask a sign error in the risk feed.
  for (const auto& lc : sys.line_commitment_array) {
    check_opt_field_positive(result,
                             lc.status_cost,
                             Positivity::non_negative,
                             "LineCommitment",
                             lc.name,
                             "status_cost");
  }

  // ReserveProvision: `urcost` / `drcost` are the DIRECT provision
  // cost (wear, regulation VOM) of holding 1 MW of reserve for 1 h.  A
  // negative value would pay the LP to hold reserve (it then fills
  // `urmax` for free and leaks a credit into the energy price through
  // the shared headroom row).  Per-service pricing of one unit uses one
  // provision per service, each with its own non-negative cost.
  for (const auto& rp : sys.reserve_provision_array) {
    check_opt_field_positive(result,
                             rp.urcost,
                             Positivity::non_negative,
                             "ReserveProvision",
                             rp.name,
                             "urcost");
    check_opt_field_positive(result,
                             rp.drcost,
                             Positivity::non_negative,
                             "ReserveProvision",
                             rp.name,
                             "drcost");
    // SSCC known variable-cost adders: costs >= 0, activation factor
    // γ (MWh deployed per MW·h held) in [0, 1].
    const std::array<std::pair<const OptTBRealFieldSched*, std::string_view>, 6>
        sscc_costs {{
            {&rp.ur_partload_cost, "ur_partload_cost"},
            {&rp.dr_partload_cost, "dr_partload_cost"},
            {&rp.ur_activation_cost, "ur_activation_cost"},
            {&rp.dr_activation_cost, "dr_activation_cost"},
            {&rp.ur_degradation_cost, "ur_degradation_cost"},
            {&rp.dr_degradation_cost, "dr_degradation_cost"},
        }};
    for (const auto& [field, fname] : sscc_costs) {
      check_opt_field_positive(result,
                               *field,
                               Positivity::non_negative,
                               "ReserveProvision",
                               rp.name,
                               fname);
    }
    check_opt_field_positive(result,
                             rp.ur_activation_factor,
                             Positivity::unit_interval,
                             "ReserveProvision",
                             rp.name,
                             "ur_activation_factor");
    check_opt_field_positive(result,
                             rp.dr_activation_factor,
                             Positivity::unit_interval,
                             "ReserveProvision",
                             rp.name,
                             "dr_activation_factor");
  }
}

// ── Piecewise-linear feasibility (Reservoir seepage / discharge_limit) ──
//
// Both `ReservoirSeepage` and `ReservoirDischargeLimit` produce a
// stage-level LP constraint of the form
//
//     row(efin) − slope · efin  ≤  intercept
//
// where `(slope, intercept)` is selected by piecewise-linear segment
// against the start-of-stage volume.  At the LOWEST volume boundary
// (`efin = emin`) the constraint reduces to
//
//     row(efin)  ≤  intercept + slope · emin
//
// For `row(efin) ≥ 0` to be a feasible LP, the right-hand side must
// be non-negative — which means the FIRST segment (lowest volume
// breakpoint) must satisfy  `intercept + slope · emin ≥ 0`.  When
// the input data violates this invariant the LP solves cleanly only
// while the reservoir stays above the first segment's lower bound;
// the moment a backward cut pulls efin to emin (which happens
// regularly under SDDP iter-1+), the resolve goes primal-infeasible
// and the trajectory diverges between off (which retains stale
// state on the live backend) and compress (which reverts on
// reconstruct).  Catching the invariant at validation time produces
// a clear "fix the input data" message instead of opaque solver
// fallbacks downstream.
//
// Implementation: walks `system.reservoir_seepage_array` and
// `system.reservoir_discharge_limit_array`, looks up the owning
// reservoir's `emin` (when scalar — vector/file schedules are
// resolved at load time and skipped here), then evaluates the
// first segment's `intercept + slope · emin` and emits a warning
// when the result is negative.

namespace
{
// Try to extract a scalar value from an `OptTRealFieldSched` /
// `OptTBRealFieldSched`-shaped field.  Returns nullopt for
// vector / file schedules — those are validated per-stage at load
// time and can't be sanity-checked here.
template<typename OptField>
[[nodiscard]] std::optional<Real> try_scalar_value(const OptField& field)
{
  if (!field.has_value()) {
    return std::nullopt;
  }
  return std::visit(
      [](const auto& v) -> std::optional<Real>
      {
        using T = std::remove_cvref_t<decltype(v)>;
        if constexpr (std::is_same_v<T, Real>) {
          return v;
        } else {
          return std::nullopt;
        }
      },
      *field);
}

// Look up a reservoir struct by SingleId (Uid or Name).
[[nodiscard]] const Reservoir* find_reservoir(
    const std::vector<Reservoir>& reservoirs, const SingleId& sid)
{
  return std::visit(
      [&](const auto& v) -> const Reservoir*
      {
        using T = std::remove_cvref_t<decltype(v)>;
        if constexpr (std::is_same_v<T, Uid>) {
          for (const auto& r : reservoirs) {
            if (r.uid == v) {
              return &r;
            }
          }
        } else if constexpr (std::is_same_v<T, Name>) {
          for (const auto& r : reservoirs) {
            if (r.name == v) {
              return &r;
            }
          }
        }
        return nullptr;
      },
      sid);
}

// Look up a waterway struct by SingleId (Uid or Name).
[[nodiscard]] const Waterway* find_waterway(
    const std::vector<Waterway>& waterways, const SingleId& sid)
{
  return std::visit(
      [&](const auto& v) -> const Waterway*
      {
        using T = std::remove_cvref_t<decltype(v)>;
        if constexpr (std::is_same_v<T, Uid>) {
          for (const auto& w : waterways) {
            if (w.uid == v) {
              return &w;
            }
          }
        } else if constexpr (std::is_same_v<T, Name>) {
          for (const auto& w : waterways) {
            if (w.name == v) {
              return &w;
            }
          }
        }
        return nullptr;
      },
      sid);
}

// Compute the active volume range [V_low, V_high] for segment k of a
// segments vector sorted ascending by `.volume`, clipped to the
// reservoir's [emin, emax] envelope.  N is the segment count.
struct SegmentRange
{
  Real v_low {0.0};
  Real v_high {0.0};
};

template<typename SegmentT>
[[nodiscard]] SegmentRange segment_range(const std::vector<SegmentT>& segments,
                                         std::size_t k,
                                         Real emin,
                                         Real emax)
{
  const auto seg_lo = static_cast<Real>(segments[k].volume);
  const auto v_low = std::max(seg_lo, emin);
  const auto v_high = (k + 1 < segments.size())
      ? static_cast<Real>(segments[k + 1].volume)
      : emax;
  return {.v_low = v_low, .v_high = v_high};
}

// Linear function value at endpoints (no interior extrema for linear).
struct LinearRange
{
  Real f_low {0.0};
  Real f_high {0.0};
  [[nodiscard]] Real fmin() const { return std::min(f_low, f_high); }
  [[nodiscard]] Real fmax() const { return std::max(f_low, f_high); }
};

[[nodiscard]] LinearRange evaluate_linear(Real slope,
                                          Real constant,
                                          const SegmentRange& r)
{
  return {
      .f_low = constant + (slope * r.v_low),
      .f_high = constant + (slope * r.v_high),
  };
}

/// Extract one Real per stage from a 1D `OptTRealFieldSched`-shaped
/// field.  Scalar broadcasts to every stage; vector indexes by stage
/// (truncated/padded to `num_stages` with `default_value`); file-
/// schedule returns `nullopt` (truly deferred to load-time).
template<typename OptField>
[[nodiscard]] std::optional<std::vector<Real>> per_stage_values(
    const OptField& field, std::size_t num_stages, Real default_value)
{
  if (!field.has_value()) {
    return std::vector<Real>(num_stages, default_value);
  }
  return std::visit(
      [&](const auto& v) -> std::optional<std::vector<Real>>
      {
        using T = std::remove_cvref_t<decltype(v)>;
        if constexpr (std::is_same_v<T, Real>) {
          return std::vector<Real>(num_stages, v);
        } else if constexpr (std::is_same_v<T, std::vector<Real>>) {
          std::vector<Real> out(num_stages, default_value);
          for (std::size_t s = 0; s < num_stages && s < v.size(); ++s) {
            out[s] = v[s];
          }
          return out;
        } else {
          // FileSched (string) — truly deferred.
          return std::nullopt;
        }
      },
      *field);
}

/// 2D variant for `OptTBRealFieldSched` (per-stage, per-block).
/// Reduces each stage's block vector to a single scalar via
/// `reducer` (use `std::ranges::min` for upper-bound fields where the
/// strictest stage-level value is the smallest, `std::ranges::max`
/// for lower-bound fields where the strictest is the largest).
template<typename OptField, typename Reducer>
[[nodiscard]] std::optional<std::vector<Real>> per_stage_values_2d(
    const OptField& field,
    std::size_t num_stages,
    Real default_value,
    Reducer reducer)
{
  if (!field.has_value()) {
    return std::vector<Real>(num_stages, default_value);
  }
  return std::visit(
      [&](const auto& v) -> std::optional<std::vector<Real>>
      {
        using T = std::remove_cvref_t<decltype(v)>;
        if constexpr (std::is_same_v<T, Real>) {
          return std::vector<Real>(num_stages, v);
        } else if constexpr (std::is_same_v<T,
                                            std::vector<std::vector<Real>>>) {
          std::vector<Real> out(num_stages, default_value);
          for (std::size_t s = 0; s < num_stages && s < v.size(); ++s) {
            if (!v[s].empty()) {
              out[s] = reducer(v[s]);
            }
          }
          return out;
        } else {
          return std::nullopt;
        }
      },
      *field);
}

/// Per-stage scan summary for one piecewise segment in one direction
/// (below the lower bound or above the upper bound).  Aggregated
/// across all stages so the validator emits exactly ONE warning per
/// (element, segment, direction) instead of one per stage.
struct StageViolation
{
  std::size_t count {0};  ///< Number of stages where the bound is violated.
  Real worst_diff {0.0};  ///< Largest |bound − f| across the failing stages.
  std::size_t worst_stage {0};  ///< Stage index achieving `worst_diff`.
  LinearRange worst_fr {};  ///< Linear range at the worst stage.
  SegmentRange worst_range {};  ///< Active [V_low, V_high] at the worst stage.
  Real worst_bound {0.0};  ///< Bound value at the worst stage.
};

/// Walk every stage and accumulate the worst lower-bound violation
/// (`fr.fmin() < lower_bounds[s]`) and worst upper-bound violation
/// (`fr.fmax() > upper_bounds[s]`) for the given segment.  Returns a
/// pair `{below, above}`; either may have `count == 0` for "no
/// violation in that direction".
template<typename Segment>
[[nodiscard]] std::pair<StageViolation, StageViolation> scan_segment_per_stage(
    const std::vector<Segment>& segments,
    std::size_t k,
    Real slope,
    Real constant,
    std::span<const Real> emins,
    std::span<const Real> emaxs,
    std::span<const Real> lower_bounds,
    std::span<const Real> upper_bounds)
{
  StageViolation below;
  StageViolation above;
  const std::size_t num_stages = emins.size();
  for (std::size_t s = 0; s < num_stages; ++s) {
    const auto range = segment_range(segments, k, emins[s], emaxs[s]);
    if (range.v_high < range.v_low) {
      continue;  // segment outside this stage's [emin, emax] envelope
    }
    const auto fr = evaluate_linear(slope, constant, range);

    if (fr.fmin() < lower_bounds[s]) {
      ++below.count;
      const Real diff = lower_bounds[s] - fr.fmin();
      if (diff > below.worst_diff) {
        below.worst_diff = diff;
        below.worst_stage = s;
        below.worst_fr = fr;
        below.worst_range = range;
        below.worst_bound = lower_bounds[s];
      }
    }
    if (fr.fmax() > upper_bounds[s]) {
      ++above.count;
      const Real diff = fr.fmax() - upper_bounds[s];
      if (diff > above.worst_diff) {
        above.worst_diff = diff;
        above.worst_stage = s;
        above.worst_fr = fr;
        above.worst_range = range;
        above.worst_bound = upper_bounds[s];
      }
    }
  }
  return {below, above};
}

/// Per-stage seepage envelopes.  Returns `nullopt` for any field that
/// is file-schedule (truly deferred to load-time validation).
struct SeepageEnvelopes
{
  std::vector<Real> emins;  ///< Reservoir per-stage emin.
  std::vector<Real> emaxs;  ///< Reservoir per-stage emax.
  std::vector<Real>
      fmins;  ///< Strictest per-stage waterway floor (max-reduced).
  std::vector<Real>
      fmaxs;  ///< Strictest per-stage waterway ceiling (min-reduced).
};

[[nodiscard]] std::optional<SeepageEnvelopes> resolve_seepage_envelopes(
    const Reservoir& res, const Waterway& ww, std::size_t num_stages)
{
  using std::ranges::max;
  using std::ranges::min;

  // Reservoir.emin / emax are per-(stage, block) — reduce each stage's
  // block vector to the strictest stage-level value: max(emin) (highest
  // required floor), min(emax) (lowest allowed ceiling).
  auto emins =
      per_stage_values_2d(res.emin,
                          num_stages,
                          0.0,
                          [](const std::vector<Real>& v) { return max(v); });
  auto emaxs =
      per_stage_values_2d(res.emax,
                          num_stages,
                          std::numeric_limits<Real>::infinity(),
                          [](const std::vector<Real>& v) { return min(v); });
  // Reduce per-stage block vectors to the strictest stage-level
  // value: max(fmin) (highest required floor), min(fmax) (lowest
  // allowed ceiling).
  auto fmins =
      per_stage_values_2d(ww.fmin,
                          num_stages,
                          0.0,
                          [](const std::vector<Real>& v) { return max(v); });
  auto fmaxs =
      per_stage_values_2d(ww.fmax,
                          num_stages,
                          std::numeric_limits<Real>::infinity(),
                          [](const std::vector<Real>& v) { return min(v); });
  if (!emins.has_value() || !emaxs.has_value() || !fmins.has_value()
      || !fmaxs.has_value())
  {
    return std::nullopt;
  }
  return SeepageEnvelopes {
      .emins = std::move(*emins),
      .emaxs = std::move(*emaxs),
      .fmins = std::move(*fmins),
      .fmaxs = std::move(*fmaxs),
  };
}

/// Per-stage discharge-limit envelopes (only the reservoir
/// [emin, emax] matter; the LP constrains the discharge col bound to
/// `intercept + slope·V ≥ 0`).
struct DischargeLimitEnvelopes
{
  std::vector<Real> emins;
  std::vector<Real> emaxs;
};

[[nodiscard]] std::optional<DischargeLimitEnvelopes>
resolve_discharge_limit_envelopes(const Reservoir& res, std::size_t num_stages)
{
  // Reservoir.emin / emax are per-(stage, block) — reduce each stage's
  // block vector to the strictest stage-level value: max(emin) (highest
  // required floor), min(emax) (lowest allowed ceiling).
  using std::ranges::max;
  using std::ranges::min;
  auto emins =
      per_stage_values_2d(res.emin,
                          num_stages,
                          0.0,
                          [](const std::vector<Real>& v) { return max(v); });
  auto emaxs =
      per_stage_values_2d(res.emax,
                          num_stages,
                          std::numeric_limits<Real>::infinity(),
                          [](const std::vector<Real>& v) { return min(v); });
  if (!emins.has_value() || !emaxs.has_value()) {
    return std::nullopt;
  }
  return DischargeLimitEnvelopes {
      .emins = std::move(*emins),
      .emaxs = std::move(*emaxs),
  };
}

/// Format the standard "below fmin" warning for a seepage segment.
[[nodiscard]] std::string format_seepage_below_warning(
    const ReservoirSeepage& seep,
    const Reservoir& res,
    const Waterway& ww,
    std::size_t k,
    std::size_t num_stages,
    const StageViolation& v)
{
  return std::format(
      "ReservoirSeepage '{}' (reservoir '{}', waterway '{}'): "
      "segment {} produces qfilt below waterway fmin in {} of {} "
      "stages (worst at stage {}: {:.3g} ≤ efin ≤ {:.3g} → qfilt "
      "range [{:.6g}, {:.6g}] vs fmin={:.6g}, slope={:.6g}, "
      "constant={:.6g}); the LP will go primal-infeasible whenever "
      "efin lands in the segment's lower portion.  Adjust the "
      "segment data so that `constant + slope * V ≥ fmin` for all "
      "V in [V_low, V_high].",
      seep.name,
      res.name,
      ww.name,
      k,
      v.count,
      num_stages,
      v.worst_stage,
      v.worst_range.v_low,
      v.worst_range.v_high,
      v.worst_fr.fmin(),
      v.worst_fr.fmax(),
      v.worst_bound,
      seep.segments[k].slope,
      seep.segments[k].constant);
}

/// Format the standard "above fmax" warning for a seepage segment.
[[nodiscard]] std::string format_seepage_above_warning(
    const ReservoirSeepage& seep,
    const Reservoir& res,
    const Waterway& ww,
    std::size_t k,
    std::size_t num_stages,
    const StageViolation& v)
{
  return std::format(
      "ReservoirSeepage '{}' (reservoir '{}', waterway '{}'): "
      "segment {} produces qfilt above waterway fmax in {} of {} "
      "stages (worst at stage {}: {:.3g} ≤ efin ≤ {:.3g} → qfilt "
      "range [{:.6g}, {:.6g}] vs fmax={:.6g}, slope={:.6g}, "
      "constant={:.6g}); the LP will go primal-infeasible whenever "
      "efin lands in the segment's upper portion.",
      seep.name,
      res.name,
      ww.name,
      k,
      v.count,
      num_stages,
      v.worst_stage,
      v.worst_range.v_low,
      v.worst_range.v_high,
      v.worst_fr.fmin(),
      v.worst_fr.fmax(),
      v.worst_bound,
      seep.segments[k].slope,
      seep.segments[k].constant);
}

/// Format the standard "negative discharge bound" warning for a
/// discharge-limit segment.
[[nodiscard]] std::string format_discharge_limit_warning(
    const ReservoirDischargeLimit& ddl,
    const Reservoir& res,
    std::size_t k,
    std::size_t num_stages,
    const StageViolation& v)
{
  return std::format(
      "ReservoirDischargeLimit '{}' (reservoir '{}'): segment {} "
      "produces a negative discharge upper bound in {} of {} "
      "stages (worst at stage {}: {:.3g} ≤ efin ≤ {:.3g} → bound "
      "range [{:.6g}, {:.6g}], slope={:.6g}, intercept={:.6g}); "
      "the LP will go primal-infeasible whenever efin lands in "
      "the segment's lower portion.  Adjust the segment so that "
      "`intercept + slope * V >= 0` for all V in [V_low, V_high].",
      ddl.name,
      res.name,
      k,
      v.count,
      num_stages,
      v.worst_stage,
      v.worst_range.v_low,
      v.worst_range.v_high,
      v.worst_fr.fmin(),
      v.worst_fr.fmax(),
      ddl.segments[k].slope,
      ddl.segments[k].intercept);
}

}  // namespace

void check_piecewise_feasibility(ValidationResult& result,
                                 const Planning& planning)
{
  const auto& sys = planning.system;
  const auto num_stages = planning.simulation.stage_array.size();
  // **ReservoirSeepage** — per-segment range feasibility.
  //
  // The LP constraint per (block, stage) is the equality
  //   `qfilt − slope_k · efin = constant_k`
  // → `qfilt = constant_k + slope_k · efin`.
  // The flow `qfilt` lives on the seepage's waterway and is bounded
  // `qfilt ∈ [fmin, fmax]`.  For each segment k, while it's the
  // active piecewise piece (i.e. `efin ∈ [V_low_k, V_high_k]`, where
  // V_low_0 is clamped to the reservoir's emin and V_high_{N-1} is
  // clamped to emax), we need:
  //
  //   fmin  ≤  constant_k + slope_k · efin  ≤  fmax,  ∀ efin ∈ [V_low_k,
  //   V_high_k]
  //
  // For schedule-form `emin/emax/fmin/fmax` (vector-per-stage), the
  // check fires per-stage and is summarised: ONE warning per
  // (element, segment, direction) listing how many stages fail and
  // pointing at the worst offender.  File-schedules (string paths)
  // are still deferred — we don't load them here.
  for (const auto& seep : sys.reservoir_seepage_array) {
    if (seep.segments.empty()) {
      continue;
    }
    const auto* res = find_reservoir(sys.reservoir_array, seep.reservoir);
    if (res == nullptr) {
      continue;  // referential integrity check elsewhere catches missing refs
    }
    const auto* ww = find_waterway(sys.waterway_array, seep.waterway);
    if (ww == nullptr) {
      continue;
    }
    const auto envs = resolve_seepage_envelopes(*res, *ww, num_stages);
    if (!envs.has_value()) {
      continue;  // some field is file-schedule — truly deferred
    }

    for (std::size_t k = 0; k < seep.segments.size(); ++k) {
      const auto& seg = seep.segments[k];
      const auto [below, above] = scan_segment_per_stage(seep.segments,
                                                         k,
                                                         seg.slope,
                                                         seg.constant,
                                                         envs->emins,
                                                         envs->emaxs,
                                                         envs->fmins,
                                                         envs->fmaxs);
      if (below.count > 0) {
        result.warnings.push_back(format_seepage_below_warning(
            seep, *res, *ww, k, num_stages, below));
      }
      if (above.count > 0) {
        result.warnings.push_back(format_seepage_above_warning(
            seep, *res, *ww, k, num_stages, above));
      }
    }
  }

  // **ReservoirDischargeLimit** — per-segment range feasibility.
  //
  // The LP row is `qeh − slope_k · efin ≤ intercept_k`, where qeh has
  // lower bound 0 (default for a free non-negative col).  For each
  // segment k active at efin ∈ [V_low_k, V_high_k] at stage s:
  //
  //   0 ≤ intercept_k + slope_k · efin   for all efin in the range.
  //
  // Per-stage scan with the same dedup semantics as the seepage
  // check above: ONE warning per (DDL, segment) summarising the
  // count of failing stages plus the worst case.  Only the lower
  // bound (≥ 0) matters; upper-bound is +∞ so the "above" branch of
  // `scan_segment_per_stage` never fires.
  const std::vector<Real> ddl_lower(num_stages, 0.0);
  const std::vector<Real> ddl_upper(num_stages,
                                    std::numeric_limits<Real>::infinity());
  for (const auto& ddl : sys.reservoir_discharge_limit_array) {
    if (ddl.segments.empty()) {
      continue;
    }
    const auto* res = find_reservoir(sys.reservoir_array, ddl.reservoir);
    if (res == nullptr) {
      continue;
    }
    const auto envs = resolve_discharge_limit_envelopes(*res, num_stages);
    if (!envs.has_value()) {
      continue;
    }

    for (std::size_t k = 0; k < ddl.segments.size(); ++k) {
      const auto& seg = ddl.segments[k];
      const auto [below, _above] = scan_segment_per_stage(ddl.segments,
                                                          k,
                                                          seg.slope,
                                                          seg.intercept,
                                                          envs->emins,
                                                          envs->emaxs,
                                                          ddl_lower,
                                                          ddl_upper);
      if (below.count > 0) {
        result.warnings.push_back(
            format_discharge_limit_warning(ddl, *res, k, num_stages, below));
      }
    }
  }
}

/// Structural check of the piecewise seepage curves:
/// strictly increasing break-points, non-negative slopes and, by the
/// curve's effective `model_options.seepage_mode`, continuity at the
/// break-points (`segment_at_start`, within
/// `sanity_options.seepage_tolerance`, m³/s) or convexity
/// (`max_of_lines`: forced seepage of a non-convex curve).  O(segments).  The
/// volume bands (hidden vmin / vmax, empty band) need the resolved stage bounds
/// and are checked at LP build
/// (`ReservoirSeepageLP::add_to_lp`).  Findings are warnings under
/// `seepage_check = warn` and errors under `strict`; `off` skips it.
void check_seepage_structure(ValidationResult& result, const Planning& planning)
{
  const auto& sopts = planning.options.sanity_options;
  const auto mode = sopts.effective_seepage_check();
  if (mode == SeepageCheckMode::off) {
    return;
  }
  const auto tol = sopts.effective_seepage_tolerance();
  const auto& mopts = planning.options.model_options;
  const auto global_mode = mopts.seepage_mode
      ? enum_from_name<SeepageMode>(*mopts.seepage_mode)
            .value_or(PlanningOptionsLP::default_seepage_mode.value())
      : PlanningOptionsLP::default_seepage_mode.value();
  for (const auto& seep : planning.system.reservoir_seepage_array) {
    // The formulation this curve gets: a jump at a break-point matters
    // only under `segment_at_start`; under `max_of_lines` a non-convex
    // curve is the problem (forced seepage).
    const auto* res =
        find_reservoir(planning.system.reservoir_array, seep.reservoir);
    const auto seep_mode = (res == nullptr)
        ? global_mode
        : effective_seepage_mode(
              global_mode,
              mopts.seepage_mode_reservoirs,
              res->uid,
              res->name,
              PlanningOptionsLP::default_seepage_mode.value());
    for (const auto& f :
         check_seepage_segments_structure(seep.segments, tol, seep_mode))
    {
      auto msg = std::format(
          "ReservoirSeepage '{}': {} (sanity_options.seepage_check = {})",
          seep.name,
          describe_seepage_finding(f),
          enum_name(mode));
      if (mode == SeepageCheckMode::strict) {
        result.errors.push_back(std::move(msg));
      } else {
        result.warnings.push_back(std::move(msg));
      }
    }
  }
}

/// Every entry of `model_options.seepage_mode_reservoirs` must be `"all"`
/// or name a reservoir of the system (by uid or name): a misspelled entry
/// would silently leave that reservoir on the default formulation.
void check_seepage_mode_reservoirs(ValidationResult& result,
                                   const Planning& planning)
{
  const auto& list = planning.options.model_options.seepage_mode_reservoirs;
  if (!list) {
    return;
  }
  const auto& reservoirs = planning.system.reservoir_array;
  for (const auto& id : *list) {
    const bool found = std::visit(
        [&](const auto& key)
        {
          using T = std::decay_t<decltype(key)>;
          if constexpr (std::is_same_v<T, Uid>) {
            return std::ranges::any_of(
                reservoirs, [&](const auto& r) { return r.uid == key; });
          } else {
            return key == "all"
                || std::ranges::any_of(reservoirs,
                                       [&](const auto& r)
                                       { return r.name == key; });
          }
        },
        id);
    if (!found) {
      result.errors.push_back(std::format(
          "model_options.seepage_mode_reservoirs: '{}' is not a reservoir "
          "uid or name (nor \"all\")",
          std::visit([](const auto& key) { return std::format("{}", key); },
                     id)));
    }
  }
}

/// The system VOLL prices every SDDP elastic slack and the accepted
/// elastic repair (`PlanningOptionsLP::elastic_voll` = `max(1 USD/MWh,
/// system_voll())`, `system_voll` = the positive `demand_fail_cost`, else
/// the largest per-demand `Demand.fcost`).  Under `sddp` / `cascade` with
/// more than one phase and a state-carrying element, a `demand_fail_cost`
/// below 1 USD/MWh (e.g. hard demand with `demand_fail_cost: 0`; global,
/// cascade base or any level overlay) with no demand priced at 1 USD/MWh
/// or more prices the slacks at the 1 USD/MWh fallback price: ONE warning
/// names every such place.  With per-demand `fcost` the VOLL is their
/// largest value: nothing to report.  The demand itself is not touched.
/// Monolithic runs and single-phase cases have no elastic slacks: nothing to
/// report.
void check_elastic_voll(ValidationResult& result, const Planning& planning)
{
  const auto method = planning.options.method.value_or(MethodType::monolithic);
  if (method == MethodType::monolithic
      || planning.simulation.phase_array.size() < 2)
  {
    return;
  }
  const auto& sys = planning.system;
  const bool has_states = !sys.reservoir_array.empty()
      || !sys.battery_array.empty() || !sys.lng_terminal_array.empty()
      || !sys.thermal_storage_array.empty()
      || !sys.hydrogen_storage_array.empty()
      || !sys.ammonia_storage_array.empty()
      || !sys.commodity_storage_array.empty();
  if (!has_states) {
    return;
  }
  // Per-demand prices supply the VOLL when the global one is 0 (a level
  // that swaps its system keeps its own demands; the base system is the
  // reference here).
  if (sys.max_demand_fail_price() >= PlanningOptionsLP::voll_fallback_price) {
    return;
  }
  std::vector<std::string> floored;
  const auto check = [&](const ModelOptions& mo, std::string_view where)
  {
    if (mo.demand_fail_cost
        && *mo.demand_fail_cost < PlanningOptionsLP::voll_fallback_price)
    {
      floored.push_back(std::format(
          "{}.demand_fail_cost = {} USD/MWh", where, *mo.demand_fail_cost));
    }
  };
  check(planning.options.model_options, "model_options");
  const auto& copts = planning.options.cascade_options;
  check(copts.model_options, "cascade_options.model_options");
  for (const auto& [i, level] : enumerate(copts.level_array)) {
    if (level.model_options) {
      check(*level.model_options,
            std::format("cascade_options.level_array.{}.model_options", i));
    }
  }
  if (floored.empty()) {
    return;
  }
  std::string where;
  for (const auto& [i, f] : enumerate(floored)) {
    where += (i == 0) ? f : std::format(", {}", f);
  }
  result.warnings.push_back(std::format(
      "elastic slack price base = {} USD/MWh (no VOLL: hard demand) under "
      "method = '{}': {}; VOLL is absent or below 1 USD/MWh, so the SDDP "
      "elastic slacks use the fallback price {} USD/MWh x energy factor; "
      "demand curtailment is unchanged",
      PlanningOptionsLP::voll_fallback_price,
      enum_name(method),
      where,
      PlanningOptionsLP::voll_fallback_price));
}

/// `seepage_mode = exact_mip` adds binaries: it needs `method =
/// monolithic`.  An SDDP phase LP must hold no integer variable (it must
/// match the PLP LP and keep valid Benders cuts; use `convex_hull`
/// there).  Refused under `sddp` / `cascade` for the global
/// `model_options` (when it reaches a piecewise seepage through
/// `seepage_mode_reservoirs`) and, under `cascade`, for the cascade base
/// and every level's `model_options` overlay.  No silent fallback.
void check_seepage_exact_mip(ValidationResult& result, const Planning& planning)
{
  const auto method = planning.options.method.value_or(MethodType::monolithic);
  if (method == MethodType::monolithic) {
    return;
  }
  const auto is_exact = [](const ModelOptions& mo)
  {
    return mo.seepage_mode
        && enum_from_name<SeepageMode>(*mo.seepage_mode)
        == SeepageMode::exact_mip;
  };
  const auto& sys = planning.system;
  const bool piecewise = std::ranges::any_of(
      sys.reservoir_seepage_array,
      [](const auto& seep) { return !seep.segments.empty(); });
  if (!piecewise) {
    return;  // no piecewise seepage: the mode adds no binary anywhere
  }
  const auto refuse = [&](std::string_view where)
  {
    result.errors.push_back(std::format(
        "{}.seepage_mode = exact_mip adds integer variables, which an SDDP "
        "phase LP must not have (method = '{}'); exact_mip needs method = "
        "'monolithic'.  Use convex_hull (LP, fixed rows, valid Benders cuts) "
        "under SDDP / cascade",
        where,
        enum_name(method)));
  };

  // The global mode: only when it reaches a piecewise seepage (scope).
  const auto& mopts = planning.options.model_options;
  if (is_exact(mopts)) {
    const bool reaches = std::ranges::any_of(
        sys.reservoir_seepage_array,
        [&](const auto& seep)
        {
          const auto* res = find_reservoir(sys.reservoir_array, seep.reservoir);
          return !seep.segments.empty() && res != nullptr
              && effective_seepage_mode(
                     SeepageMode::exact_mip,
                     mopts.seepage_mode_reservoirs,
                     res->uid,
                     res->name,
                     PlanningOptionsLP::default_seepage_mode.value())
              == SeepageMode::exact_mip;
        });
    if (reaches) {
      refuse("model_options");
    }
  }
  // Every cascade level runs SDDP: the cascade base and each level's
  // model_options overlay.
  if (method != MethodType::cascade) {
    return;
  }
  const auto& copts = planning.options.cascade_options;
  if (is_exact(copts.model_options)) {
    refuse("cascade_options.model_options");
  }
  for (const auto& [i, level] : enumerate(copts.level_array)) {
    if (level.model_options && is_exact(*level.model_options)) {
      refuse(std::format("cascade_options.level_array.{}.model_options", i));
    }
  }
}

/// Validate range constraints on simulation parameters.
[[nodiscard]] std::optional<double> scalar_segment_cost(
    const FailSegment& seg) noexcept
{
  if (seg.cost) {
    if (const auto* v = std::get_if<Real>(&*seg.cost)) {
      return *v;
    }
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<double> scalar_segment_cost(
    const ScalarFailSegment& seg) noexcept
{
  return seg.cost;
}

/// Validate one stepwise demand-failure curve (`Demand.fail_segments` or
/// `model_options.demand_fail_segments`).  `owner` labels the messages.
template<typename Segment>
void check_fail_segment_list(ValidationResult& result,
                             std::span<const Segment> segs,
                             std::string_view owner)
{
  if (segs.empty()) {
    return;
  }
  if (segs.size() > max_fail_segments) {
    result.errors.push_back(
        std::format("{}: fail_segments has {} segments (max {})",
                    owner,
                    segs.size(),
                    max_fail_segments));
  }
  double cum = 0.0;
  std::optional<double> prev_cost;
  bool warned_decreasing = false;
  for (std::size_t k = 0; k < segs.size(); ++k) {
    const auto& seg = segs[k];
    const bool last = (k + 1 == segs.size());
    if (seg.fraction) {
      if (*seg.fraction <= 0.0 || *seg.fraction > 1.0) {
        result.errors.push_back(
            std::format("{}: fail_segments[{}].fraction = {} must be in (0, 1]",
                        owner,
                        k,
                        *seg.fraction));
      }
      cum += *seg.fraction;
    } else if (!last) {
      result.errors.push_back(std::format(
          "{}: fail_segments[{}].fraction is required (only the last "
          "segment may be open)",
          owner,
          k));
    } else if (cum >= 1.0 - 1e-9) {
      result.errors.push_back(std::format(
          "{}: open last fail segment is empty (previous fractions sum to "
          "{})",
          owner,
          cum));
    }
    if (!seg.cost) {
      result.errors.push_back(
          std::format("{}: fail_segments[{}].cost is required", owner, k));
      continue;
    }
    if (const auto scalar = scalar_segment_cost(seg)) {
      if (prev_cost && *scalar < *prev_cost && !warned_decreasing) {
        result.warnings.push_back(std::format(
            "{}: fail_segments costs decrease at segment {} ({} < {}); the "
            "LP curtails the cheapest segment first regardless of order "
            "(non-convex curves are not representable)",
            owner,
            k,
            *scalar,
            *prev_cost));
        warned_decreasing = true;
      }
      prev_cost = scalar;
    }
  }
  if (cum > 1.0 + 1e-9) {
    result.errors.push_back(
        std::format("{}: fail_segments fractions sum to {} (> 1)", owner, cum));
  }
}

void check_fail_segments(ValidationResult& result, const Planning& planning)
{
  const auto& global = planning.options.model_options.demand_fail_segments;
  if (global) {
    check_fail_segment_list(result,
                            std::span<const ScalarFailSegment> {*global},
                            "model_options.demand_fail_segments");
  }
  const auto& sys = planning.system;
  std::unordered_set<Uid> seg_uids;
  std::unordered_set<std::string_view> seg_names;
  for (const auto& dem : sys.demand_array) {
    if (dem.sink_price && (dem.fcost || !dem.fail_segments.empty())) {
      result.warnings.push_back(std::format(
          "Demand '{}': sink_price set; fcost / fail_segments are ignored "
          "(a sink has no failure variable)",
          dem.name));
    }
    if (dem.fail_segments.empty()) {
      continue;
    }
    const auto owner = std::format("Demand '{}'", dem.name);
    check_fail_segment_list(
        result, std::span<const FailSegment> {dem.fail_segments}, owner);
    if (dem.fcost) {
      result.warnings.push_back(std::format(
          "{}: both fcost and fail_segments set; fail_segments takes "
          "precedence",
          owner));
    }
    if (dem.forced.value_or(false)) {
      result.warnings.push_back(std::format(
          "{}: forced demand ignores fail_segments (no curtailment)", owner));
    }
    if (dem.fail_segments.size() > 1) {
      seg_uids.insert(dem.uid);
      seg_names.insert(dem.name);
    }
  }
  const auto is_seg = [&](const SingleId& sid)
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      return seg_uids.contains(*u);
    }
    return seg_names.contains(std::get<Name>(sid));
  };
  for (const auto& dp : sys.demand_profile_array) {
    if (is_seg(dp.demand)) {
      result.errors.push_back(std::format(
          "DemandProfile '{}': demand {} uses fail_segments (not supported "
          "with a DemandProfile)",
          dp.name,
          format_single_id(dp.demand)));
    }
  }
  for (const auto& conv : sys.converter_array) {
    if (is_seg(conv.demand)) {
      result.errors.push_back(std::format(
          "Converter '{}': demand {} uses fail_segments (a converter "
          "charge demand must be a single load column)",
          conv.name,
          format_single_id(conv.demand)));
    }
  }
}

void check_ranges(ValidationResult& result, const Planning& planning)
{
  const auto& sim = planning.simulation;

  // Block duration > 0
  for (const auto& blk : sim.block_array) {
    if (blk.duration <= 0.0) {
      result.errors.push_back(std::format(
          "Block uid={}: duration ({}) must be > 0", blk.uid, blk.duration));
    }
  }

  // Stage count_block > 0 and [first_block, first_block + count_block)
  // inside block_array (count_block unset = every remaining block).
  // period_hours (the real length of the sampled period) > 0 and finite:
  // it rescales every block to its real time step, so 0 / < 0 would
  // zero / flip ramps, min up / down times and the daily cycles.
  const auto n_blocks = sim.block_array.size();
  for (const auto& stg : sim.stage_array) {
    if (const auto ph = stg.period_hours; ph && !is_finite_positive(*ph)) {
      result.errors.push_back(
          std::format("Stage uid={}: period_hours ({}) must be finite and > 0",
                      stg.uid,
                      *ph));
    }
    if (stg.count_block == 0) {
      result.errors.push_back(
          std::format("Stage uid={}: count_block must be > 0", stg.uid));
    } else if (stg.first_block >= n_blocks) {
      result.errors.push_back(
          std::format("Stage uid={}: first_block ({}) is out of range: "
                      "block_array has {} block(s)",
                      stg.uid,
                      stg.first_block,
                      n_blocks));
    } else if (stg.count_block != std::dynamic_extent
               && stg.count_block > n_blocks - stg.first_block)
    {
      result.errors.push_back(
          std::format("Stage uid={}: first_block ({}) + count_block ({}) "
                      "exceeds block_array size ({})",
                      stg.uid,
                      stg.first_block,
                      stg.count_block,
                      n_blocks));
    }
  }

  if (const auto& rf = planning.options.model_options.ramp_formula;
      rf && *rf != "backward" && *rf != "central2")
  {
    result.errors.push_back(std::format(
        "model_options.ramp_formula '{}' must be 'backward' or 'central2'",
        *rf));
  }

  if (planning.options.model_options.ramp_formula.value_or("") == "central2") {
    result.warnings.emplace_back(
        "model_options.ramp_formula 'central2' is not recommended: the "
        "central derivative is a convex combination of the two adjacent "
        "interval slopes, so zig-zag dispatch passes the ramp rows; use "
        "the default 'backward'");
  }

  {
    const auto check_integration =
        [&](std::string_view what, const OptName& value)
    {
      if (value && !StorageIntegration::is_valid(*value)) {
        result.errors.push_back(
            std::format("{} '{}' must be 'block' (alias 'cc' / "
                        "'clenshaw_curtis'), 'trapezoid', 'lg4', 'lg6', "
                        "'lg4_pos' or 'lg6_pos'",
                        what,
                        *value));
      }
    };
    const auto& mo = planning.options.model_options;
    check_integration("model_options.storage_integration",
                      mo.storage_integration);
    check_integration("model_options.reservoir_storage_integration",
                      mo.reservoir_storage_integration);
    check_integration("model_options.battery_storage_integration",
                      mo.battery_storage_integration);
    for (const auto& rsv : planning.system.reservoir_array) {
      check_integration(
          std::format("Reservoir '{}': storage_integration", rsv.name),
          rsv.storage_integration);
    }
    const auto check_spill_mode =
        [&](std::string_view what, const OptName& value)
    {
      if (value && !enum_from_name<SpillMode>(*value)) {
        result.errors.push_back(
            std::format("{} '{}' must be 'free', 'overflow' or 'overflow_mip'",
                        what,
                        *value));
      }
    };
    check_spill_mode("model_options.reservoir_spill_mode",
                     mo.reservoir_spill_mode);
    for (const auto& rsv : planning.system.reservoir_array) {
      check_spill_mode(std::format("Reservoir '{}': spill_mode", rsv.name),
                       rsv.spill_mode);
      if (rsv.spill_crest && *rsv.spill_crest < 0.0) {
        result.errors.push_back(
            std::format("Reservoir '{}': spill_crest {} must be >= 0",
                        rsv.name,
                        *rsv.spill_crest));
      }
    }
    for (const auto& bat : planning.system.battery_array) {
      check_integration(
          std::format("Battery '{}': storage_integration", bat.name),
          bat.storage_integration);
    }
  }

  // emin ramp from eini (emin_ramp.hpp): names, the rate of mode `rate`,
  // `eini` present; and the cheap warning for a strict hard floor that
  // starts above eini with no ramp (inline emin only: a file-backed emin
  // is not read here).
  {
    const auto& mo = planning.options.model_options;
    if (mo.emin_ramp && !enum_from_name<EminRamp>(*mo.emin_ramp)) {
      result.errors.push_back(
          std::format("model_options.emin_ramp '{}' must be 'none' or "
                      "'from_eini'",
                      *mo.emin_ramp));
    }
    const bool strict = mo.strict_storage_emin.value_or(
        PlanningOptionsLP::default_strict_storage_emin.value());
    const auto global_ramp = mo.emin_ramp.has_value()
        ? enum_from_name<EminRamp>(*mo.emin_ramp).value_or(EminRamp::none)
        : PlanningOptionsLP::default_emin_ramp.value();
    for (const auto& rsv : planning.system.reservoir_array) {
      if (rsv.emin_ramp && !enum_from_name<EminRamp>(*rsv.emin_ramp)) {
        result.errors.push_back(
            std::format("Reservoir '{}': emin_ramp '{}' must be 'none' or "
                        "'from_eini'",
                        rsv.name,
                        *rsv.emin_ramp));
        continue;
      }
      if (rsv.emin_ramp_mode
          && !enum_from_name<EminRampMode>(*rsv.emin_ramp_mode))
      {
        result.errors.push_back(
            std::format("Reservoir '{}': emin_ramp_mode '{}' must be 'rate' "
                        "or 'inflow'",
                        rsv.name,
                        *rsv.emin_ramp_mode));
        continue;
      }
      if (rsv.emin_ramp_rate && !(*rsv.emin_ramp_rate > 0.0)) {
        result.errors.push_back(
            std::format("Reservoir '{}': emin_ramp_rate = {} must be > 0",
                        rsv.name,
                        *rsv.emin_ramp_rate));
      }
      const auto ramp = rsv.emin_ramp.has_value()
          ? enum_from_name<EminRamp>(*rsv.emin_ramp).value_or(EminRamp::none)
          : global_ramp;
      const bool rate_mode = rsv.emin_ramp_mode
          ? *rsv.emin_ramp_mode == "rate"
          : rsv.emin_ramp_rate.has_value();
      if (ramp == EminRamp::from_eini) {
        if (rsv.emin_ramp_mode && rate_mode && !rsv.emin_ramp_rate) {
          result.errors.push_back(std::format(
              "Reservoir '{}': emin_ramp_mode 'rate' needs emin_ramp_rate",
              rsv.name));
        }
        if (!rsv.eini && rsv.emin_ramp) {
          result.warnings.push_back(std::format(
              "Reservoir '{}': emin_ramp 'from_eini' without 'eini' has no "
              "effect (the ramp starts at eini)",
              rsv.name));
        }
        continue;
      }
      if (!strict || !rsv.eini) {
        continue;
      }
      const auto emins = inline_values(rsv.emin);
      if (!emins.empty() && *rsv.eini < emins.front() - 1e-9) {
        result.warnings.push_back(std::format(
            "Reservoir '{}': eini = {} is below emin = {} with "
            "strict_storage_emin = true and no emin ramp: the first blocks "
            "are infeasible unless the reservoir can fill at once.  Set "
            "emin_ramp = 'from_eini' (or model_options.emin_ramp) for the "
            "deliverable floor",
            rsv.name,
            *rsv.eini,
            emins.front()));
      }
    }
    // `efin` is an end-of-horizon TARGET; `emin` at the last block is
    // the PHYSICAL floor vmin (e.g. the turbine intake level).  `efin
    // >= vmin` is an input invariant: a lower efin is treated as vmin by
    // StorageLP (the terminal row never asks for less than the floor).
    // Inline values only (a file-backed emin is not read here).
    for (const auto& rsv : planning.system.reservoir_array) {
      const auto emins = inline_values(rsv.emin);
      if (!rsv.efin || emins.empty()) {
        continue;
      }
      const double vmin_last = emins.back();
      if (*rsv.efin < vmin_last - (1e-9 * std::max(1.0, std::abs(vmin_last)))) {
        result.warnings.push_back(std::format(
            "Reservoir '{}': efin = {} is below vmin (emin of the last "
            "block) = {}: efin >= vmin is an input invariant, efin is "
            "treated as vmin",
            rsv.name,
            *rsv.efin,
            vmin_last));
      }
    }
  }

  // Stage.sampling: "block" | "point"; point stages need increasing node
  // times Block.time on every block.
  for (const auto& stg : sim.stage_array) {
    if (!stg.sampling) {
      continue;
    }
    if (*stg.sampling != "block" && *stg.sampling != "point") {
      result.errors.push_back(
          std::format("Stage uid={}: sampling '{}' must be 'block' or 'point'",
                      stg.uid,
                      *stg.sampling));
      continue;
    }
    if (*stg.sampling != "point") {
      continue;
    }
    const auto [first, last] = stage_block_range(stg, sim.block_array.size());
    double prev = -std::numeric_limits<double>::infinity();
    for (std::size_t b = first; b < last; ++b) {
      const auto& t = sim.block_array[b].time;
      if (!t || *t <= prev || *t < 0.0) {
        result.errors.push_back(std::format(
            "Stage uid={}: sampling 'point' needs strictly increasing, "
            "non-negative Block.time on every block (block uid={})",
            stg.uid,
            sim.block_array[b].uid));
        break;
      }
      prev = *t;
    }
    // Every node must lie inside its cell [τ_{k−1}, τ_k], τ_k = Σ_{j≤k}
    // w_j (real durations: scaled to `period_hours` when set) — the
    // durations are the quadrature weights of the node set and all
    // duration logic (UC periods, days, windows) groups these cells.
    double wsum = 0.0;
    for (std::size_t b = first; b < last; ++b) {
      wsum += sim.block_array[b].duration;
    }
    const double period = stg.period_hours.value_or(0.0);
    const double scale = (stg.period_hours && wsum > 0.0) ? period / wsum : 1.0;
    const double tol = 1e-9 * std::max(1.0, wsum * scale);
    double tau = 0.0;
    for (std::size_t b = first; b < last; ++b) {
      const auto& blk = sim.block_array[b];
      const double lo = tau;
      tau += blk.duration * scale;
      if (blk.time && (*blk.time < lo - tol || *blk.time > tau + tol)) {
        result.errors.push_back(std::format(
            "Stage uid={}: point node time {} of block uid={} lies outside "
            "its cell [{}, {}] (cells are the cumulative block durations, "
            "the quadrature weights of the nodes)",
            stg.uid,
            *blk.time,
            blk.uid,
            lo,
            tau));
        break;
      }
    }
    // A periodic grid whose last node is the period end repeats node 0
    // (t_N ≡ t_0): drop node N and add its weight to node 0.
    if (stg.period_hours && last >= first + 3) {
      const auto& t_first = sim.block_array[first].time;
      const auto& t_last = sim.block_array[last - 1].time;
      if (t_first && t_last
          && std::abs(t_last.value_or(0.0) - t_first.value_or(0.0) - period)
              < 1e-9 * std::max(1.0, period))
      {
        result.warnings.push_back(std::format(
            "Stage uid={}: the last point node is the period end "
            "(t_N = t_0 + period_hours): it repeats node 0 of the cycle; "
            "drop it and add its weight to node 0",
            stg.uid));
      }
    }
  }

  // Daily-cycle batteries: every stage closes with efin == eini and the
  // stages of a phase are chained, so the level at each stage boundary of
  // the first phase equals the battery's `eini`.  A stage whose emax at
  // its first / last block is below eini (retired or mothballed unit with
  // emax = 0) makes the LP infeasible at its `storage_close` row — report
  // it here, naming the battery and the stage, instead of a bare
  // presolve infeasibility.  Skipped with cycle groups (weighted closure).
  {
    const bool any_group = std::ranges::any_of(
        sim.stage_array,
        [](const auto& st) { return st.cycle_group.has_value(); });
    std::size_t chain_end = sim.stage_array.size();
    if (!sim.phase_array.empty()) {
      const auto& ph = sim.phase_array.front();
      if (ph.count_stage != std::dynamic_extent) {
        chain_end = std::min(chain_end, ph.first_stage + ph.count_stage);
      }
    }
    constexpr double tol = 1e-9;
    // `periodic_storage`: the start level of a periodic stage is free
    // (no chain), so those stages are not checked.
    const bool periodic_storage =
        planning.options.model_options.periodic_storage.value_or(
            PlanningOptionsLP::default_periodic_storage);
    for (const auto& bat : planning.system.battery_array) {
      if (any_group || !bat.daily_cycle.value_or(true) || !bat.eini
          || !bat.emax)
      {
        continue;
      }
      const auto eini = bat.eini.value_or(0.0);
      const auto emax = bat.emax.value_or(
          std::remove_cvref_t<decltype(bat.emax)>::value_type {});
      const auto* rows = std::get_if<std::vector<std::vector<double>>>(&emax);
      const auto* scalar = std::get_if<double>(&emax);
      for (std::size_t i = 0; i < chain_end; ++i) {
        if (periodic_storage && sim.stage_array[i].is_periodic()) {
          continue;
        }
        double cap = 0.0;
        if (scalar != nullptr) {
          cap = *scalar;
        } else if (rows != nullptr && i < rows->size() && !(*rows)[i].empty()) {
          cap = std::min((*rows)[i].front(), (*rows)[i].back());
        } else {
          break;  // file schedule / short table: not checked here
        }
        if (eini > cap + tol) {
          result.errors.push_back(std::format(
              "Battery '{}': daily_cycle chains eini={} to every stage "
              "boundary, but stage uid={} has emax={} at its first/last "
              "block (retired or zero-capacity stage): the LP is "
              "infeasible at its storage_close row.  Lower eini to {} or "
              "set daily_cycle=false",
              bat.name,
              eini,
              sim.stage_array[i].uid,
              cap,
              cap));
          break;
        }
      }
    }
  }

  // Storage cycle groups: positive weight; a group is a run of
  // consecutive stages that does not cross a phase boundary.
  {
    std::vector<std::size_t> phase_of(sim.stage_array.size(), 0);
    for (std::size_t p = 0; p < sim.phase_array.size(); ++p) {
      const auto& ph = sim.phase_array[p];
      const auto last = std::min(sim.stage_array.size(),
                                 ph.count_stage == std::dynamic_extent
                                     ? sim.stage_array.size()
                                     : ph.first_stage + ph.count_stage);
      for (auto i = ph.first_stage; i < last; ++i) {
        phase_of[i] = p;
      }
    }
    std::vector<Int> closed;  // groups already started
    for (std::size_t i = 0; i < sim.stage_array.size(); ++i) {
      const auto& stg = sim.stage_array[i];
      if (stg.cycle_weight.value_or(1.0) <= 0.0) {
        result.errors.push_back(
            std::format("Stage uid={}: cycle_weight ({}) must be > 0",
                        stg.uid,
                        stg.cycle_weight.value_or(0.0)));
      }
      if (!stg.cycle_group) {
        continue;
      }
      const auto grp = *stg.cycle_group;
      const bool continues =
          i > 0 && sim.stage_array[i - 1].cycle_group == stg.cycle_group;
      if (continues && phase_of[i - 1] != phase_of[i]) {
        result.errors.push_back(
            std::format("Stage uid={}: cycle_group {} crosses a phase boundary",
                        stg.uid,
                        grp));
      }
      if (!continues) {
        if (std::ranges::contains(closed, grp)) {
          result.errors.push_back(std::format(
              "Stage uid={}: cycle_group {} is not a run of consecutive "
              "stages",
              stg.uid,
              grp));
        }
        closed.push_back(grp);
      }
    }
  }

  // Generator capacity non-negative (warning only)
  for (const auto& gen : planning.system.generator_array) {
    if (gen.capacity.has_value()) {
      const auto& cap = gen.capacity.value();
      if (std::holds_alternative<Real>(cap) && std::get<Real>(cap) < 0.0) {
        result.warnings.push_back(
            std::format("Generator '{}': capacity ({}) is negative",
                        gen.name,
                        std::get<Real>(cap)));
      }
    }
  }
}

/// Validate that every UID listed in `phase.apertures` resolves to an
/// entry in `simulation.aperture_array`.
///
/// Pre-fix history: silent fallback at runtime — phases with
/// dangling aperture UIDs would emit
/// `SDDP Aperture [...]: source_scenario X not found and no aperture
/// cache, skipping` for each broken reference, then proceed with the
/// remaining apertures.  Easy to misread as expected behaviour
/// (see the original the large hydrothermal case configuration where 2 of 16
/// per-phase aperture UIDs referenced uids 1 and 2 but the global
/// `aperture_array` defined uids 51..66 only).  Surfacing this as a
/// validation error catches the input-data bug at parse time, before
/// the SDDP run silently quietly drops cuts.
void check_aperture_references(ValidationResult& result,
                               const Planning& planning)
{
  const auto& sim = planning.simulation;

  // Build a set of aperture UIDs declared in the global array.
  // Empty aperture_array is fine — it disables apertures globally.
  if (sim.aperture_array.empty()) {
    return;
  }

  std::vector<int> known_uids;
  known_uids.reserve(sim.aperture_array.size());
  for (const auto& ap : sim.aperture_array) {
    known_uids.push_back(ap.uid);
  }
  std::ranges::sort(known_uids);

  for (const auto& ph : sim.phase_array) {
    if (ph.apertures.empty()) {
      continue;
    }
    for (const auto& uid : ph.apertures) {
      const auto u = uid;
      if (!std::ranges::binary_search(known_uids, u)) {
        result.errors.push_back(std::format(
            "Phase uid={}: aperture uid={} listed in `apertures` does not "
            "exist in `simulation.aperture_array` (declared uids range from "
            "{} to {}).  Either add the aperture definition or remove the "
            "uid from this phase's list.",
            ph.uid,
            u,
            known_uids.front(),
            known_uids.back()));
      }
    }
  }
}

/// `Phase::aperture_probabilities`: parallel to `Phase::apertures` (same
/// length), every value finite and non-negative, positive sum.  Hard
/// errors: a malformed list would silently reweight the backward
/// expectation.
void check_phase_aperture_probabilities(ValidationResult& result,
                                        const Planning& planning)
{
  for (const auto& ph : planning.simulation.phase_array) {
    const auto& probs = ph.aperture_probabilities;
    if (probs.empty()) {
      continue;
    }
    if (probs.size() != ph.apertures.size()) {
      result.errors.push_back(std::format(
          "Phase uid={}: `aperture_probabilities` has {} entries but "
          "`apertures` has {}; the two lists are parallel (one weight per "
          "listed aperture) and must have the same length.",
          ph.uid,
          probs.size(),
          ph.apertures.size()));
      continue;
    }
    double sum = 0.0;
    bool bad = false;
    for (std::size_t i = 0; i < probs.size(); ++i) {
      const double w = probs[i];
      if (!std::isfinite(w) || w < 0.0) {
        result.errors.push_back(std::format(
            "Phase uid={}: `aperture_probabilities[{}]` = {} (aperture "
            "uid={}) must be finite and non-negative.",
            ph.uid,
            i,
            w,
            ph.apertures[i]));
        bad = true;
        continue;
      }
      sum += w;
    }
    if (!bad && !(sum > 0.0)) {
      result.errors.push_back(std::format(
          "Phase uid={}: `aperture_probabilities` sum to {}; at least one "
          "aperture needs a positive weight.",
          ph.uid,
          sum));
    }
  }
}

/// Wetness-order safeguard for `num_apertures` sub-selection (gtopt
/// 1.4.0).  `head` / `tail` / `stride` assume each phase's aperture list is
/// written wettest → driest (the documented contract; `plp2gtopt` sorts it
/// that way).  An arbitrary-order list silently makes `head` train on the
/// DRIEST opening as if it were the wettest — the warmup solves the wrong
/// hydrology and every downstream level inherits the invalid cuts
/// (gtopt_upme_e12: LB 3× UB from exactly this).
///
/// When sub-selection is active (0 < num_apertures < list length), the
/// check scores each listed aperture by its per-phase inflow energy —
/// Σ `Flow.discharge` over the phase's (stage, block) cells, weighted by
/// block duration, indexed by the aperture's `source_scenario` — and warns
/// once per offending phase when the picked extreme (`head`: the first
/// entry; `tail`: the last; `stride` with N ≥ 2: both ends) is not the
/// wetness extreme.  Purely advisory: the selection itself is NEVER
/// changed (validated cases depend on the file order).
///
/// Scope: only inflows given as inline per-scenario `[scenario][stage]
/// [block]` arrays are scored; a phase with any file-backed (or
/// unresolvable) active inflow is skipped silently — a partial ranking
/// could mis-order apertures and nag about a correct file.  Phases whose
/// inflows are all scenario-invariant (scalar / per-(stage, block) arrays)
/// carry no order information and are skipped too.
void check_aperture_order_wetness(ValidationResult& result,
                                  const Planning& planning)
{
  const auto& sim = planning.simulation;
  const auto& sys = planning.system;
  if (sim.phase_array.empty() || sim.scenario_array.empty()) {
    return;
  }

  // Scope of the check: the global sddp_options plus every cascade level
  // (a level can override num_apertures / aperture_selection_mode via its
  // own sddp_options; `aperture_order_check` is global today).
  struct Scope
  {
    std::optional<int> num {};  // effective num_apertures
    std::string mode {};  // effective aperture_selection_mode (raw name)
    std::string label;
  };
  std::vector<Scope> scopes;
  const auto& global_sddp = planning.options.sddp_options;
  const auto global_mode =
      global_sddp.aperture_selection_mode.value_or(std::string {"head"});
  scopes.push_back(Scope {
      .num = global_sddp.num_apertures,
      .mode = global_mode,
      .label = "sddp_options",
  });
  for (const auto& level : planning.options.cascade_options.level_array) {
    if (level.sddp_options.has_value()) {
      scopes.push_back(Scope {
          .num = level.sddp_options->num_apertures.has_value()
              ? level.sddp_options->num_apertures
              : global_sddp.num_apertures,
          .mode =
              level.sddp_options->aperture_selection_mode.value_or(global_mode),
          .label = std::format("cascade level '{}'",
                               level.name.value_or(std::string {"?"})),
      });
    }
  }

  // Scenario uid → position in `scenario_array` (positions index the
  // inline [scenario] axis of an STB array — the same convention the
  // LP-side schedule lookup uses).
  const auto scen_pos = [&sim](Uid uid) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < sim.scenario_array.size(); ++i) {
      if (sim.scenario_array[i].uid == uid) {
        return i;
      }
    }
    return std::nullopt;
  };

  // Scorable inflow flows: active inflows whose discharge is an inline
  // per-scenario 3-D array.  Scalar / per-(stage, block) arrays are
  // scenario-invariant (no ranking information); any file-backed active
  // inflow makes the ranking unknowable → the whole check is skipped.
  using Vec3D = std::vector<std::vector<std::vector<Real>>>;
  std::vector<const Vec3D*> flows;
  bool file_backed_inflow = false;
  for (const auto& flow : sys.flow_array) {
    if (!flow.is_input()) {
      continue;
    }
    if (flow.active.has_value()) {
      if (const auto* flag = std::get_if<IntBool>(&*flow.active);
          flag != nullptr && *flag == 0)
      {
        continue;
      }
    }
    if (!flow.discharge.has_value()) {
      continue;
    }
    if (const auto* data = std::get_if<Vec3D>(&*flow.discharge)) {
      flows.push_back(data);
    } else if (std::holds_alternative<FileSched>(*flow.discharge)) {
      file_backed_inflow = true;
    }
  }
  if (flows.empty() || file_backed_inflow) {
    SPDLOG_DEBUG(
        "aperture_order_wetness: skipped ({} inline per-scenario inflow(s), "
        "file-backed inflow: {})",
        flows.size(),
        file_backed_inflow);
    return;
  }

  // Aperture uid → source scenario position.
  const auto ap_scen_pos = [&sim,
                            &scen_pos](Uid ap_uid) -> std::optional<std::size_t>
  {
    const auto it = std::ranges::find_if(sim.aperture_array,
                                         [ap_uid](const Aperture& ap)
                                         { return ap.uid == ap_uid; });
    if (it == sim.aperture_array.end() || !it->is_active()) {
      return std::nullopt;
    }
    return scen_pos(it->source_scenario);
  };

  // Per-phase inflow energy of one aperture (its source scenario's
  // position).  False → unscorable (any index out of range: the arrays do
  // not cover this phase/scenario, so a ranking would be guesswork).
  const auto phase_wetness =
      [&sim, &flows](const Phase& ph, std::size_t src_pos, double& out)
  {
    const auto nstages = sim.stage_array.size();
    const auto first =
        std::min<std::size_t>(ph.first_stage, nstages);  // NOLINT
    const auto last = ph.count_stage == std::dynamic_extent
        ? nstages
        : std::min<std::size_t>(ph.first_stage + ph.count_stage, nstages);
    double total = 0.0;
    for (std::size_t t = first; t < last; ++t) {
      const auto& stg = sim.stage_array[t];
      const auto nblocks = sim.block_array.size();
      const auto bfirst = std::min<std::size_t>(stg.first_block, nblocks);
      const auto blast =
          std::min<std::size_t>(stg.first_block + stg.count_block, nblocks);
      for (std::size_t b = bfirst; b < blast; ++b) {
        const double dur = sim.block_array[b].duration;
        for (const auto* data : flows) {
          if (src_pos >= data->size() || t >= (*data)[src_pos].size()
              || b - bfirst >= (*data)[src_pos][t].size())
          {
            return false;
          }
          total += dur * (*data)[src_pos][t][b - bfirst];
        }
      }
    }
    out = total;
    return true;
  };

  constexpr double rel_tol = 1e-6;

  const auto global_check =
      PlanningOptionsLP(planning.options).sddp_aperture_order_check();
  if (global_check == ApertureOrderCheck::off) {
    return;
  }
  for (const auto& scope : scopes) {
    const auto mode = enum_from_name<ApertureSelectionMode>(scope.mode)
                          .value_or(ApertureSelectionMode::head);
    if (!scope.num.has_value() || *scope.num <= 0) {
      continue;  // no sub-selection
    }
    const auto n = static_cast<std::size_t>(*scope.num);

    for (const auto& ph : sim.phase_array) {
      // Effective per-phase list: explicit phase.apertures, else the
      // global aperture_array order (the runtime fallback).
      std::vector<Uid> list;
      if (!ph.apertures.empty()) {
        list.assign(ph.apertures.begin(), ph.apertures.end());
      } else if (!sim.aperture_array.empty()) {
        for (const auto& ap : sim.aperture_array) {
          if (ap.is_active()) {
            list.push_back(ap.uid);
          }
        }
      } else {
        continue;
      }
      if (list.size() <= n) {
        continue;  // no truncation
      }

      std::vector<double> wet;
      wet.reserve(list.size());
      bool scorable = true;
      for (const auto ap_uid : list) {
        const auto pos = ap_scen_pos(ap_uid);
        double w = 0.0;
        if (!pos.has_value() || !phase_wetness(ph, *pos, w)) {
          scorable = false;
          break;
        }
        wet.push_back(w);
      }
      if (!scorable) {
        continue;
      }
      const auto [min_it, max_it] = std::ranges::minmax_element(wet);
      const double min_w = *min_it;
      const double max_w = *max_it;
      if (!(max_w > 0.0) || max_w - min_w <= rel_tol * std::max(1.0, max_w)) {
        continue;  // no wetness spread: order cannot matter
      }

      const auto warn = [&](std::string_view mode_name,
                            Uid picked,
                            std::string_view extreme,
                            Uid extreme_ap,
                            double picked_w,
                            double extreme_w)
      {
        result.warnings.push_back(std::format(
            "Phase uid={}: {} with num_apertures={} assumes Phase.apertures "
            "is ordered wettest→driest, but it selects aperture uid={} "
            "({:.4g}× the {} aperture uid={}, inflow energy {:.6g} vs "
            "{:.6g}): the warmup would train on the wrong hydrology.  Sort "
            "Phase.apertures by per-phase inflow energy ({}), or silence "
            "with sddp_options.aperture_order_check=\"off\".",
            ph.uid,
            mode_name,
            n,
            picked,
            extreme_w > 0.0 ? picked_w / extreme_w : 0.0,
            extreme,
            extreme_ap,
            picked_w,
            extreme_w,
            scope.label));
      };

      switch (mode) {
        case ApertureSelectionMode::head:
          if (wet.front() < max_w * (1.0 - rel_tol)) {
            warn("aperture_selection_mode='head'",
                 list.front(),
                 "wettest",
                 list[static_cast<std::size_t>(
                     std::ranges::distance(wet.begin(), max_it))],
                 wet.front(),
                 max_w);
          }
          break;
        case ApertureSelectionMode::tail:
          if (wet.back() > min_w * (1.0 + rel_tol)) {
            warn("aperture_selection_mode='tail'",
                 list.back(),
                 "driest",
                 list[static_cast<std::size_t>(
                     std::ranges::distance(wet.begin(), min_it))],
                 wet.back(),
                 min_w);
          }
          break;
        case ApertureSelectionMode::stride:
          if (n == 1) {
            break;  // the single stride pick is the middle: order-free
          }
          if (wet.front() < max_w * (1.0 - rel_tol)) {
            warn("aperture_selection_mode='stride'",
                 list.front(),
                 "wettest",
                 list[static_cast<std::size_t>(
                     std::ranges::distance(wet.begin(), max_it))],
                 wet.front(),
                 max_w);
          }
          if (wet.back() > min_w * (1.0 + rel_tol)) {
            warn("aperture_selection_mode='stride'",
                 list.back(),
                 "driest",
                 list[static_cast<std::size_t>(
                     std::ranges::distance(wet.begin(), min_it))],
                 wet.back(),
                 min_w);
          }
          break;
      }
    }
  }
}

/// Validate structural completeness.
void check_completeness(ValidationResult& result, const Planning& planning)
{
  if (planning.system.bus_array.empty()) {
    result.errors.emplace_back("System has no buses defined");
  }

  if (planning.simulation.block_array.empty()) {
    result.errors.emplace_back("Simulation has no blocks defined");
  }

  if (planning.simulation.stage_array.empty()) {
    result.errors.emplace_back("Simulation has no stages defined");
  }
}

/// Tolerance for probability sum comparison.
constexpr double prob_tolerance = 1e-6;

/// A probability total outside [0.5, 2] is far enough from 1.0 to look
/// like representative-period weights (e.g. day counts) rather than
/// probabilities.
constexpr double prob_far_low = 0.5;
constexpr double prob_far_high = 2.0;

/// Format relative scene weights as "w1/w2/..." (first few scenes only).
[[nodiscard]] std::string format_scene_weights(std::span<const double> sums,
                                               double total)
{
  constexpr std::size_t max_shown = 8;
  std::string out;
  for (const auto [i, s] : gtopt::compat::enumerate(sums)) {
    if (std::cmp_greater_equal(i, max_shown)) {
      out += std::format("/... ({} scenes)", sums.size());
      break;
    }
    out += std::format("{}{:.6f}", i == 0 ? "" : "/", s / total);
  }
  return out;
}

/// Check and optionally rescale scenario probabilities.
///
/// Scenario `probability_factor` values are GLOBAL probabilities: the
/// weight of a scene is the sum of its scenarios' factors (see
/// `compute_scene_weights` / `SceneLP::probability_factor`).  When the
/// total over all scenes is not 1.0 a warning is always emitted and,
/// unless `probability_rescale = none`, the values are rescaled:
///
///  1. total ~ 1.0: valid global distribution, left untouched;
///  2. every scene sums to ~1.0 (more than one scene): the input is read
///     as conditional per-scene probabilities and the scenes get equal
///     weight (every factor divided by the number of scenes);
///  3. any other total: every factor is divided by the global total,
///     which preserves the relative scene weights but scales the
///     expected OPEX relative to CAPEX.
///
/// Rescaling never turns into an error.
void check_scenario_probabilities(ValidationResult& result, Planning& planning)
{
  const auto mode = planning.simulation.probability_rescale.value_or(
      ProbabilityRescaleMode::runtime);
  const bool do_rescale = (mode != ProbabilityRescaleMode::none);

  auto& scenarios = planning.simulation.scenario_array;
  const auto& scenes = planning.simulation.scene_array;

  if (scenarios.empty()) {
    return;
  }

  // Resolve each scene's scenario range first (reporting out-of-range
  // scenes).  Without explicit scenes all scenarios form one implicit
  // scene.
  struct SceneRange
  {
    std::size_t first {};
    std::size_t count {};
  };
  std::vector<SceneRange> ranges;
  if (scenes.empty()) {
    ranges.push_back({
        .first = 0,
        .count = scenarios.size(),
    });
  } else {
    ranges.reserve(scenes.size());
    for (const auto& scene : scenes) {
      const auto first = scene.first_scenario;
      const auto count = (scene.count_scenario == std::dynamic_extent)
          ? (scenarios.size() - std::min(first, scenarios.size()))
          : scene.count_scenario;

      if (first + count > scenarios.size()) {
        result.errors.push_back(std::format(
            "Scene '{}': first_scenario ({}) + count_scenario ({}) exceeds "
            "scenario_array size ({})",
            scene.name.value_or("?"),
            first,
            count,
            scenarios.size()));
        continue;
      }
      ranges.push_back({
          .first = first,
          .count = count,
      });
    }
  }
  if (ranges.empty()) {
    return;
  }

  std::vector<double> sums;
  sums.reserve(ranges.size());
  for (const auto& r : ranges) {
    double s = 0.0;
    for (std::size_t i = r.first; i < r.first + r.count; ++i) {
      s += scenarios[i].probability_factor.value_or(1.0);
    }
    sums.push_back(s);
  }
  const double total = std::ranges::fold_left(sums, 0.0, std::plus {});

  // Case 1: an already globally normalised distribution is valid as is:
  // the per-scene sums ARE the scene weights and must not be touched.
  if (std::abs(total - 1.0) <= prob_tolerance) {
    return;
  }

  const auto num_scenes = ranges.size();
  const bool far_from_one = total > prob_far_high || total < prob_far_low;
  const std::string_view period_hint = far_from_one
      ? "  The values look like representative-period weights (e.g. day "
        "counts); in gtopt such weights belong in the block/stage "
        "durations, not in Scenario probability_factor"
      : "";

  result.warnings.push_back(
      std::format("Scenario probability_factor values sum to {:.6f} across "
                  "{} scene(s) (expected 1.0)",
                  total,
                  num_scenes));

  const auto divide_all = [&](double divisor)
  {
    for (const auto& r : ranges) {
      for (std::size_t i = r.first; i < r.first + r.count; ++i) {
        const double p = scenarios[i].probability_factor.value_or(1.0);
        scenarios[i].probability_factor = p / divisor;
      }
    }
  };

  // Case 2 test: every scene sums to 1.0 -> conditional per-scene
  // probabilities.
  const bool conditional =
      num_scenes > 1
      && std::ranges::all_of(
          sums, [](double s) { return std::abs(s - 1.0) <= prob_tolerance; });

  if (!do_rescale) {
    result.warnings.push_back(std::format(
        "probability_rescale = none: probability_factor values left "
        "unchanged, so the expected OPEX is weighted by a total probability "
        "of {:.6f} relative to CAPEX.{}",
        total,
        conditional ? "  Every scene sums to 1.0 (conditional per-scene "
                      "probabilities); enable probability_rescale to give "
                      "the scenes equal weight"
                    : period_hint));
    return;
  }

  if (total <= 0.0) {
    result.warnings.emplace_back(
        "Scenario probability_factor total is not positive: probabilities "
        "were not rescaled");
    return;
  }

  // Case 2: conditional per-scene probabilities -> equal scene weights.
  if (conditional) {
    divide_all(static_cast<double>(num_scenes));
    result.warnings.push_back(std::format(
        "Every scene's scenario probability_factor values sum to 1.0: the "
        "input was interpreted as CONDITIONAL per-scene probabilities and "
        "all probability_factor values were divided by the number of scenes "
        "({}), so each scene gets equal weight {:.6f}.  If the scenes should "
        "have different weights, give global probabilities that sum to 1.0 "
        "over all scenes",
        num_scenes,
        1.0 / static_cast<double>(num_scenes)));
    return;
  }

  // Case 3: any other total -> divide by the global total, preserving the
  // relative scene weights.
  divide_all(total);
  result.warnings.push_back(std::format(
      "Rescaled scenario probability_factor values: all were divided by "
      "their total {:.6f} so they sum to 1.0 (relative scene weights "
      "preserved: {}).  This changes the expected OPEX relative to CAPEX "
      "by a factor 1/{:.6f}.{}",
      total,
      format_scene_weights(sums, total),
      total,
      period_hint));
}

}  // namespace

namespace
{

/// String-typed `model_options` enums (`line_losses_mode`,
/// `kirchhoff_mode`, `tiny_reactance_mode`, `objective_mode`) are resolved
/// lazily by `PlanningOptionsLP`, which maps an unrecognised name to the
/// default.  A typo such as `"line_losses_mode": "linaer"` therefore ran
/// silently with the default formulation.  Reject it up front, for the
/// global model options and every cascade-level override.
void check_model_option_names(ValidationResult& result,
                              const ModelOptions& mo,
                              std::string_view where)
{
  const auto bad = [&](std::string_view field,
                       const std::string& value,
                       std::string_view expected)
  {
    result.errors.push_back(
        std::format("{}.{}: unknown value '{}' (expected one of: {})",
                    where,
                    field,
                    value,
                    expected));
  };
  const auto names = []<typename E>(std::type_identity<E>)
  {
    std::string out;
    for (const auto& entry : enum_entries(E {})) {
      if (!out.empty()) {
        out += ", ";
      }
      out += entry.name;
    }
    return out;
  };
  if (mo.line_losses_mode
      && !enum_from_name<LineLossesMode>(*mo.line_losses_mode))
  {
    bad("line_losses_mode",
        *mo.line_losses_mode,
        names(std::type_identity<LineLossesMode> {}));
  }
  if (mo.energy_scale_mode && *mo.energy_scale_mode != "energy"
      && *mo.energy_scale_mode != "band"
      && *mo.energy_scale_mode != "magnitude")
  {
    bad("energy_scale_mode", *mo.energy_scale_mode, "energy, band, magnitude");
  }
  if (mo.elastic_cost_model && *mo.elastic_cost_model != "energy"
      && *mo.elastic_cost_model != "penalty")
  {
    bad("elastic_cost_model", *mo.elastic_cost_model, "energy, penalty");
  }
  if (mo.kirchhoff_mode && !enum_from_name<KirchhoffMode>(*mo.kirchhoff_mode)) {
    bad("kirchhoff_mode",
        *mo.kirchhoff_mode,
        names(std::type_identity<KirchhoffMode> {}));
  }
  if (mo.tiny_reactance_mode
      && !enum_from_name<TinyReactanceMode>(*mo.tiny_reactance_mode))
  {
    bad("tiny_reactance_mode",
        *mo.tiny_reactance_mode,
        names(std::type_identity<TinyReactanceMode> {}));
  }
  if (mo.line_impedance_units
      && !enum_from_name<LineImpedanceUnits>(*mo.line_impedance_units))
  {
    bad("line_impedance_units",
        *mo.line_impedance_units,
        names(std::type_identity<LineImpedanceUnits> {}));
  }
  if (mo.kvl_big_m_mode && !enum_from_name<KvlBigMMode>(*mo.kvl_big_m_mode)) {
    bad("kvl_big_m_mode",
        *mo.kvl_big_m_mode,
        names(std::type_identity<KvlBigMMode> {}));
  }
  if (mo.power_scale_mode
      && !enum_from_name<PowerScaleMode>(*mo.power_scale_mode))
  {
    bad("power_scale_mode",
        *mo.power_scale_mode,
        names(std::type_identity<PowerScaleMode> {}));
  }
  if (mo.production_factor_mode
      && !enum_from_name<ProductionFactorMode>(*mo.production_factor_mode))
  {
    bad("production_factor_mode",
        *mo.production_factor_mode,
        names(std::type_identity<ProductionFactorMode> {}));
  }
  if (const auto& rel = mo.tiny_reactance_rel_threshold;
      rel && (!std::isfinite(*rel) || *rel < 0.0 || *rel >= 1.0))
  {
    result.errors.push_back(std::format(
        "{}.tiny_reactance_rel_threshold: {} must be in [0, 1)", where, *rel));
  }
  if (const auto& um = mo.units_mode;
      um && !units::parse_unit_mode(*um).has_value())
  {
    bad("units_mode", *um, "strict, lenient");
  }
  if (const auto& om = mo.objective_mode;
      om && *om != "cost" && *om != "emissions" && *om != "emission")
  {
    bad("objective_mode", *om, "cost, emissions");
  }
  // Read lazily at LP build (regulation_ponds) or after the solve (the
  // AC-OPF strings): a typo ended as an internal error or a solver
  // failure instead of an input error.  Same case rule as the readers.
  const auto check_choice = [&](std::string_view field,
                                const OptName& v,
                                std::initializer_list<std::string_view> ok,
                                bool any_case)
  {
    if (!v) {
      return;
    }
    std::string key = *v;
    if (any_case) {
      std::ranges::transform(key,
                             key.begin(),
                             [](unsigned char c)
                             { return static_cast<char>(std::tolower(c)); });
    }
    if (std::ranges::find(ok, std::string_view {key}) == ok.end()) {
      std::string expected;
      for (const auto o : ok) {
        expected += expected.empty() ? "" : ", ";
        expected += o;
      }
      bad(field, *v, expected);
    }
  };
  check_choice(
      "regulation_ponds", mo.regulation_ponds, {"off", "cyclic"}, false);
  check_choice("ac_opf_mode",
               mo.ac_opf_mode,
               {"off", "validate", "redispatch", "cost"},
               true);
  check_choice("ac_opf_solver", mo.ac_opf_solver, {"slp", "ipopt"}, true);
  check_choice("ac_opf_blocks", mo.ac_opf_blocks, {"selected", "all"}, true);
  check_choice("ac_opf_warm_start",
               mo.ac_opf_warm_start,
               {"none",
                "power_flow",
                "previous_iteration",
                "scenario",
                "neighbor_block",
                "automatic"},
               true);

  if (mo.outage_reserve_mode
      && !enum_from_name<OutageReserveMode>(*mo.outage_reserve_mode))
  {
    bad("outage_reserve_mode",
        *mo.outage_reserve_mode,
        names(std::type_identity<OutageReserveMode> {}));
  }
  if (mo.lp_label_style && !enum_from_name<LpLabelStyle>(*mo.lp_label_style)) {
    bad("lp_label_style",
        *mo.lp_label_style,
        names(std::type_identity<LpLabelStyle> {}));
  }
  if (mo.pricing_mode && !enum_from_name<PricingMode>(*mo.pricing_mode)) {
    bad("pricing_mode",
        *mo.pricing_mode,
        names(std::type_identity<PricingMode> {}));
  }
  if (mo.price_convention
      && !enum_from_name<PriceConvention>(*mo.price_convention))
  {
    bad("price_convention",
        *mo.price_convention,
        names(std::type_identity<PriceConvention> {}));
  }
  if (mo.risk_measure && !enum_from_name<RiskMeasure>(*mo.risk_measure)) {
    bad("risk_measure",
        *mo.risk_measure,
        names(std::type_identity<RiskMeasure> {}));
  }
  if (mo.risk_rank_by && !enum_from_name<RiskRankBy>(*mo.risk_rank_by)) {
    bad("risk_rank_by",
        *mo.risk_rank_by,
        names(std::type_identity<RiskRankBy> {}));
  }
  if (mo.risk_tail && !enum_from_name<RiskTail>(*mo.risk_tail)) {
    bad("risk_tail", *mo.risk_tail, names(std::type_identity<RiskTail> {}));
  }
  {
    const auto measure = mo.risk_measure
        ? enum_from_name<RiskMeasure>(*mo.risk_measure)
              .value_or(RiskMeasure::expected)
        : RiskMeasure::expected;
    const auto rank = mo.risk_rank_by
        ? enum_from_name<RiskRankBy>(*mo.risk_rank_by)
              .value_or(RiskRankBy::cost)
        : RiskRankBy::cost;
    const auto side = mo.risk_tail
        ? enum_from_name<RiskTail>(*mo.risk_tail).value_or(RiskTail::upper)
        : RiskTail::upper;
    if (measure != RiskMeasure::expected && rank == RiskRankBy::cost
        && (measure == RiskMeasure::trim || side == RiskTail::lower))
    {
      // Ranked by the endogenous cost, only the upper-tail CVaR is convex:
      // trimming the costliest scenarios, or weighting up the cheapest,
      // rewards cost and turns the LP into a non-convex program.
      result.errors.push_back(std::format(
          "{}: risk_rank_by = 'cost' supports only risk_measure = 'cvar' "
          "with risk_tail = 'upper' (trimming or a lower tail of the "
          "endogenous cost is not convex); use risk_rank_by = 'index' with "
          "Scenario.risk_index for an exogenous tail",
          where));
    }
    if (measure == RiskMeasure::trim && mo.cvar_alpha && *mo.cvar_alpha <= 0.0)
    {
      result.errors.push_back(std::format(
          "{}.cvar_alpha: trim needs alpha > 0 (alpha = 0 trims every "
          "scenario)",
          where));
    }
  }
  if (const auto& a = mo.cvar_alpha;
      a && (!std::isfinite(*a) || *a < 0.0 || *a >= 1.0))
  {
    result.errors.push_back(
        std::format("{}.cvar_alpha: {} must be in [0, 1)", where, *a));
  }
  if (const auto& w = mo.cvar_weight;
      w && (!std::isfinite(*w) || *w < 0.0 || *w > 1.0))
  {
    result.errors.push_back(
        std::format("{}.cvar_weight: {} must be in [0, 1]", where, *w));
  }
  if (mo.transition_integrality
      && !enum_from_name<TransitionIntegrality>(*mo.transition_integrality))
  {
    bad("transition_integrality",
        *mo.transition_integrality,
        names(std::type_identity<TransitionIntegrality> {}));
  }
  if (mo.startup_tier_integrality
      && !enum_from_name<StartupTierIntegrality>(*mo.startup_tier_integrality))
  {
    bad("startup_tier_integrality",
        *mo.startup_tier_integrality,
        names(std::type_identity<StartupTierIntegrality> {}));
  }
  if (mo.fast_start_max_hours && *mo.fast_start_max_hours < 0.0) {
    result.errors.push_back(
        std::format("{}.fast_start_max_hours: must be >= 0 (got {})",
                    where,
                    *mo.fast_start_max_hours));
  }
}

/// `model_options.line_impedance_units`: every AC line (with a
/// `reactance`) must follow the declared convention — `ohm_kv`: a
/// `voltage` > 0 kV; `pu`: no `voltage` (it would rescale X by 1/V²).
void check_line_impedance_units(ValidationResult& result,
                                const Planning& planning)
{
  const auto& v = planning.options.model_options.line_impedance_units;
  const auto units = v ? enum_from_name<LineImpedanceUnits>(*v) : std::nullopt;
  if (!units) {
    return;  // unset (historical rule), or a bad name reported elsewhere
  }
  std::size_t bad = 0;
  std::string first;
  for (const auto& line : planning.system.line_array) {
    if (!line.reactance.has_value()) {
      continue;  // a DC link: no impedance
    }
    bool ok = true;
    if (*units == LineImpedanceUnits::ohm_kv) {
      const auto* r =
          line.voltage ? std::get_if<Real>(&*line.voltage) : nullptr;
      // a schedule (vector / file) voltage is accepted here; the LP
      // reads it per stage
      ok = line.voltage.has_value() && (r == nullptr || *r > 0.0);
    } else {
      ok = !line.voltage.has_value();
    }
    if (!ok && bad++ == 0) {
      first = std::format("uid {} '{}'", line.uid, line.name);
    }
  }
  if (bad > 0) {
    result.errors.push_back(std::format(
        "model_options.line_impedance_units = '{}': {} line(s) {} (first: "
        "line {})",
        *v,
        bad,
        *units == LineImpedanceUnits::ohm_kv
            ? "have no voltage > 0 kV (R/X must be Ohm on a kV base)"
            : "set a voltage (R/X must be per unit on the system base)",
        first));
  }
}

void check_model_options(ValidationResult& result, const Planning& planning)
{
  const auto& opts = planning.options;
  check_line_impedance_units(result, planning);
  check_model_option_names(result, opts.model_options, "model_options");
  check_model_option_names(result,
                           opts.cascade_options.model_options,
                           "cascade_options.model_options");
  for (const auto& [i, level] :
       gtopt::compat::enumerate(opts.cascade_options.level_array))
  {
    if (level.model_options) {
      check_model_option_names(
          result,
          *level.model_options,
          std::format("cascade_options.level_array[{}].model_options", i));
    }
    if (auto err = cascade_level_name_error(level, static_cast<std::size_t>(i)))
    {
      result.errors.push_back(std::move(*err));
    }
  }
  // Risk-averse objective (`risk_measure = cvar`): the end-of-horizon
  // CVaR couples the scenarios of a scene in one LP row set.  SDDP and
  // cascade decompose by (scene, phase) and average the backward-pass
  // cuts with the scenario probabilities, so they would silently plan
  // risk-neutrally — reject them (see the formulation doc, "Risk-averse
  // objective", for the nested-CVaR design).  A multi-phase monolithic
  // run solves its phases one after the other, so the cost of a scenario
  // is never in one LP either.
  {
    const auto is_cvar = [](const ModelOptions& m)
    {
      return m.risk_measure.has_value()
          && enum_from_name<RiskMeasure>(*m.risk_measure)
                 .value_or(RiskMeasure::expected)
          != RiskMeasure::expected;
    };
    bool cascade_cvar = is_cvar(opts.cascade_options.model_options);
    for (const auto& level : opts.cascade_options.level_array) {
      cascade_cvar = cascade_cvar
          || (level.model_options && is_cvar(*level.model_options));
    }
    const auto method = opts.method.value_or(MethodType::monolithic);
    if (cascade_cvar
        || (is_cvar(opts.model_options) && method != MethodType::monolithic))
    {
      result.errors.push_back(std::format(
          "model_options.risk_measure (cvar / trim) is only supported by the "
          "monolithic method (got method '{}'): the risk measure of the "
          "total cost couples the scenarios, which the SDDP / cascade "
          "decomposition does not represent (nested CVaR is future work)",
          enum_name(method)));
    }
    if (is_cvar(opts.model_options)
        && opts.model_options.risk_rank_by.value_or(std::string {
               enum_name(PlanningOptionsLP::default_risk_rank_by.value())})
            == "index")
    {
      for (const auto& sc : planning.simulation.scenario_array) {
        if (sc.is_active() && !sc.risk_index.has_value()) {
          result.errors.push_back(std::format(
              "risk_rank_by = 'index': scenario uid {} has no risk_index",
              sc.uid));
        }
      }
    }
    if (is_cvar(opts.model_options) && method == MethodType::monolithic
        && planning.simulation.phase_array.size() > 1)
    {
      result.errors.push_back(std::format(
          "model_options.risk_measure (cvar / trim) needs a single phase (got "
          "{}): each phase is solved as its own LP, so no LP holds a "
          "scenario's total cost",
          planning.simulation.phase_array.size()));
    }
  }
  // `transition_status_rows` was removed on 2026-11-26: still parsed so
  // old inputs load, ignored here with one warning.
  {
    bool removed_key = opts.model_options.transition_status_rows.has_value()
        || opts.cascade_options.model_options.transition_status_rows
               .has_value();
    for (const auto& level : opts.cascade_options.level_array) {
      removed_key = removed_key
          || (level.model_options
              && level.model_options->transition_status_rows.has_value());
    }
    for (const auto& cm : planning.system.commitment_array) {
      removed_key = removed_key || cm.transition_status_rows.has_value();
    }
    if (removed_key) {
      result.warnings.emplace_back(
          "transition_status_rows was removed (2026-11-26) and is ignored: "
          "the commitment rows startup <= status / shutdown <= 1 - status "
          "no longer exist (startup / shutdown are binary under "
          "transition_integrality = auto)");
    }
  }
  std::string ti_names;
  for (const auto& entry : enum_entries(TransitionIntegrality {})) {
    ti_names += ti_names.empty() ? "" : ", ";
    ti_names += entry.name;
  }
  for (const auto& cm : planning.system.commitment_array) {
    if (cm.transition_integrality
        && !enum_from_name<TransitionIntegrality>(*cm.transition_integrality))
    {
      result.errors.push_back(std::format(
          "Commitment uid={} '{}': transition_integrality '{}' is not one "
          "of: {}",
          cm.uid,
          cm.name,
          *cm.transition_integrality,
          ti_names));
    }
    if (const auto& sti = cm.startup_tier_integrality;
        sti && !enum_from_name<StartupTierIntegrality>(*sti))
    {
      std::string names;
      for (const auto& entry : enum_entries(StartupTierIntegrality {})) {
        names += names.empty() ? "" : ", ";
        names += entry.name;
      }
      result.errors.push_back(std::format(
          "Commitment uid={} '{}': startup_tier_integrality '{}' is not "
          "one of: {}",
          cm.uid,
          cm.name,
          sti.value_or(""),
          names));
    }
  }
}

/// Comma-separated canonical (non-alias) names of enum @p E.
template<typename E>
[[nodiscard]] std::string enum_names_list()
{
  std::string out;
  for (const auto& entry : enum_entries(E {})) {
    if (entry.is_alias) {
      continue;
    }
    if (!out.empty()) {
      out += ", ";
    }
    out += entry.name;
  }
  return out;
}

/// Reject an unknown per-element mode string `<class> '<name>'.<field>`.
template<typename E, typename Elem>
void check_element_enum(ValidationResult& result,
                        std::string_view class_name,
                        const Elem& elem,
                        std::string_view field,
                        const OptName& value)
{
  if (value && !enum_from_name<E>(*value)) {
    result.errors.push_back(
        std::format("{} '{}' (uid {}): {}: unknown value '{}' "
                    "(expected one of: {})",
                    class_name,
                    elem.name,
                    elem.uid,
                    field,
                    *value,
                    enum_names_list<E>()));
  }
}

/// `Generator.gcost` given as a 3-D `[scenario][stage][block]` inline array
/// must match the simulation exactly: one row per scenario, one per stage,
/// and the stage's block count.  The 2-D / scalar / file forms are not
/// touched here (unchanged TB semantics).
void check_gcost_scenario_shape(ValidationResult& result,
                                const Planning& planning)
{
  const auto& sim = planning.simulation;
  const auto n_scen = sim.scenario_array.size();
  const auto n_stage = sim.stage_array.size();
  std::vector<std::size_t> stage_blocks;
  stage_blocks.reserve(n_stage);
  for (const auto& stg : sim.stage_array) {
    const auto first = std::min(stg.first_block, sim.block_array.size());
    stage_blocks.push_back(stg.count_block == std::dynamic_extent
                               ? sim.block_array.size() - first
                               : stg.count_block);
  }
  for (const auto& gen : planning.system.generator_array) {
    if (!gen.gcost.has_value()) {
      continue;
    }
    const auto* vecp =
        std::get_if<std::vector<std::vector<std::vector<Real>>>>(&*gen.gcost);
    if (vecp == nullptr) {
      continue;
    }
    const auto& vec = *vecp;
    std::string detail;
    if (vec.size() != n_scen) {
      detail = std::format("{} scenario rows, expected {}", vec.size(), n_scen);
    }
    for (const auto& [si, per_stage] : enumerate(vec)) {
      if (!detail.empty()) {
        break;
      }
      if (per_stage.size() != n_stage) {
        detail = std::format("scenario row {} has {} stages, expected {}",
                             si,
                             per_stage.size(),
                             n_stage);
        break;
      }
      for (const auto& [ti, blocks] : enumerate(per_stage)) {
        const auto want = stage_blocks[static_cast<std::size_t>(ti)];
        if (blocks.size() != want) {
          detail =
              std::format("scenario row {} stage {} has {} blocks, expected {}",
                          si,
                          ti,
                          blocks.size(),
                          want);
          break;
        }
      }
    }
    if (!detail.empty()) {
      result.errors.push_back(std::format(
          "Generator '{}' (uid {}): gcost inline array must be "
          "[scenario][stage][block] = [{}][{}][blocks per stage]: {}",
          gen.name,
          gen.uid,
          n_scen,
          n_stage,
          detail));
    }
  }
}

/// DLR critical spans linked to the route (`CriticalSpan.span`): warn
/// when the span's `azimuth` differs by more than 5 deg from the bearing
/// of its two route towers, or when the route lacks those towers.
void check_waypoint_span_links(ValidationResult& result, const Line& line)
{
  constexpr Real max_axis_diff_deg = 5.0;
  if (!line.dlr) {
    return;
  }
  const auto& dlr = *line.dlr;
  if (dlr.critical_spans.empty()) {
    return;
  }
  const auto towers = line.waypoints
      | std::views::filter([](const GeoPoint& p)
                           { return p.is_tower() && is_valid_geo(p); })
      | std::ranges::to<std::vector>();
  for (const auto& [pos, span] : gtopt::compat::enumerate(dlr.critical_spans)) {
    if (!span.span) {
      continue;
    }
    const auto k = *span.span;
    const auto who = std::format(
        "Line '{}' (uid {}): critical_spans[{}] "
        "(span {})",
        line.name,
        line.uid,
        pos,
        k);
    if (k < 1 || std::cmp_greater_equal(k, towers.size())) {
      result.warnings.push_back(
          std::format("{}: the route has no towers {} and {} ({} valid "
                      "towers in waypoints)",
                      who,
                      k,
                      k + 1,
                      towers.size()));
      continue;
    }
    const auto idx = static_cast<std::size_t>(k);
    const auto bearing = geo_bearing_deg(towers[idx - 1], towers[idx]);
    const auto azimuth = span.azimuth.value_or(0.0);
    if (const auto diff = axis_angle_diff_deg(azimuth, bearing);
        diff > max_axis_diff_deg)
    {
      result.warnings.push_back(
          std::format("{}: azimuth = {} deg differs by {:.1f} deg from the "
                      "bearing {:.1f} deg of route towers {} -> {} (more "
                      "than {} deg)",
                      who,
                      azimuth,
                      diff,
                      std::fmod(bearing, 180.0),
                      k,
                      k + 1,
                      max_axis_diff_deg));
    }
  }
}

/// `Line.waypoints` (pure map metadata), O(route length), always on.
/// Errors: invalid WGS84 position, unknown `kind`, negative
/// `attachment` / `structure_height`.  Warnings: `attachment` above
/// `structure_height`, and a DLR critical span whose `span` link points
/// at two route towers whose bearing differs from its `azimuth` by more
/// than 5 deg (or at towers the route does not have).
void check_line_waypoints(ValidationResult& result, const System& sys)
{
  for (const auto& line : sys.line_array) {
    const auto where = [&](auto i)
    {
      return std::format(
          "Line '{}' (uid {}): waypoints[{}]", line.name, line.uid, i);
    };
    for (const auto& [i, p] : gtopt::compat::enumerate(line.waypoints)) {
      if (!is_valid_geo(p)) {
        result.errors.push_back(
            std::format("{}: invalid WGS84 position lat={} lon={} (expected "
                        "lat in [-90, 90], lon in [-180, 180] decimal "
                        "degrees)",
                        where(i),
                        p.lat,
                        p.lon));
      }
      if (!p.point_kind()) {
        result.errors.push_back(
            std::format("{}: unknown kind '{}' (expected one of: {})",
                        where(i),
                        p.kind.value_or(""),
                        enum_names_list<GeoPointKind>()));
      }
      const auto check_height = [&](std::string_view field, const OptReal& h)
      {
        if (h && (!std::isfinite(*h) || *h < 0.0)) {
          result.errors.push_back(std::format(
              "{}: {} = {} must be >= 0 m above ground", where(i), field, *h));
        }
      };
      check_height("attachment", p.attachment);
      check_height("structure_height", p.structure_height);
      if (p.attachment && p.structure_height
          && *p.attachment > *p.structure_height)
      {
        result.warnings.push_back(
            std::format("{}: attachment = {} m is above structure_height = "
                        "{} m",
                        where(i),
                        *p.attachment,
                        *p.structure_height));
      }
    }

    check_waypoint_span_links(result, line);
  }
}

/// Controllable phase-shifting transformers (`Line.phase_shift_mode =
/// "controllable"`), O(lines × stages), always on:
///   * errors: missing / non-finite angle range, `min > max` in any
///     statically known stage, negative `phase_shift_cost` (a switchable
///     PST (LineCommitment / `switchable`, OTS) or an expansion candidate
///     is accepted: its disjunctive KVL rows carry the angle column and
///     their big-M covers max|α|);
///   * warnings: the angle has no effect (transport model, single bus,
///     no reactance), `phase_shift_deg` ignored, range / cost fields on a
///     fixed-angle line.
void check_phase_shifters(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const PlanningOptionsLP opts(planning.options);
  const bool kvl = opts.use_kirchhoff() && !opts.use_single_bus();

  // Statically known values of a per-stage schedule (scalar or inline
  // vector); a file-backed schedule is checked at LP build.
  const auto values = [](const OptTRealFieldSched& f) -> std::vector<double>
  {
    if (!f) {
      return {};
    }
    if (const auto* x = std::get_if<double>(&*f)) {
      return {*x};
    }
    if (const auto* v = std::get_if<std::vector<double>>(&*f)) {
      return *v;
    }
    return {};
  };
  for (const auto& line : sys.line_array) {
    const auto mode = line.phase_shift_mode_enum();
    if (!mode) {
      continue;  // unknown name: reported by check_element_mode_names
    }
    const auto who = std::format("Line '{}' (uid {})", line.name, line.uid);
    if (*mode != PhaseShiftMode::controllable) {
      if (line.phase_shift_min_deg || line.phase_shift_max_deg
          || line.phase_shift_cost)
      {
        result.warnings.push_back(std::format(
            "{}: phase_shift_min_deg / phase_shift_max_deg / "
            "phase_shift_cost are ignored unless phase_shift_mode = "
            "\"controllable\"",
            who));
      }
      continue;
    }

    if (!line.phase_shift_min_deg || !line.phase_shift_max_deg) {
      result.errors.push_back(
          std::format("{}: phase_shift_mode = \"controllable\" needs both "
                      "phase_shift_min_deg and phase_shift_max_deg [deg]",
                      who));
    } else {
      const auto lo = values(line.phase_shift_min_deg);
      const auto hi = values(line.phase_shift_max_deg);
      for (const double v : lo) {
        if (!std::isfinite(v)) {
          result.errors.push_back(std::format(
              "{}: phase_shift_min_deg must be finite (got {})", who, v));
        }
      }
      for (const double v : hi) {
        if (!std::isfinite(v)) {
          result.errors.push_back(std::format(
              "{}: phase_shift_max_deg must be finite (got {})", who, v));
        }
      }
      if (!lo.empty() && !hi.empty()) {
        const auto n = std::max(lo.size(), hi.size());
        for (std::size_t t = 0; t < n; ++t) {
          const double a = lo[lo.size() == 1 ? 0 : std::min(t, lo.size() - 1)];
          const double b = hi[hi.size() == 1 ? 0 : std::min(t, hi.size() - 1)];
          if (a > b) {
            result.errors.push_back(std::format(
                "{}: phase_shift_min_deg = {} > phase_shift_max_deg = {} "
                "(stage index {})",
                who,
                a,
                b,
                t));
            break;
          }
        }
      }
    }
    for (const double c : values(line.phase_shift_cost)) {
      if (!std::isfinite(c) || c < 0.0) {
        result.errors.push_back(
            std::format("{}: phase_shift_cost must be >= 0 (got {})", who, c));
        break;
      }
    }

    if (!kvl) {
      result.warnings.push_back(std::format(
          "{}: phase_shift_mode = \"controllable\" has no effect without "
          "the DC power flow (use_kirchhoff = false or use_single_bus): the "
          "angle is meaningless in the transport model",
          who));
    } else if (!line.reactance) {
      result.warnings.push_back(std::format(
          "{}: phase_shift_mode = \"controllable\" has no effect on a line "
          "without reactance (DC link, no KVL row)",
          who));
    }
    if (line.phase_shift_deg) {
      result.warnings.push_back(
          std::format("{}: phase_shift_deg is ignored when phase_shift_mode = "
                      "\"controllable\" (the angle is the LP column within "
                      "[phase_shift_min_deg, phase_shift_max_deg])",
                      who));
    }
  }
}

/// Dynamic line rating (`Line.dlr`): everything that depends only on the
/// input data — parameter ranges, missing weather, empty span list,
/// inline-array dimensions, duplicate span uids — is rejected here, all
/// errors together.  File-backed schedules are checked at load time
/// (`LineDlrLP::ratings_at` throws on a missing cell).
void check_line_dlr(ValidationResult& result, const Planning& planning)
{
  const auto& sim = planning.simulation;
  const auto n_scen = sim.scenario_array.size();
  const auto n_stage = sim.stage_array.size();
  std::vector<std::size_t> stage_blocks;
  stage_blocks.reserve(n_stage);
  for (const auto& stg : sim.stage_array) {
    const auto first = std::min(stg.first_block, sim.block_array.size());
    stage_blocks.push_back(stg.count_block == std::dynamic_extent
                               ? sim.block_array.size() - first
                               : stg.count_block);
  }

  // Overload slack bound options (all lines, and the global default).
  const auto check_slack_opts =
      [&](std::string_view who, const OptName& mode, const OptReal& ratio)
  {
    if (mode && !enum_from_name<LineOverloadSlackBound>(*mode)) {
      result.errors.push_back(
          std::format("{}: unknown overload_slack_bound '{}' (expected: {})",
                      who,
                      *mode,
                      enum_names_list<LineOverloadSlackBound>()));
    }
    if (ratio && (!std::isfinite(*ratio) || *ratio < 0.0)) {
      result.errors.push_back(
          std::format("{}: max_overload_ratio = {} must be >= 0", who, *ratio));
    }
  };
  check_slack_opts("model_options",
                   planning.options.model_options.overload_slack_bound,
                   planning.options.model_options.max_overload_ratio);
  for (const auto& line : planning.system.line_array) {
    check_slack_opts(std::format("Line '{}'", line.name),
                     line.overload_slack_bound,
                     line.max_overload_ratio);
  }

  if (const auto& m =
          planning.options.model_options.candidate_line_kvl_indicator;
      m && !enum_from_name<CandidateKvlIndicator>(*m))
  {
    result.errors.push_back(
        std::format("model_options: unknown candidate_line_kvl_indicator '{}' "
                    "(expected: {})",
                    *m,
                    enum_names_list<CandidateKvlIndicator>()));
  }

  if (const auto& m =
          planning.options.model_options.expansion_capacity_bound_mode;
      m && !enum_from_name<ExpansionCapacityBoundMode>(*m))
  {
    result.errors.push_back(
        std::format("model_options: unknown expansion_capacity_bound_mode "
                    "'{}' (expected: {})",
                    *m,
                    enum_names_list<ExpansionCapacityBoundMode>()));
  }
  if (const auto& b =
          planning.options.model_options.default_expansion_capacity_bound;
      b && !(*b > 0.0))
  {
    result.errors.push_back(
        std::format("model_options: default_expansion_capacity_bound must be "
                    "> 0 MW (got {})",
                    *b));
  }

  if (const auto& m = planning.options.model_options.dlr_limit_mode;
      m && !enum_from_name<LineDlrLimitMode>(*m))
  {
    result.errors.push_back(
        std::format("model_options: unknown dlr_limit_mode '{}' (expected: {})",
                    *m,
                    enum_names_list<LineDlrLimitMode>()));
  }

  std::unordered_map<Uid, std::string> span_owner;
  for (const auto& line : planning.system.line_array) {
    if (!line.dlr) {
      continue;
    }
    const auto& dlr = *line.dlr;
    const auto err = [&](std::string msg)
    {
      result.errors.push_back(
          std::format("Line '{}' dlr: {}", line.name, std::move(msg)));
    };
    const auto check_num =
        [&](const OptReal& v, std::string_view field, double lo, bool lo_open)
    {
      if (v && (!std::isfinite(*v) || (lo_open ? !(*v > lo) : *v < lo))) {
        err(std::format(
            "{} = {} must be {} {}", field, *v, lo_open ? ">" : ">=", lo));
      }
    };
    check_num(dlr.voltage, "voltage", 0.0, true);
    check_num(dlr.v_pu, "v_pu", 0.0, true);
    check_num(dlr.safety_factor, "safety_factor", 0.0, true);
    check_num(dlr.power_factor, "power_factor", 0.0, true);
    if (dlr.power_factor && *dlr.power_factor > 1.0) {
      err(std::format("power_factor = {} must be <= 1", *dlr.power_factor));
    }
    check_num(dlr.tmax_conductor, "tmax_conductor", -273.0, true);
    check_num(
        dlr.tmax_conductor_emergency, "tmax_conductor_emergency", -273.0, true);
    if (dlr.tmax_conductor_emergency
        && *dlr.tmax_conductor_emergency < dlr.tmax_conductor.value_or(75.0))
    {
      err(std::format(
          "tmax_conductor_emergency = {} must be >= tmax_conductor ({})",
          *dlr.tmax_conductor_emergency,
          dlr.tmax_conductor.value_or(75.0)));
    }
    if (dlr.span_mode && !enum_from_name<LineDlrSpanMode>(*dlr.span_mode)) {
      err(std::format("unknown span_mode '{}' (expected: {})",
                      *dlr.span_mode,
                      enum_names_list<LineDlrSpanMode>()));
    }
    if (dlr.limit_mode && !enum_from_name<LineDlrLimitMode>(*dlr.limit_mode)) {
      err(std::format("unknown limit_mode '{}' (expected: {})",
                      *dlr.limit_mode,
                      enum_names_list<LineDlrLimitMode>()));
    }
    if (dlr.solar_mode && !enum_from_name<LineDlrSolarMode>(*dlr.solar_mode)) {
      err(std::format("unknown solar_mode '{}' (expected: {})",
                      *dlr.solar_mode,
                      enum_names_list<LineDlrSolarMode>()));
    }
    check_num(dlr.low_wind_speed, "low_wind_speed", 0.0, false);
    if (dlr.low_wind_angle
        && (!std::isfinite(*dlr.low_wind_angle) || *dlr.low_wind_angle < 0.0
            || *dlr.low_wind_angle > 90.0))
    {
      err(std::format("low_wind_angle = {} must be in [0, 90]",
                      *dlr.low_wind_angle));
    }
    if (dlr.critical_spans.empty()) {
      err("critical_spans is empty (give at least one span)");
      continue;
    }

    const auto check_dims = [&](const OptSTBRealFieldSched& f,
                                std::string_view span_name,
                                std::string_view field)
    {
      if (!f || n_scen == 0) {
        return;
      }
      const auto* vec =
          std::get_if<std::vector<std::vector<std::vector<Real>>>>(&*f);
      if (vec == nullptr) {
        return;
      }
      bool ok = vec->size() == n_scen;
      for (const auto& per_stage : *vec) {
        ok = ok && per_stage.size() == n_stage;
        for (const auto& [ti, blocks] : enumerate(per_stage)) {
          ok = ok && static_cast<std::size_t>(ti) < stage_blocks.size()
              && blocks.size() == stage_blocks[static_cast<std::size_t>(ti)];
        }
      }
      if (!ok) {
        err(std::format(
            "span '{}': {} inline array must be [scenario][stage][block] = "
            "[{}][{}][blocks per stage]",
            span_name,
            field,
            n_scen,
            n_stage));
      }
    };
    const auto check_field_min = [&](const OptSTBRealFieldSched& f,
                                     std::string_view span_name,
                                     std::string_view field,
                                     double lo)
    {
      if (!f) {
        return;
      }
      bool bad = false;
      const auto scan = [&](this const auto& self, const auto& val) -> void
      {
        using T = std::remove_cvref_t<decltype(val)>;
        if constexpr (std::is_arithmetic_v<T>) {
          const auto v = static_cast<double>(val);
          bad = bad || !std::isfinite(v) || v < lo;
        } else if constexpr (std::is_same_v<T, FileSched>) {
          // Resolved at load time.
        } else {
          for (const auto& sub : val) {
            self(sub);
          }
        }
      };
      std::visit(scan, *f);
      if (bad) {
        err(std::format(
            "span '{}': {} has a value below {}", span_name, field, lo));
      }
    };

    bool needs_conductor = false;
    for (const auto& [pos, span] : enumerate(dlr.critical_spans)) {
      const int position = static_cast<int>(pos) + 1;
      const auto sname =
          span.name.value_or(std::format("{}_s{}", line.name, position));
      const Uid suid = span.uid.value_or((1000 * line.uid) + position);
      if (const auto [it, ok] = span_owner.emplace(suid, line.name); !ok) {
        err(std::format(
            "span '{}' uid {} is already used by a span of line '{}' (span "
            "uids key the weather files and outputs; give unique uids)",
            sname,
            suid,
            it->second));
      }
      const auto per_span =
          [&](const OptReal& v, std::string_view field, double lo, bool lo_open)
      {
        if (v && (!std::isfinite(*v) || (lo_open ? !(*v > lo) : *v < lo))) {
          err(std::format("span '{}': {} = {} must be {} {}",
                          sname,
                          field,
                          *v,
                          lo_open ? ">" : ">=",
                          lo));
        }
      };
      per_span(span.tmax_conductor, "tmax_conductor", -273.0, true);
      per_span(span.tmax_conductor_emergency,
               "tmax_conductor_emergency",
               -273.0,
               true);
      per_span(span.elevation, "elevation", -500.0, false);

      for (const auto& [f, name] :
           {std::pair {&span.ambient_temperature, "ambient_temperature"},
            std::pair {&span.wind_speed, "wind_speed"},
            std::pair {&span.wind_direction, "wind_direction"},
            std::pair {&span.solar_irradiance, "solar_irradiance"},
            std::pair {&span.rating, "rating"},
            std::pair {&span.rating_emergency, "rating_emergency"}})
      {
        check_dims(*f, sname, name);
      }
      check_field_min(span.wind_speed, sname, "wind_speed", 0.0);
      check_field_min(span.solar_irradiance, sname, "solar_irradiance", 0.0);
      check_field_min(
          span.ambient_temperature, sname, "ambient_temperature", -273.0);
      check_field_min(span.rating, sname, "rating", 0.0);
      check_field_min(span.rating_emergency, sname, "rating_emergency", 0.0);

      if (span.rating_emergency && !span.rating) {
        err(std::format(
            "span '{}': rating_emergency needs a precomputed rating", sname));
      }
      if (span.rating) {
        continue;  // precomputed: weather and conductor not needed
      }
      needs_conductor = true;
      std::string missing;
      for (const auto& [f, name] :
           {std::pair {&span.ambient_temperature, "ambient_temperature"},
            std::pair {&span.wind_speed, "wind_speed"},
            std::pair {&span.wind_direction, "wind_direction"},
            std::pair {&span.solar_irradiance, "solar_irradiance"}})
      {
        const bool optional_solar =
            std::string_view {name} == "solar_irradiance"
            && dlr.solar_mode_enum() == LineDlrSolarMode::none;
        if (!f->has_value() && !optional_solar) {
          missing += std::format("{}{}", missing.empty() ? "" : ", ", name);
        }
      }
      if (!missing.empty()) {
        err(
            std::format("span '{}': missing weather field(s) {} and no "
                        "precomputed 'rating'",
                        sname,
                        missing));
      }
    }

    if (needs_conductor) {
      if (!dlr.conductor) {
        err("conductor is required to compute ratings from weather (or give "
            "every span a precomputed 'rating')");
      } else {
        const auto& c = *dlr.conductor;
        const auto req = [&](const OptReal& v, std::string_view field)
        {
          if (!v) {
            err(std::format("conductor.{} is required", field));
          } else if (!std::isfinite(*v) || !(*v > 0.0)) {
            err(std::format("conductor.{} = {} must be > 0", field, *v));
          }
        };
        req(c.diameter, "diameter");
        // Resistance: r25 + r75, or r20 + alpha_r (+ ac_factor).
        if (c.r20) {
          if (c.r25 || c.r75) {
            err("conductor: give either r25/r75 or r20/alpha_r, not both");
          }
          req(c.r20, "r20");
          if (!c.alpha_r) {
            err("conductor.alpha_r is required with r20");
          } else if (!std::isfinite(*c.alpha_r) || *c.alpha_r < 0.0) {
            err(std::format("conductor.alpha_r = {} must be >= 0", *c.alpha_r));
          }
          if (c.ac_factor
              && (!std::isfinite(*c.ac_factor) || !(*c.ac_factor > 0.0)))
          {
            err(std::format("conductor.ac_factor = {} must be > 0",
                            *c.ac_factor));
          }
        } else {
          req(c.r25, "r25");
          req(c.r75, "r75");
        }
        for (const auto& [v, field] :
             {std::pair {&c.emissivity, "emissivity"},
              std::pair {&c.absorptivity, "absorptivity"}})
        {
          if (*v && (!std::isfinite(**v) || **v < 0.0 || **v > 1.0)) {
            err(std::format("conductor.{} = {} must be in [0, 1]", field, **v));
          }
        }
        if (c.subconductors && *c.subconductors < 1) {
          err(std::format("conductor.subconductors = {} must be >= 1",
                          *c.subconductors));
        }
      }
      // A→MW needs a kV voltage: dlr.voltage or a non-per-unit
      // Line.voltage.
      const bool line_kv = line.voltage.has_value()
          && (!std::holds_alternative<Real>(*line.voltage)
              || std::get<Real>(*line.voltage) > 1.0);
      if (!dlr.voltage && !line_kv) {
        err("the A→MW conversion needs a voltage in kV: set dlr.voltage (or "
            "Line.voltage in kV)");
      }
    }

    // DLR on a line that is never in service is inert.
    if (line.in_service) {
      bool any_on = false;
      bool known = true;
      const auto scan = [&](this const auto& self, const auto& val) -> void
      {
        using T = std::remove_cvref_t<decltype(val)>;
        if constexpr (std::is_arithmetic_v<T>) {
          any_on = any_on || static_cast<int>(val) != 0;
        } else if constexpr (std::is_same_v<T, FileSched>) {
          known = false;
        } else {
          for (const auto& sub : val) {
            self(sub);
          }
        }
      };
      std::visit(scan, *line.in_service);
      if (known && !any_on) {
        result.warnings.push_back(
            std::format("Line '{}' dlr: the line is out of service "
                        "(in_service = 0) in every block; the DLR is inert",
                        line.name));
      }
    }
  }
}

/// Per-element mode strings (e.g. `Line.line_losses_mode`) are parsed
/// lazily by the LP layer, which maps an unknown name to the default (or
/// the global setting) with at most a log line, so a typo silently changed
/// the model.  Reject them up front.
void check_element_mode_names(ValidationResult& result, const System& sys)
{
  for (const auto& line : sys.line_array) {
    check_element_enum<LineLossesMode>(
        result, "Line", line, "line_losses_mode", line.line_losses_mode);
    check_element_enum<LinePwlLayout>(
        result, "Line", line, "loss_pwl_layout", line.loss_pwl_layout);
    check_element_enum<LossAllocationMode>(result,
                                           "Line",
                                           line,
                                           "loss_allocation_mode",
                                           line.loss_allocation_mode);
    check_element_enum<PhaseShiftMode>(
        result, "Line", line, "phase_shift_mode", line.phase_shift_mode);
  }
  for (const auto& gen : sys.generator_array) {
    check_element_enum<CogenMode>(
        result, "Generator", gen, "cogen_mode", gen.cogen_mode);
  }
  for (const auto& fr : sys.flow_right_array) {
    check_element_enum<FlowRightMode>(
        result, "FlowRight", fr, "flow_mode", fr.flow_mode);
  }
  for (const auto& dv : sys.decision_variable_array) {
    check_element_enum<ConstraintScaleType>(
        result, "DecisionVariable", dv, "cost_type", dv.cost_type);
  }
  for (const auto& uc : sys.user_constraint_array) {
    check_element_enum<ConstraintScaleType>(
        result, "UserConstraint", uc, "constraint_type", uc.constraint_type);
  }
}

}  // namespace

namespace
{

/// Gas-network elements: everything that depends only on the input data
/// is rejected here, all errors together, instead of one at a time from
/// inside `add_to_lp` (or, worse, as a silent clamp / an `inf` matrix
/// coefficient).
void check_gas_elements(ValidationResult& result,
                        const System& sys,
                        const GasOptions& gas_options)
{
  const auto err = [&](std::string_view cls,
                       const auto& elem,
                       std::string_view field,
                       const std::string& what)
  {
    result.errors.push_back(std::format(
        "{} '{}' (uid {}): {}: {}", cls, elem.name, elem.uid, field, what));
  };
  // A physical constant the gas physics divides by: finite and > 0.
  const auto divisor = [&](std::string_view cls,
                           const auto& elem,
                           std::string_view field,
                           const OptReal& v)
  {
    if (v && !is_finite_positive(*v)) {
      err(cls,
          elem,
          field,
          std::format("{} (expected finite and > 0: the gas physics divides "
                      "by it)",
                      *v));
    }
  };

  {
    const auto check_option = [&](std::string_view field, const OptReal& v)
    {
      if (v && !is_finite_positive(*v)) {
        result.errors.push_back(std::format(
            "gas_options.{} ({}) must be finite and > 0", field, *v));
      }
    };
    check_option("gas_specific_gravity", gas_options.gas_specific_gravity);
    check_option("gas_temperature", gas_options.gas_temperature);
    check_option("compressibility", gas_options.compressibility);
  }

  for (const auto& pipe : sys.gas_pipe_array) {
    static constexpr std::string_view cls = "GasPipe";
    check_element_enum<GasWeymouthMode>(
        result, cls, pipe, "weymouth_mode", pipe.weymouth_mode);
    check_element_enum<GasLinearization>(
        result, cls, pipe, "linearization", pipe.linearization);
    check_element_enum<gas::TangentLayout>(
        result, cls, pipe, "tangent_layout", pipe.tangent_layout);
    if (!pipe.fmax.has_value()) {
      err(cls, pipe, "fmax", "is required (the pipe capacity)");
    } else if (const auto v = try_scalar_value(pipe.fmax); v && *v < 0.0) {
      err(cls, pipe, "fmax", std::format("{} < 0 (expected >= 0)", *v));
    }
    // Weymouth constant K: explicit `weymouth_k`, or from length and
    // diameter (K ∝ G T L Z / (E² D^5.33)).  Unset diameter / length
    // default to 0 and give K = inf / NaN in every Weymouth row.
    divisor(cls, pipe, "efficiency", pipe.efficiency);
    divisor(cls, pipe, "gravity", pipe.gravity);
    divisor(cls, pipe, "temperature", pipe.temperature);
    divisor(cls, pipe, "z", pipe.z);
    if (pipe.weymouth_mode_enum().value_or(GasWeymouthMode::radial)
        != GasWeymouthMode::none)
    {
      if (pipe.weymouth_k) {
        divisor(cls, pipe, "weymouth_k", pipe.weymouth_k);
      } else {
        for (const auto& [field, v] :
             {std::pair {std::string_view {"diameter"}, pipe.diameter},
              std::pair {std::string_view {"length"}, pipe.length}})
        {
          if (!v || !is_finite_positive(*v)) {
            err(cls,
                pipe,
                field,
                std::format("{} (expected finite and > 0, or set weymouth_k: "
                            "the Weymouth constant K must be finite and > 0)",
                            v ? std::format("{}", *v) : std::string {"unset"}));
          }
        }
      }
    }
    if (const int nseg = pipe.segments.value_or(0);
        nseg > GasPipe::max_segments)
    {
      err(cls,
          pipe,
          "segments",
          std::format("{} (expected <= {})", nseg, GasPipe::max_segments));
    }
    if (pipe.linepack.value_or(false)) {
      if (const auto pr = pipe.linepack_pressure_ref; pr && !(*pr > 0.0)) {
        err(cls,
            pipe,
            "linepack_pressure_ref",
            std::format("{} (expected > 0: the line-pack linearisation "
                        "divides by it)",
                        *pr));
      }
    }
  }

  for (const auto& cs : sys.gas_compressor_array) {
    static constexpr std::string_view cls = "GasCompressor";
    check_element_enum<GasCompressorFuelModel>(
        result, cls, cs, "fuel_model", cs.fuel_model);
    check_element_enum<GasCompressorDrive>(result, cls, cs, "drive", cs.drive);
    if (!cs.fmax.has_value()) {
      err(cls, cs, "fmax", "is required (the compressor capacity)");
    }
    const auto model =
        cs.fuel_model_enum().value_or(GasCompressorFuelModel::none);
    if (cs.bidirectional.value_or(false)
        && (cs.max_ratio.value_or(1.0) > 1.0 + 1e-12
            || model != GasCompressorFuelModel::none))
    {
      err(cls,
          cs,
          "bidirectional",
          "an open valve needs max_ratio 1 and fuel_model 'none'");
    }
    if (cs.drive_enum() == GasCompressorDrive::electric
        && model != GasCompressorFuelModel::none && !cs.bus.has_value())
    {
      err(cls, cs, "bus", "drive 'electric' needs a bus");
    }
    divisor(cls, cs, "efficiency", cs.efficiency);
    divisor(cls, cs, "driver_efficiency", cs.driver_efficiency);
    divisor(cls, cs, "motor_efficiency", cs.motor_efficiency);
    divisor(cls, cs, "op_suction_pressure", cs.op_suction_pressure);
    for (const auto& [k, b] : gtopt::compat::enumerate(cs.op_ratio)) {
      if (!is_finite_positive(b)) {
        err(cls,
            cs,
            std::format("op_ratio[{}]", k),
            std::format("{} (expected finite and > 0)", b));
      }
    }
  }

  // LngTerminal send-out into a gas network (`gas_node`): the node
  // exists, the conversion is a finite positive volume ratio, and the
  // same regasification is not also a `lng_regas` GasSupply at the node.
  const auto gas_node_of = [&](const SingleId& sid) -> const GasNode*
  {
    for (const auto& n : sys.gas_node_array) {
      if (std::holds_alternative<Uid>(sid) ? n.uid == std::get<Uid>(sid)
                                           : n.name == std::get<Name>(sid))
      {
        return &n;
      }
    }
    return nullptr;
  };
  for (const auto& t : sys.lng_terminal_array) {
    static constexpr std::string_view cls = "LngTerminal";
    if (const auto& rf = t.regas_factor; rf && !is_finite_positive(*rf)) {
      err(cls,
          t,
          "regas_factor",
          std::format("{} (expected finite and > 0: km³ of gas per m³ of "
                      "LNG, default {})",
                      *rf,
                      LngTerminal::default_regas_factor));
    }
    // Flare (the tank drain): cost, capacity and emission factors are
    // finite and >= 0 (capacity 0 = no flare column).
    const auto check_flare = [&](std::string_view field, const OptReal& v)
    {
      if (v.has_value() && (!std::isfinite(*v) || *v < 0.0)) {
        err(cls, t, field, std::format("{} (expected finite and >= 0)", *v));
      }
    };
    check_flare("spillway_cost", t.spillway_cost);
    check_flare("spillway_capacity", t.spillway_capacity);
    check_flare("flare_co2_factor", t.flare_co2_factor);
    check_flare("flare_ch4_factor", t.flare_ch4_factor);
    check_flare("combustion_co2_factor", t.combustion_co2_factor);
    // Surplus outlet: a known mode, and no data of another outlet (it
    // would be silently ignored).
    if (!t.surplus_mode_valid()) {
      err(cls,
          t,
          "surplus_mode",
          std::format("'{}' (expected 'hard', 'reroute' or 'flare')",
                      t.surplus_mode.value_or("")));
    } else if (const auto mode = t.surplus_mode_enum(); mode.has_value()) {
      const bool has_release = t.diversion_cost.has_value()
          || t.diversion_value.has_value() || t.diversion_max.has_value();
      const bool has_flare = t.spillway_cost.has_value()
          || t.spillway_capacity.value_or(0.0) > 0.0;
      const bool clash =
          (*mode == LngSurplusMode::hard && (has_release || has_flare))
          || (*mode == LngSurplusMode::reroute && has_flare)
          || (*mode == LngSurplusMode::flare && has_release);
      if (clash) {
        err(cls,
            t,
            "surplus_mode",
            std::format("'{}' conflicts with the {} fields: one outlet per "
                        "terminal (hard: none, reroute: diversion_*, "
                        "flare: spillway_*)",
                        *t.surplus_mode,
                        has_release ? "diversion_*" : "spillway_*"));
      }
    }
    // Use first: the tank gas is paid on the ship, so a linked plant must
    // not pay a fuel price again (`Fuel.price × heat_rate` added to its
    // gcost).  Charged twice, burning would look dearer than the surplus
    // outlet (reroute / flare) and the LP would discard gas the plants
    // can use.  Only the PRICE is the double count: the Fuel's emission
    // factors are physical and stay (the plant emits whatever it pays),
    // and a plant without any emission data emits link heat_rate ×
    // `combustion_co2_factor` (System::expand_lng_plant_emission_sources).
    for (const auto& link : t.generators) {
      const auto& gid = link.generator;
      for (const auto& g : sys.generator_array) {
        const bool same = std::holds_alternative<Uid>(gid)
            ? g.uid == std::get<Uid>(gid)
            : g.name == std::get<Name>(gid);
        if (!same || !g.fuel.has_value()) {
          continue;
        }
        const auto& fid = *g.fuel;
        for (const auto& f : sys.fuel_array) {
          const bool fsame = std::holds_alternative<Uid>(fid)
              ? f.uid == std::get<Uid>(fid)
              : f.name == std::get<Name>(fid);
          if (fsame && f.price.has_value()) {
            result.warnings.push_back(std::format(
                "{} '{}' (uid {}): linked generator '{}' has Fuel '{}' with "
                "a price: the tank gas is paid on the ship (delivery_cost / "
                "spot_cost), so the plant would pay its fuel twice and the "
                "LP may flare gas the plant can use; drop Fuel.price only "
                "(gcost = non-fuel VOM) and keep the Fuel emission factors: "
                "the plant still emits (without them it emits link "
                "heat_rate x LngTerminal.combustion_co2_factor)",
                cls,
                t.name,
                t.uid,
                g.name,
                f.name));
          }
        }
      }
    }
    if (!t.gas_node.has_value()) {
      continue;
    }
    const auto& sid = *t.gas_node;
    const auto* node = gas_node_of(sid);
    if (node == nullptr) {
      err(cls,
          t,
          "gas_node",
          std::format("references non-existent GasNode ({})",
                      format_single_id(sid)));
      continue;
    }
    for (const auto& gs : sys.gas_supply_array) {
      if (gs.type.has_value() && *gs.type == "lng_regas"
          && gas_node_of(gs.gas_node) == node)
      {
        err(cls,
            t,
            "gas_node",
            std::format("GasNode '{}' also has the lng_regas GasSupply '{}' "
                        "(uid {}): the regasified gas would be counted "
                        "twice; the terminal's send-out is the injection, "
                        "drop the supply",
                        node->name,
                        gs.name,
                        gs.uid));
      }
    }
  }

  for (const auto& n : sys.gas_node_array) {
    if (const auto& f = n.combustion_co2_factor;
        f.has_value() && (!std::isfinite(*f) || *f < 0.0))
    {
      err("GasNode",
          n,
          "combustion_co2_factor",
          std::format("{} (expected finite and >= 0)", *f));
    }
  }

  for (const auto& gt : sys.gas_turbine_array) {
    static constexpr std::string_view cls = "GasTurbine";
    // The node gas is bought by its GasSupply (cost) or LngTerminal, so a
    // turbine generator must not pay a fuel price again.  Only the PRICE
    // is the double count: the Fuel emission factors are physical and
    // stay; without any emission data the turbine emits heat_rate ×
    // GasNode.combustion_co2_factor
    // (System::expand_gas_turbine_emission_sources).
    for (const auto& g : sys.generator_array) {
      const bool same = std::holds_alternative<Uid>(gt.generator)
          ? g.uid == std::get<Uid>(gt.generator)
          : g.name == std::get<Name>(gt.generator);
      if (!same || !g.fuel.has_value()) {
        continue;
      }
      const auto& fid = *g.fuel;
      for (const auto& f : sys.fuel_array) {
        const bool fsame = std::holds_alternative<Uid>(fid)
            ? f.uid == std::get<Uid>(fid)
            : f.name == std::get<Name>(fid);
        if (fsame && f.price.has_value()) {
          result.warnings.push_back(std::format(
              "{} '{}' (uid {}): generator '{}' has Fuel '{}' with a price: "
              "the node gas is paid by its GasSupply / LngTerminal, so the "
              "turbine would pay its fuel twice; drop Fuel.price only "
              "(gcost = non-fuel VOM) and keep the Fuel emission factors: "
              "the turbine still emits (without them it emits heat_rate x "
              "GasNode.combustion_co2_factor)",
              cls,
              gt.name,
              gt.uid,
              g.name,
              f.name));
        }
      }
    }
    if (!gt.min_pressure) {
      continue;  // no pressure gate
    }
    const double p_min = *gt.min_pressure;
    if (!is_finite_positive(p_min)) {
      err(cls,
          gt,
          "min_pressure",
          std::format("{} (expected finite and > 0)", p_min));
      continue;
    }
    // The capability slope divides by band (2 p_min − band).
    if (const double band =
            gt.pressure_band.value_or(GasTurbine::default_pressure_band);
        !is_finite_positive(band) || band >= 2.0 * p_min)
    {
      err(cls,
          gt,
          "pressure_band",
          std::format("{}{} (expected in (0, 2 min_pressure) = (0, {}))",
                      band,
                      gt.pressure_band ? "" : " (default)",
                      2.0 * p_min));
    }
  }
}

/// State-carrying storage: one contiguous active period.
///
/// A storage element that carries a state variable across stages /
/// phases (`storage_carries_state`, the same predicate the LP uses) may
/// be commissioned once (inactive → active) and retired once (active →
/// inactive), i.e. its per-stage `active` vector must read
/// `off* on* off*`.  Re-activation after a gap (on → off → on) is
/// rejected: the state dropped at retirement would re-enter unlinked
/// (the "teleporting state" of the add_to_lp audit).  Every offending
/// element is reported, with the stage / phase where it switches back
/// on.  Storage without a state variable (daily-cycle / per-stage
/// cyclic) may toggle freely.  A storage commissioned after the first
/// stage needs `eini` (the LP fixes its initial state there): missing
/// it is an error, except for a battery (@p eini_defaults_to_emin),
/// which gets one warning and starts at `emin`.  Per-stage vectors are checked;
/// scalar `active` cannot toggle and file schedules are not resolved here.
template<typename StorageElement>
void check_state_storage_activation(ValidationResult& result,
                                    const Planning& planning,
                                    std::span<const StorageElement> elements,
                                    std::string_view class_name,
                                    StorageStateDefaults defaults,
                                    bool eini_defaults_to_emin = false)
{
  const auto& stages = planning.simulation.stage_array;
  const auto& phases = planning.simulation.phase_array;
  const auto phase_uid_of = [&](std::size_t stage_index) -> std::optional<Uid>
  {
    for (const auto& ph : phases) {
      const auto first = static_cast<std::size_t>(ph.first_stage);
      const auto count = static_cast<std::size_t>(ph.count_stage);
      if (stage_index >= first
          && (count == std::dynamic_extent || stage_index - first < count))
      {
        return ph.uid;
      }
    }
    return std::nullopt;
  };

  for (const auto& e : elements) {
    if (!e.active.has_value() || !storage_carries_state(e, defaults)) {
      continue;
    }
    const auto* flags = std::get_if<std::vector<IntBool>>(&*e.active);
    if (flags == nullptr) {
      continue;
    }
    bool was_active = false;
    bool retired = false;
    for (std::size_t i = 0; i < flags->size(); ++i) {
      const bool is_active = (*flags)[i] != 0;
      if (is_active && !was_active && i > 0 && !e.eini.has_value()) {
        // Commissioned after the first stage: the LP pins the initial
        // state at `eini`.  Only a battery may default it to `emin`.
        const auto stage_uid =
            i < stages.size() ? std::format("{}", stages[i].uid) : "?";
        if (eini_defaults_to_emin) {
          result.warnings.push_back(std::format(
              "{} uid={} '{}': state-carrying storage is commissioned at "
              "stage uid={} (stage index {}) with no 'eini'; its initial "
              "state is fixed at 'emin'.  Set 'eini' to state the initial "
              "level explicitly",
              class_name,
              e.uid,
              e.name,
              stage_uid,
              i));
        } else {
          result.errors.push_back(std::format(
              "{} uid={} '{}': state-carrying storage is commissioned at "
              "stage uid={} (stage index {}, its first active stage) but "
              "has no 'eini'; the initial state at commissioning cannot be "
              "inherited from an earlier stage and must be given "
              "explicitly",
              class_name,
              e.uid,
              e.name,
              stage_uid,
              i));
        }
      }
      if (was_active && !is_active) {
        retired = true;
      }
      if (retired && is_active) {
        const auto stage_uid =
            i < stages.size() ? std::format("{}", stages[i].uid) : "?";
        const auto phase_uid = phase_uid_of(i);
        result.errors.push_back(std::format(
            "{} uid={} '{}': state-carrying storage becomes active again "
            "at stage uid={} (stage index {}{}) after having been retired; "
            "a storage with a state variable may be commissioned once "
            "(inactive -> active) and retired once (active -> inactive), "
            "but not switched back on (its state would re-enter "
            "unlinked).  Set use_state_variable=false / daily_cycle=true "
            "for a cyclic storage, or split it into two elements",
            class_name,
            e.uid,
            e.name,
            stage_uid,
            i,
            phase_uid ? std::format(", phase uid={}", *phase_uid) : ""));
        break;
      }
      was_active = was_active || is_active;
    }
  }
}

/// ``Battery.exclusive_charge_discharge = true`` without
/// ``commitment = true`` has no mode binaries to act on — it is ignored
/// at the LP; warn so the modeller notices.
void check_battery_exclusive_modes(ValidationResult& result,
                                   const Planning& planning)
{
  // A charge-mode Commitment also provides the mode
  // binaries the exclusivity row acts on.
  const auto has_charge_commitment = [&](const Battery& bat)
  {
    return std::ranges::any_of(
        planning.system.commitment_array,
        [&](const Commitment& c)
        {
          return c.is_charge_mode()
              && std::visit(
                     [&](const auto& v)
                     {
                       if constexpr (std::is_same_v<std::decay_t<decltype(v)>,
                                                    Uid>) {
                         return v == bat.uid;
                       } else {
                         return v == bat.name;
                       }
                     },
                     *c.battery);
        });
  };
  for (const auto& bat : planning.system.battery_array) {
    if (bat.exclusive_charge_discharge.value_or(false)
        && !bat.commitment.value_or(false) && !has_charge_commitment(bat))
    {
      result.warnings.push_back(std::format(
          "Battery '{}': exclusive_charge_discharge = true is ignored "
          "without commitment = true (no u_charge / u_discharge mode "
          "binaries to exclude).",
          bat.name));
    }
  }
}

/// `demand_emin_mode` / `Demand.emin_mode` names (demand_emin_mode.hpp),
/// an `emin_period` under `lman` (the lman path is stage-level only),
/// and a migration warning for an `emin` that changed formulation: a
/// demand with `emin` but neither `emin_mode` nor `emin_period` now gets
/// the served-load floor (the default) instead of the legacy `lman`
/// extra load.
void check_demand_emin_mode(ValidationResult& result, const Planning& planning)
{
  const auto& mo = planning.options.model_options;
  if (mo.demand_emin_mode && !parse_demand_emin_mode(*mo.demand_emin_mode)) {
    result.errors.push_back(
        std::format("model_options.demand_emin_mode '{}' must be 'served' "
                    "or 'lman'",
                    *mo.demand_emin_mode));
  }
  const PlanningOptionsLP options(planning.options);
  for (const auto& dem : planning.system.demand_array) {
    if (dem.emin_mode && !parse_demand_emin_mode(*dem.emin_mode)) {
      result.errors.push_back(
          std::format("Demand '{}': emin_mode '{}' must be 'served' or "
                      "'lman'",
                      dem.name,
                      *dem.emin_mode));
      continue;
    }
    const auto mode =
        options.demand_emin_mode(dem.emin_mode, dem.emin_period.has_value());
    if (mode == DemandEminMode::lman && dem.emin_period) {
      result.errors.push_back(std::format(
          "Demand '{}': emin_period '{}' needs emin_mode 'served' (the "
          "lman path is stage-level only)",
          dem.name,
          *dem.emin_period));
    }
    if (dem.emin && !dem.emin_mode && !dem.emin_period && !mo.demand_emin_mode)
    {
      result.warnings.push_back(std::format(
          "Demand '{}': emin acts on the served load (default emin_mode "
          "'served': Σ Δ·load + shortfall ≥ emin per stage, shortfall at "
          "ecost, hard without ecost); set emin_mode 'lman' for the legacy "
          "PLP extra load",
          dem.name));
    }
  }
}

/// `battery_flow_mode` / `Battery.flow_mode` / `battery_spill_check`
/// names, and the features a `single`-flow battery cannot represent with
/// one signed column (battery_flow_mode.hpp): rejected with an error, never
/// silently degraded.
void check_battery_flow_mode(ValidationResult& result, const Planning& planning)
{
  const auto& mo = planning.options.model_options;
  if (mo.battery_flow_mode && !parse_battery_flow_mode(*mo.battery_flow_mode)) {
    result.errors.push_back(
        std::format("model_options.battery_flow_mode '{}' must be 'split' or "
                    "'single'",
                    *mo.battery_flow_mode));
  }
  if (mo.battery_spill_check
      && !parse_battery_spill_check(*mo.battery_spill_check))
  {
    result.errors.push_back(
        std::format("model_options.battery_spill_check '{}' must be 'warn', "
                    "'error' or 'off'",
                    *mo.battery_spill_check));
  }
  if (mo.battery_spill_tol && *mo.battery_spill_tol < 0.0) {
    result.errors.push_back(
        std::format("model_options.battery_spill_tol must be >= 0 (got {})",
                    *mo.battery_spill_tol));
  }
  const PlanningOptionsLP options(planning.options);
  const auto& sys = planning.system;
  for (const auto& bat : sys.battery_array) {
    if (bat.flow_mode && !parse_battery_flow_mode(*bat.flow_mode)) {
      result.errors.push_back(
          std::format("Battery '{}': flow_mode '{}' must be 'split' or "
                      "'single'",
                      bat.name,
                      *bat.flow_mode));
      continue;
    }
    if (options.battery_flow_mode(bat.flow_mode) != BatteryFlowMode::single) {
      continue;
    }
    const auto reject = [&](std::string_view what)
    {
      result.errors.push_back(
          std::format("Battery '{}': flow_mode = single does not support {} "
                      "(one signed flow column has no separate charge / "
                      "discharge); use flow_mode = split "
                      "(battery_flow_mode=split)",
                      bat.name,
                      what));
    };
    if (!bat.bus) {
      reject("the multi-element definition (set `bus`)");
    }
    if (bat.source_generator) {
      reject("`source_generator` (generation-coupled internal bus)");
    }
    if (bat.commitment.value_or(false)) {
      reject("`commitment` (charge / discharge mode binaries)");
    }
    // A scalar 0 (e.g. `discharge_cost: 0` from a converter) is the
    // feature switched off.
    const auto nonzero = [](const OptTBRealFieldSched& f)
    {
      if (!f) {
        return false;
      }
      const auto* v = std::get_if<double>(&*f);
      return v == nullptr || *v != 0.0;
    };
    if (nonzero(bat.pmin_charge) || nonzero(bat.pmin_discharge)) {
      reject("`pmin_charge` / `pmin_discharge` floors");
    }
    if (nonzero(bat.charge_cost) || nonzero(bat.discharge_cost)) {
      reject("`charge_cost` / `discharge_cost` (a cost on |p|)");
    }
    if (bat.max_cycles_day) {
      reject("`max_cycles_day` (discharge throughput)");
    }
    if (bat.reserve_sustain_hours || bat.reserve_energy_usage_up
        || bat.reserve_energy_usage_down || bat.reserve_discharge_credit)
    {
      reject("native BESS reserve rows (`reserve_*`)");
    }
    if (bat.power_capacity || bat.power_expcap || bat.power_expmod
        || bat.power_capmax || bat.power_annual_capcost
        || bat.power_overnight_capcost || bat.power_fixed_om_cost
        || bat.energy_power_ratio)
    {
      reject("power-axis expansion (`power_*`, `energy_power_ratio`)");
    }
    if (options
            .storage_integration(bat.storage_integration,
                                 /*reservoir=*/false)
            .banded())
    {
      reject("banded storage_integration (use `block`)");
    }
    const auto gen_name = bat.name + "_gen";
    const auto dem_name = bat.name + "_dem";
    const auto names_synthetic = [&](const SingleId& sid)
    {
      const auto* n = std::get_if<Name>(&sid);
      return n != nullptr && (*n == gen_name || *n == dem_name);
    };
    for (const auto& rz : sys.reserve_zone_array) {
      bool hit = std::ranges::any_of(rz.contingency_generators, names_synthetic)
          || std::ranges::any_of(rz.contingency_demands, names_synthetic)
          || std::ranges::any_of(rz.demands, names_synthetic);
      for (const auto* groups : {&rz.urcontingencies, &rz.drcontingencies}) {
        for (const auto& cg : *groups) {
          hit = hit || std::ranges::any_of(cg.generators, names_synthetic)
              || std::ranges::any_of(cg.demands, names_synthetic);
        }
      }
      if (hit) {
        reject(
            std::format("ReserveZone '{}' referencing {} / {} (these "
                        "synthetic elements do not exist)",
                        rz.name,
                        gen_name,
                        dem_name));
      }
    }
    for (const auto& cm : sys.commitment_array) {
      if (names_synthetic(cm.generator)
          || (cm.demand && names_synthetic(*cm.demand)))
      {
        reject(std::format("Commitment '{}' on {}", cm.name, gen_name));
      }
    }
    for (const auto& rp : sys.reserve_provision_array) {
      if (const auto* n =
              rp.generator ? std::get_if<Name>(&*rp.generator) : nullptr;
          n != nullptr && *n == gen_name)
      {
        reject(std::format("ReserveProvision '{}' on its discharge generator",
                           rp.name));
      }
    }
    for (const auto& cm : sys.commitment_array) {
      if (!cm.battery) {
        continue;
      }
      const bool hit = std::visit(
          [&](const auto& v)
          {
            if constexpr (std::is_same_v<std::decay_t<decltype(v)>, Uid>) {
              return v == bat.uid;
            } else {
              return v == bat.name;
            }
          },
          *cm.battery);
      if (hit) {
        reject(std::format("battery-mode Commitment '{}'", cm.name));
      }
    }
  }
}

/// Commitment targets: exactly one of `generator`,
/// `demand`, `battery`; `mode` only with `battery`; one commitment per
/// battery mode; generator-only fields rejected on a demand / charge
/// target; `model_options.battery_commitment_model` name.
void check_commitment_targets(ValidationResult& result,
                              const Planning& planning)
{
  const auto& sys = planning.system;
  if (const auto& m = planning.options.model_options.battery_commitment_model;
      m && *m != "converter" && *m != "commitment")
  {
    result.errors.push_back(
        std::format("model_options.battery_commitment_model '{}' must be "
                    "'converter' or 'commitment'",
                    *m));
  }
  const auto matches = [](const SingleId& sid, Uid uid, const Name& name)
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      return *u == uid;
    }
    const auto* n = std::get_if<Name>(&sid);
    return n != nullptr && *n == name;
  };
  std::set<std::pair<Uid, bool>> battery_modes;
  for (const auto& cm : sys.commitment_array) {
    const bool has_gen = !std::holds_alternative<Uid>(cm.generator)
        || std::get<Uid>(cm.generator) != unknown_uid;
    const int ntargets = static_cast<int>(has_gen)
        + static_cast<int>(cm.demand.has_value())
        + static_cast<int>(cm.battery.has_value());
    if (ntargets != 1) {
      result.errors.push_back(std::format(
          "Commitment uid={} '{}': set exactly one of generator, demand or "
          "battery (got {})",
          cm.uid,
          cm.name,
          ntargets));
      continue;
    }
    if (cm.mode && !cm.battery) {
      result.errors.push_back(
          std::format("Commitment uid={} '{}': mode is only valid with "
                      "battery",
                      cm.uid,
                      cm.name));
    }
    if (cm.mode && *cm.mode != "charge" && *cm.mode != "discharge") {
      result.errors.push_back(
          std::format("Commitment uid={} '{}': mode '{}' must be 'charge' "
                      "or 'discharge'",
                      cm.uid,
                      cm.name,
                      *cm.mode));
    }
    if (cm.demand
        && std::ranges::none_of(sys.demand_array,
                                [&](const Demand& d)
                                { return matches(*cm.demand, d.uid, d.name); })
        && !synthetic_battery_member_exists(
            *cm.demand, sys.battery_array, "_dem"))
    {
      result.errors.push_back(std::format(
          "Commitment uid={} '{}': demand not found", cm.uid, cm.name));
    }
    if (cm.battery) {
      const auto bat =
          std::ranges::find_if(sys.battery_array,
                               [&](const Battery& b)
                               { return matches(*cm.battery, b.uid, b.name); });
      if (bat == sys.battery_array.end()) {
        result.errors.push_back(std::format(
            "Commitment uid={} '{}': battery not found", cm.uid, cm.name));
      } else if (!battery_modes.emplace(bat->uid, cm.is_charge_mode()).second) {
        result.errors.push_back(
            std::format("Commitment uid={} '{}': battery '{}' already has a {} "
                        "commitment (one per mode)",
                        cm.uid,
                        cm.name,
                        bat->name,
                        cm.is_charge_mode() ? "charge" : "discharge"));
      }
    }
    // Demand-side targets: the gated column is a load, not a generator.
    if (cm.demand || cm.is_charge_mode()) {
      const bool gen_only = cm.noload_fuel.value_or(0.0) != 0.0
          || cm.uc_formulation.value_or("") == "power_based"
          || !cm.startup_trajectory.empty() || !cm.shutdown_trajectory.empty();
      if (gen_only) {
        result.errors.push_back(std::format(
            "Commitment uid={} '{}': noload_fuel, uc_formulation = "
            "power_based and start-up / shut-down trajectories apply to "
            "generator (or battery discharge) commitments only",
            cm.uid,
            cm.name));
      }
    }
  }
}

/// True when @p field is unset, or an inline scalar 0.
template<typename Field>
[[nodiscard]] bool commitment_bound_zero_or_unset(const Field& field)
{
  if (!field) {
    return true;
  }
  const auto* v = std::get_if<Real>(&*field);
  return v != nullptr && *v == 0.0;
}

/// A generator's column upper bound is finite when it sets `pmax` or
/// `capacity`, or is marked for expansion (`expcap`·`expmod`; its
/// capacity column is then bounded by `capmax` or `expcap`·`expmod`).
/// File-backed values are taken as finite (the LP build checks them).
[[nodiscard]] bool commitment_generator_has_upper_bound(const Generator& gen)
{
  return gen.pmax.has_value() || gen.capacity.has_value()
      || (!commitment_bound_zero_or_unset(gen.expcap)
          && !commitment_bound_zero_or_unset(gen.expmod));
}

[[nodiscard]] bool commitment_demand_has_upper_bound(const Demand& dem)
{
  return dem.lmax.has_value() || dem.capacity.has_value()
      || (!commitment_bound_zero_or_unset(dem.expcap)
          && !commitment_bound_zero_or_unset(dem.expmod));
}

/// Mirrors CommitmentLP: a commitment uses the gated column's Pmax when
/// it has a conditional pmin, ramps, wear, start / no-load costs or the
/// power-based rows.  Without any of these its gate `p <= Pmax*u` is
/// vacuous on an unbounded column and the LP omits it (no error).
[[nodiscard]] bool commitment_uses_pmax(const Commitment& c,
                                        bool global_power_based)
{
  return !commitment_bound_zero_or_unset(c.pmin) || c.startup_cost
      || c.shutdown_cost || c.startup_wear_cost || c.wear_hour_cost
      || c.wear_load_cost || c.ramp_up || c.ramp_down || c.startup_ramp
      || c.shutdown_ramp || c.hot_start_cost || c.warm_start_cost
      || c.cold_start_cost || c.noload_cost.value_or(0.0) != 0.0
      || c.noload_fuel.value_or(0.0) != 0.0
      || (!c.demand && c.is_power_based(global_power_based));
}

/// A Commitment that uses Pmax (commitment_uses_pmax) needs a finite
/// upper bound on the column it gates: the big-M of `gen <= Pmax*u` and
/// the ramp / wear defaults.  Checked here, before LP build, for explicit
/// Commitments, SimpleCommitments and the battery mode commitments that
/// `System::expand_batteries` synthesises (CommitmentLP / ConverterLP
/// reject the same LPs at build time).  A commitment that uses no Pmax
/// (e.g. the cost-free legacy `uc_<bat>_gen` of a battery with no power
/// rating, `battery_commitment_synthetic`) is accepted: its gate row is
/// omitted.
void check_commitment_upper_bounds(ValidationResult& result,
                                   const Planning& planning)
{
  const auto& sys = planning.system;
  const PlanningOptionsLP options(planning.options);
  const bool global_pb = options.uc_power_based();
  const auto matches = [](const SingleId& sid, Uid uid, const Name& name)
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      return *u == uid;
    }
    const auto* n = std::get_if<Name>(&sid);
    return n != nullptr && *n == name;
  };

  for (const auto& cm : sys.commitment_array) {
    if (cm.battery || !commitment_uses_pmax(cm, global_pb)) {
      continue;  // battery modes: checked with the battery below
    }
    if (cm.demand) {
      const auto dem = std::ranges::find_if(
          sys.demand_array,
          [&](const Demand& d) { return matches(*cm.demand, d.uid, d.name); });
      if (dem != sys.demand_array.end()
          && !commitment_demand_has_upper_bound(*dem))
      {
        result.errors.push_back(std::format(
            "Commitment uid={} '{}': demand '{}' (uid {}) has no finite "
            "upper bound (set lmax or capacity); the commitment's pmin / "
            "ramps / costs use it as big-M (load <= Lmax*u)",
            cm.uid,
            cm.name,
            dem->name,
            dem->uid));
      }
      continue;
    }
    const auto gen =
        std::ranges::find_if(sys.generator_array,
                             [&](const Generator& g)
                             { return matches(cm.generator, g.uid, g.name); });
    if (gen != sys.generator_array.end()
        && !commitment_generator_has_upper_bound(*gen))
    {
      result.errors.push_back(std::format(
          "Commitment uid={} '{}': generator '{}' (uid {}) has no finite "
          "upper bound (set pmax, capacity, or an expansion expcap·expmod); "
          "the commitment's pmin / ramps / costs use it as big-M (gen <= "
          "Pmax*u, ramp and wear defaults)",
          cm.uid,
          cm.name,
          gen->name,
          gen->uid));
    }
  }

  // A SimpleCommitment becomes a Commitment on the same generator
  // (System::fold_legacy_simple_commitments) whose pmin is
  // dispatch_pmin, else the generator pmin.
  for (const auto& sc : sys.simple_commitment_array) {
    const auto gen =
        std::ranges::find_if(sys.generator_array,
                             [&](const Generator& g)
                             { return matches(sc.generator, g.uid, g.name); });
    if (gen == sys.generator_array.end()
        || commitment_generator_has_upper_bound(*gen))
    {
      continue;
    }
    const bool uses_pmax = !commitment_bound_zero_or_unset(sc.dispatch_pmin)
        || !commitment_bound_zero_or_unset(gen->pmin) || global_pb;
    if (uses_pmax) {
      result.errors.push_back(std::format(
          "SimpleCommitment uid={} '{}': generator '{}' (uid {}) has no "
          "finite upper bound (set pmax, capacity, or an expansion "
          "expcap·expmod); its dispatch pmin uses it as big-M",
          sc.uid,
          sc.name,
          gen->name,
          gen->uid));
    }
  }

  // Bus-form batteries.  `uc_<bat>_gen` (synthesised when the battery
  // asks for commitment, or always under the legacy
  // `battery_commitment_synthetic`) gates
  // `<bat>_gen`, bounded by `pmax_discharge`, else the inline power axis
  // (battery_discharge_power_bound); a charge-mode commitment gates
  // `<bat>_dem`, bounded by `pmax_charge`.  A side needs that bound when
  // its gate is used: a mode floor (pmin_*), a commitment field using
  // Pmax, the charge / discharge exclusivity (both sides), or the
  // Converter's own u_charge binary (Battery.commitment, converter model).
  const bool uniform_model =
      planning.options.model_options.battery_commitment_model.value_or("")
      == "commitment";
  for (const auto& bat : sys.battery_array) {
    if (!bat.bus
        || options.battery_flow_mode(bat.flow_mode) == BatteryFlowMode::single)
    {
      continue;
    }
    const auto mode_cmt = [&](bool charge) -> const Commitment*
    {
      const auto it = std::ranges::find_if(
          sys.commitment_array,
          [&](const Commitment& c)
          {
            return c.battery && c.is_charge_mode() == charge
                && matches(*c.battery, bat.uid, bat.name);
          });
      return it == sys.commitment_array.end() ? nullptr : &*it;
    };
    const auto* user_dis = mode_cmt(false);
    const auto* user_chg = mode_cmt(true);
    const bool bat_commitment = bat.commitment.value_or(false);
    const bool dis_committed = bat_commitment || user_dis != nullptr;
    const bool chg_committed = bat_commitment || user_chg != nullptr;
    // The exclusivity row pairs the charge mode binary with the status
    // of uc_<bat>_gen (synthesised whenever the charge mode is committed).
    const bool exclusive =
        bat.exclusive_charge_discharge.value_or(true) && chg_committed;
    const auto side_uses = [&](const Commitment* user,
                               const OptTBRealFieldSched& bat_pmin,
                               bool committed)
    {
      if (user != nullptr
          && (commitment_uses_pmax(*user, global_pb)
              || (!user->pmin && !commitment_bound_zero_or_unset(bat_pmin))))
      {
        return true;
      }
      return committed && !commitment_bound_zero_or_unset(bat_pmin);
    };
    const bool dis_needed =
        exclusive || side_uses(user_dis, bat.pmin_discharge, dis_committed);
    const bool chg_needed = exclusive
        || (bat_commitment && !uniform_model && user_chg == nullptr)
        || side_uses(user_chg, bat.pmin_charge, chg_committed);
    if (dis_needed && !bat.pmax_discharge
        && !battery_discharge_power_bound(bat))
    {
      result.errors.push_back(std::format(
          "Battery uid={} '{}': its discharge commitment 'uc_{}_gen' gates "
          "'{}_gen' (mode floor or charge / discharge exclusivity), which "
          "has no finite power bound; set pmax_discharge, or an inline "
          "power_capmax / power_capacity (+ power_expcap·power_expmod)",
          bat.uid,
          bat.name,
          bat.name,
          bat.name));
    }
    if (chg_needed && !bat.pmax_charge) {
      result.errors.push_back(std::format(
          "Battery uid={} '{}': the charge-mode commitment gates '{}_dem' "
          "(mode floor or charge / discharge exclusivity), which has no "
          "finite bound; set pmax_charge",
          bat.uid,
          bat.name,
          bat.name));
    }
  }
}

void check_storage_activation(ValidationResult& result,
                              const Planning& planning)
{
  namespace sd = storage_state_defaults;
  const auto& sys = planning.system;
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.reservoir_array},
                                 Reservoir::class_name.full_name(),
                                 sd::reservoir);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.battery_array},
                                 Battery::class_name.full_name(),
                                 sd::battery,
                                 /*eini_defaults_to_emin=*/true);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.lng_terminal_array},
                                 LngTerminal::class_name.full_name(),
                                 sd::lng_terminal);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.thermal_storage_array},
                                 ThermalStorage::class_name.full_name(),
                                 sd::thermal_storage);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.hydrogen_storage_array},
                                 HydrogenStorage::class_name.full_name(),
                                 sd::hydrogen_storage);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.ammonia_storage_array},
                                 AmmoniaStorage::class_name.full_name(),
                                 sd::ammonia_storage);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.commodity_storage_array},
                                 CommodityStorage::class_name.full_name(),
                                 sd::commodity_storage);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.volume_right_array},
                                 VolumeRight::class_name.full_name(),
                                 sd::volume_right);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.allowance_pool_array},
                                 AllowancePool::class_name.full_name(),
                                 sd::allowance_pool);
}

/// Activity of an element in stage @p i: nullopt when it cannot be decided
/// here (file schedule, vector shorter than the stage list).
[[nodiscard]] std::optional<bool> active_at(const OptActive& active,
                                            std::size_t i)
{
  if (!active.has_value()) {
    return true;
  }
  if (const auto* flag = std::get_if<IntBool>(&*active)) {
    return *flag != 0;
  }
  if (const auto* flags = std::get_if<std::vector<IntBool>>(&*active);
      flags != nullptr && i < flags->size())
  {
    return (*flags)[i] != 0;
  }
  return std::nullopt;
}

template<typename Element>
[[nodiscard]] const Element* find_by_sid(const std::vector<Element>& elements,
                                         const SingleId& sid)
{
  for (const auto& e : elements) {
    const bool match = std::holds_alternative<Uid>(sid)
        ? e.uid == std::get<Uid>(sid)
        : e.name == std::get<Name>(sid);
    if (match) {
      return &e;
    }
  }
  return nullptr;
}

/// Security-constrained dispatch (`model_options.contingency_*` and
/// `contingency_array`): option names and ranges, the monolithic-only
/// method gate, and the contingency elements (branches exist, no
/// generator contingencies yet, valid rating / penalty).  The
/// contingency elements are checked even with `contingency_mode = off`
/// (inert, but a typo should not wait for the first N-1 run).
void check_contingencies(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto cfg = ContingencyConfig::from(planning.options.model_options);
  if (!cfg) {
    result.errors.push_back(std::format("model_options: {}", cfg.error()));
  }
  const bool on = cfg && cfg->mode != ContingencyMode::off;
  if (on) {
    const auto method =
        planning.options.method.value_or(MethodType::monolithic);
    if (method != MethodType::monolithic) {
      result.errors.emplace_back(
          "contingency_mode is supported on method = 'monolithic' only "
          "(the SDDP / cascade row pool is not implemented yet); set "
          "contingency_mode = 'off' or method = 'monolithic'");
    }
    if (planning.options.model_options.use_single_bus.value_or(false)) {
      result.warnings.emplace_back(
          "contingency_mode is set but use_single_bus = true: no network, "
          "the contingency check is skipped");
    }
    for (const auto& line : sys.line_array) {
      if (line.expcap.has_value() || line.expmod.has_value()) {
        result.errors.push_back(std::format(
            "Line '{}': expansion candidates are not supported with "
            "contingency_mode (N-1 in expansion is Phase 3); remove "
            "expcap / expmod or set contingency_mode = 'off'",
            line.name));
      }
    }
  }
  std::set<Uid> uids;
  for (const auto& c : sys.contingency_array) {
    if (!uids.insert(c.uid).second) {
      result.errors.push_back(
          std::format("Contingency '{}': duplicate uid {}", c.name, c.uid));
    }
    if (!c.generators.empty()) {
      result.errors.push_back(std::format(
          "Contingency '{}': generator contingencies ('generators') are "
          "not implemented yet (Phase 1); list branches in 'lines' only",
          c.name));
    }
    if (c.lines.empty()) {
      result.errors.push_back(std::format(
          "Contingency '{}': 'lines' is empty (give the branches that "
          "trip together)",
          c.name));
    }
    for (const auto& sid : c.lines) {
      if (find_by_sid(sys.line_array, sid) == nullptr) {
        result.errors.push_back(
            std::format("Contingency '{}': unknown line {}",
                        c.name,
                        std::holds_alternative<Uid>(sid)
                            ? std::format("uid {}", std::get<Uid>(sid))
                            : std::format("'{}'", std::get<Name>(sid))));
      }
    }
    if (ContingencyRating r {};
        c.rating.has_value() && !parse_rating(c.rating.value_or(""), r))
    {
      result.errors.push_back(std::format(
          "Contingency '{}': rating must be normal, lte or ste (got '{}')",
          c.name,
          c.rating.value_or("")));
    }
    if (const double pen = c.penalty.value_or(0.0);
        !std::isfinite(pen) || pen < 0.0)
    {
      result.errors.push_back(std::format(
          "Contingency '{}': penalty must be finite and >= 0", c.name));
    }
  }
}

/// Water rights must not draw on a water source that is not in the
/// system: a VolumeRight whose `reservoir` is inactive, or a FlowRight
/// whose `junction_a` (source) is inactive, in a stage where the right is
/// active would be served without physical water (and a non-consumptive
/// right would credit `junction_b` with water debited nowhere).  Reported
/// once per (right, first offending stage).
void check_water_right_sources(ValidationResult& result,
                               const Planning& planning)
{
  const auto& stages = planning.simulation.stage_array;
  const auto& phases = planning.simulation.phase_array;
  const auto& sys = planning.system;
  const auto where = [&](std::size_t i)
  {
    std::string text = std::format("stage uid={}", stages[i].uid);
    for (const auto& ph : phases) {
      const auto first = static_cast<std::size_t>(ph.first_stage);
      const auto count = static_cast<std::size_t>(ph.count_stage);
      if (i >= first && (count == std::dynamic_extent || i - first < count)) {
        text += std::format(", phase uid={}", ph.uid);
        break;
      }
    }
    return text;
  };
  const auto first_conflict =
      [&](const OptActive& right_active,
          const OptActive& source_active) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < stages.size(); ++i) {
      if (active_at(right_active, i).value_or(false)
          && !active_at(source_active, i).value_or(true))
      {
        return i;
      }
    }
    return std::nullopt;
  };

  // A state-carrying reservoir whose junction is out of service while the
  // reservoir is active builds nothing there (no balance row to sit on),
  // so its volume chain breaks and restarts at the next active stage with
  // a free initial volume (free water).  Its effective activity must
  // follow the junction: set the reservoir's `active` to match.
  for (const auto& rsv : sys.reservoir_array) {
    if (!storage_carries_state(rsv, storage_state_defaults::reservoir)) {
      continue;
    }
    const auto* junction = find_by_sid(sys.junction_array, rsv.junction);
    if (junction == nullptr) {
      continue;  // unresolved reference: reported by referential integrity
    }
    if (const auto i = first_conflict(rsv.active, junction->active)) {
      result.errors.push_back(std::format(
          "Reservoir uid={} '{}': its junction uid={} '{}' is inactive at "
          "{} while the reservoir is active; the reservoir cannot be built "
          "there and its volume would restart unlinked (free water) at the "
          "next active stage.  Make the reservoir's 'active' follow its "
          "junction",
          rsv.uid,
          rsv.name,
          junction->uid,
          junction->name,
          where(*i)));
    }
  }

  for (const auto& vr : sys.volume_right_array) {
    if (!vr.reservoir.has_value()) {
      continue;
    }
    const auto* rsv = find_by_sid(sys.reservoir_array, *vr.reservoir);
    if (rsv == nullptr) {
      continue;  // unresolved reference: reported by referential integrity
    }
    if (const auto i = first_conflict(vr.active, rsv->active)) {
      result.errors.push_back(std::format(
          "VolumeRight uid={} '{}': its reservoir uid={} '{}' is inactive "
          "at {} while the right is active; the right would withdraw "
          "water that is not in the system.  Deactivate the right there or "
          "keep the reservoir active",
          vr.uid,
          vr.name,
          rsv->uid,
          rsv->name,
          where(*i)));
    }
  }

  for (const auto& fr : sys.flow_right_array) {
    if (!fr.junction_a.has_value()) {
      continue;
    }
    const auto* ja = find_by_sid(sys.junction_array, *fr.junction_a);
    if (ja == nullptr) {
      continue;  // unresolved reference: reported by referential integrity
    }
    if (const auto i = first_conflict(fr.active, ja->active)) {
      const bool consumptive = fr.consumptive.value_or(true);
      result.errors.push_back(std::format(
          "FlowRight uid={} '{}': its source junction_a uid={} '{}' is "
          "inactive at {} while the right is active; the right would be "
          "served without water{}.  Deactivate the right there or keep "
          "the junction active",
          fr.uid,
          fr.name,
          ja->uid,
          ja->name,
          where(*i),
          consumptive ? ""
                      : " (and its return flow would create water at "
                        "junction_b)"));
    }
  }
}

/// "stage uid=…, phase uid=…" label for global stage index @p i.
[[nodiscard]] std::string stage_phase_label(const Planning& planning,
                                            std::size_t i)
{
  const auto& stages = planning.simulation.stage_array;
  std::string text = std::format("stage uid={}", stages[i].uid);
  for (const auto& ph : planning.simulation.phase_array) {
    const auto first = static_cast<std::size_t>(ph.first_stage);
    const auto count = static_cast<std::size_t>(ph.count_stage);
    if (i >= first && (count == std::dynamic_extent || i - first < count)) {
      text += std::format(", phase uid={}", ph.uid);
      break;
    }
  }
  return text;
}

/// First stage where the coupler (@p coupler_active) and its partner
/// (@p partner_active) disagree.  With @p both_ways false only "coupler
/// active, partner inactive" counts (shared partners — a junction, a gas
/// node, a bus — are legitimately active without this coupler).  Stages
/// whose activity cannot be decided here (file schedules) are skipped.
[[nodiscard]] std::optional<std::size_t> first_coupling_divergence(
    std::size_t nstages,
    const OptActive& coupler_active,
    const OptActive& partner_active,
    bool both_ways)
{
  for (std::size_t i = 0; i < nstages; ++i) {
    const auto c = active_at(coupler_active, i);
    const auto p = active_at(partner_active, i);
    if (!c || !p) {
      continue;
    }
    if ((*c && !*p) || (both_ways && !*c && *p)) {
      return i;
    }
  }
  return std::nullopt;
}

/// Couplers (Turbine, GasTurbine, Converter, Pump, electric
/// GasCompressor) are the only path through which their partner converts
/// a resource.  A coupled pair with divergent `active` schedules leaves a
/// stage where the conversion row cannot be written: the LP closes the
/// partner's producing column there (fail-closed backstop, see
/// coupler_fail_closed.hpp), but the input is inconsistent and is
/// reported here.  Also rejected: two turbines on one generator, and a
/// `must_run` commitment whose unit's coupler is inactive (the backstop
/// would make it infeasible).
void check_coupler_activation(ValidationResult& result,
                              const Planning& planning)
{
  const auto& sys = planning.system;
  const auto nstages = planning.simulation.stage_array.size();

  const auto check_pair = [&](std::string_view cls,
                              Uid uid,
                              std::string_view name,
                              const OptActive& active,
                              std::string_view role,
                              std::string_view pcls,
                              const auto* partner,
                              bool both_ways)
  {
    if (partner == nullptr) {
      return;  // unresolved reference: reported by referential integrity
    }
    const auto i =
        first_coupling_divergence(nstages, active, partner->active, both_ways);
    if (!i) {
      return;
    }
    const bool coupler_on = active_at(active, *i).value_or(true);
    result.errors.push_back(std::format(
        "{} uid={} '{}': its {} {} uid={} '{}' is {} at {} while the {} is "
        "{}; a coupler and its partner must share the active schedule "
        "(the conversion row cannot be written there)",
        cls,
        uid,
        name,
        role,
        pcls,
        partner->uid,
        partner->name,
        coupler_on ? "inactive" : "active",
        stage_phase_label(planning, *i),
        cls,
        coupler_on ? "active" : "inactive"));
  };

  // generator → turbines feeding it (two turbines on one generator).
  // Keyed by array index so the report order is deterministic.
  std::map<std::size_t, std::vector<const Turbine*>> gen_turb;
  for (const auto& t : sys.turbine_array) {
    const auto cls = Turbine::class_name.full_name();
    const auto* gen = find_by_sid(sys.generator_array, t.generator);
    if (gen != nullptr) {
      const auto gidx = static_cast<std::size_t>(
          std::distance(sys.generator_array.data(), gen));
      gen_turb[gidx].push_back(&t);
    }
    check_pair(
        cls, t.uid, t.name, t.active, "generator", "Generator", gen, true);
    if (t.flow) {
      check_pair(cls,
                 t.uid,
                 t.name,
                 t.active,
                 "flow",
                 "Flow",
                 find_by_sid(sys.flow_array, *t.flow),
                 true);
    }
    if (t.waterway) {
      check_pair(cls,
                 t.uid,
                 t.name,
                 t.active,
                 "waterway",
                 "Waterway",
                 find_by_sid(sys.waterway_array, *t.waterway),
                 false);
    }
    if (t.junction_a) {
      check_pair(cls,
                 t.uid,
                 t.name,
                 t.active,
                 "junction_a",
                 "Junction",
                 find_by_sid(sys.junction_array, *t.junction_a),
                 false);
    }
    if (t.junction_b) {
      check_pair(cls,
                 t.uid,
                 t.name,
                 t.active,
                 "junction_b",
                 "Junction",
                 find_by_sid(sys.junction_array, *t.junction_b),
                 false);
    }
  }
  for (const auto& [gidx, turbs] : gen_turb) {
    if (turbs.size() > 1) {
      const auto& gen = sys.generator_array[gidx];
      std::string names;
      for (const auto* t : turbs) {
        names += std::format(
            "{}uid={} '{}'", names.empty() ? "" : ", ", t->uid, t->name);
      }
      result.errors.push_back(std::format(
          "Generator uid={} '{}' is fed by {} turbines ({}); a generator "
          "has at most one turbine",
          gen.uid,
          gen.name,
          turbs.size(),
          names));
    }
  }

  for (const auto& gt : sys.gas_turbine_array) {
    const auto cls = GasTurbine::class_name.full_name();
    check_pair(cls,
               gt.uid,
               gt.name,
               gt.active,
               "generator",
               "Generator",
               find_by_sid(sys.generator_array, gt.generator),
               true);
    check_pair(cls,
               gt.uid,
               gt.name,
               gt.active,
               "gas_node",
               "GasNode",
               find_by_sid(sys.gas_node_array, gt.gas_node),
               false);
  }

  for (const auto& cv : sys.converter_array) {
    const auto cls = Converter::class_name.full_name();
    check_pair(cls,
               cv.uid,
               cv.name,
               cv.active,
               "battery",
               "Battery",
               find_by_sid(sys.battery_array, cv.battery),
               true);
    check_pair(cls,
               cv.uid,
               cv.name,
               cv.active,
               "generator",
               "Generator",
               find_by_sid(sys.generator_array, cv.generator),
               true);
  }

  for (const auto& pm : sys.pump_array) {
    const auto cls = Pump::class_name.full_name();
    check_pair(cls,
               pm.uid,
               pm.name,
               pm.active,
               "waterway",
               "Waterway",
               find_by_sid(sys.waterway_array, pm.waterway),
               true);
    check_pair(cls,
               pm.uid,
               pm.name,
               pm.active,
               "load demand",
               "Demand",
               find_by_sid(sys.demand_array, pm.demand),
               true);
  }

  for (const auto& cs : sys.gas_compressor_array) {
    if (cs.drive_enum() != GasCompressorDrive::electric) {
      continue;
    }
    const auto& bus_sid = cs.bus;
    if (!bus_sid.has_value()) {
      continue;
    }
    check_pair(GasCompressor::class_name.full_name(),
               cs.uid,
               cs.name,
               cs.active,
               "motor bus",
               "Bus",
               find_by_sid(sys.bus_array, *bus_sid),
               false);
  }

  // must_run unit whose coupler is inactive while unit + commitment are on.
  for (const auto& cm : sys.commitment_array) {
    if (!cm.must_run.value_or(false)) {
      continue;
    }
    const auto* gen = find_by_sid(sys.generator_array, cm.generator);
    if (gen == nullptr) {
      continue;
    }
    const auto report = [&](std::string_view ccls,
                            Uid cuid,
                            std::string_view cname,
                            const OptActive& cactive)
    {
      for (std::size_t i = 0; i < nstages; ++i) {
        if (active_at(cm.active, i).value_or(false)
            && active_at(gen->active, i).value_or(false)
            && !active_at(cactive, i).value_or(true))
        {
          result.errors.push_back(std::format(
              "Commitment uid={} '{}': must_run unit Generator uid={} '{}' "
              "has its {} uid={} '{}' inactive at {}; the unit cannot "
              "produce there, so must_run is infeasible",
              cm.uid,
              cm.name,
              gen->uid,
              gen->name,
              ccls,
              cuid,
              cname,
              stage_phase_label(planning, i)));
          return;
        }
      }
    };
    for (const auto& t : sys.turbine_array) {
      if (find_by_sid(sys.generator_array, t.generator) == gen) {
        report(Turbine::class_name.full_name(), t.uid, t.name, t.active);
      }
    }
    for (const auto& gt : sys.gas_turbine_array) {
      if (find_by_sid(sys.generator_array, gt.generator) == gen) {
        report(GasTurbine::class_name.full_name(), gt.uid, gt.name, gt.active);
      }
    }
    for (const auto& cv : sys.converter_array) {
      if (find_by_sid(sys.generator_array, cv.generator) == gen) {
        report(Converter::class_name.full_name(), cv.uid, cv.name, cv.active);
      }
    }
  }
}

/// `uc_formulation` names (global and per unit) and the power-based
/// start-up / shut-down trajectory data.
void check_uc_formulation(ValidationResult& result, const Planning& planning)
{
  const auto valid = [](const OptName& v)
  { return !v || *v == "energy_block" || *v == "power_based"; };
  const auto& global = planning.options.model_options.uc_formulation;
  if (!valid(global)) {
    result.errors.push_back(
        std::format("model_options.uc_formulation '{}' must be "
                    "'energy_block' or 'power_based'",
                    global.value_or("")));
  }
  const bool global_pb = global.value_or("") == "power_based";
  for (const auto& cm : planning.system.commitment_array) {
    if (!valid(cm.uc_formulation)) {
      result.errors.push_back(
          std::format("Commitment '{}': uc_formulation '{}' must be "
                      "'energy_block' or 'power_based'",
                      cm.name,
                      cm.uc_formulation.value_or("")));
      continue;
    }
    const bool has_traj =
        !cm.startup_trajectory.empty() || !cm.shutdown_trajectory.empty();
    if (cm.trajectory_step && *cm.trajectory_step <= 0.0) {
      result.errors.push_back(
          std::format("Commitment '{}': trajectory_step must be > 0 (got {})",
                      cm.name,
                      *cm.trajectory_step));
    }
    for (const auto* traj : {&cm.startup_trajectory, &cm.shutdown_trajectory}) {
      if (std::ranges::any_of(*traj, [](double x) { return x < 0.0; })) {
        result.errors.push_back(std::format(
            "Commitment '{}': start-up / shut-down trajectory powers must "
            "be >= 0",
            cm.name));
      }
    }
    if (!has_traj) {
      continue;
    }
    if (!cm.is_power_based(global_pb)) {
      result.warnings.push_back(
          std::format("Commitment '{}': startup_trajectory / "
                      "shutdown_trajectory are only used by "
                      "uc_formulation 'power_based' (ignored)",
                      cm.name));
      continue;
    }
    const double step = cm.trajectory_step.value_or(1.0);
    const double span = step
        * static_cast<double>(cm.startup_trajectory.size()
                              + cm.shutdown_trajectory.size());
    if (cm.min_down_time.value_or(0.0) + 1e-9 < span) {
      result.warnings.push_back(std::format(
          "Commitment '{}': min_down_time {} h is shorter than the start-up "
          "+ shut-down trajectories ({} h); a shut-down and the next start "
          "can overlap",
          cm.name,
          cm.min_down_time.value_or(0.0),
          span));
    }
  }
}

/// `Generator.emission_captures[].rate/cost` given as a file schedule: the
/// LP layer cannot read it (no InputContext there) and used to treat it
/// as 0 (overstated emissions); reject it with the element named.
void check_emission_captures(ValidationResult& result, const Planning& planning)
{
  const auto is_file = [](const OptTRealFieldSched& f)
  { return f.has_value() && std::holds_alternative<FileSched>(*f); };
  for (const auto& gen : planning.system.generator_array) {
    for (const auto& cap : gen.emission_captures) {
      for (const auto& [field, sched] :
           {std::pair {"rate", &cap.rate}, std::pair {"cost", &cap.cost}})
      {
        if (is_file(*sched)) {
          result.errors.push_back(std::format(
              "Generator '{}': emission_captures[].{} as a file schedule "
              "is not supported (use a scalar or a per-stage array)",
              gen.name,
              field));
        }
      }
    }
  }
}

/// `AllowancePool` carries the capacity / expansion fields of the JSON
/// schema, but `AllowancePoolLP` is not a capacity object: none of them
/// reaches the LP (the bank is bounded by `emin` / `emax` only).  A set
/// field would be silently ignored, so it is an error.
void check_allowance_pool_capacity(ValidationResult& result,
                                   const Planning& planning)
{
  for (const auto& pool : planning.system.allowance_pool_array) {
    const std::array<std::pair<std::string_view, bool>, 7> fields {{
        {"capacity", pool.capacity.has_value()},
        {"expcap", pool.expcap.has_value()},
        {"expmod", pool.expmod.has_value()},
        {"capmax", pool.capmax.has_value()},
        {"annual_capcost", pool.annual_capcost.has_value()},
        {"annual_derating", pool.annual_derating.has_value()},
        {"integer_expmod", pool.integer_expmod.has_value()},
    }};
    for (const auto& [field, is_set] : fields) {
      if (is_set) {
        result.errors.push_back(std::format(
            "AllowancePool '{}': '{}' is not supported (an allowance pool "
            "has no capacity or expansion model; bound the bank with "
            "'emin' / 'emax')",
            pool.name,
            field));
      }
    }
  }
}

/// `EmissionZone.cap_window` and
/// `model_options.emission_slack_zone`.
void check_emission_zones(ValidationResult& result, const Planning& planning)
{
  const auto& zones = planning.system.emission_zone_array;
  for (const auto& z : zones) {
    if (!z.cap_window.has_value()) {
      continue;
    }
    if (const auto spec = parse_cap_window(*z.cap_window); !spec) {
      result.errors.push_back(
          std::format("EmissionZone '{}': {}", z.name, spec.error()));
    }
    if (z.allowance_pool.has_value()) {
      result.errors.push_back(std::format(
          "EmissionZone '{}': cap_window and allowance_pool are exclusive "
          "(the pool's bank already carries the multi-stage budget)",
          z.name));
    }
    if (!z.cap.has_value()) {
      result.warnings.push_back(std::format(
          "EmissionZone '{}': cap_window without cap only tracks the "
          "cumulative emissions (no budget row)",
          z.name));
    }
  }
  const auto check_ref = [&](const ModelOptions& mo, std::string_view where)
  {
    const auto& ref = mo.emission_slack_zone;
    if (!ref.has_value() || *ref == "none") {
      return;
    }
    if (std::ranges::none_of(
            zones, [&](const EmissionZone& z) { return z.name == *ref; }))
    {
      result.errors.push_back(
          std::format("{}.emission_slack_zone: '{}' is not an EmissionZone "
                      "name (or \"none\")",
                      where,
                      *ref));
    }
  };
  const auto& opts = planning.options;
  check_ref(opts.model_options, "model_options");
  check_ref(opts.cascade_options.model_options,
            "cascade_options.model_options");
  for (const auto& [i, level] :
       gtopt::compat::enumerate(opts.cascade_options.level_array))
  {
    if (level.model_options) {
      check_ref(
          *level.model_options,
          std::format("cascade_options.level_array[{}].model_options", i));
    }
  }
}

/// Cascade transitions: the enum-valued inherited-cut options
/// (`inherit_cuts_lb_failed`).
void check_cascade_transitions(ValidationResult& result,
                               const Planning& planning)
{
  for (const auto& [i, level] :
       gtopt::compat::enumerate(planning.options.cascade_options.level_array))
  {
    if (!level.transition || !level.transition->inherit_cuts_lb_failed) {
      continue;
    }
    const auto& value = *level.transition->inherit_cuts_lb_failed;
    if (!enum_from_name<InheritCutsLbFailedMode>(value)) {
      result.errors.push_back(std::format(
          "cascade_options.level_array[{}].transition.inherit_cuts_lb_failed "
          "'{}' must be 'warn', 'purge' or 'error'",
          i,
          value));
    }
  }
}

/// Reserve markets: the offer-book content (index_reserve_market_book),
/// its references into the system and the engine options.
void check_reserve_markets(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto& rmo = planning.options.reserve_market_options;

  const auto one_of = [&](const OptName& value,
                          std::string_view field,
                          std::initializer_list<std::string_view> names)
  {
    if (value && !std::ranges::contains(names, std::string_view {*value})) {
      std::string allowed;
      for (const auto n : names) {
        allowed += allowed.empty() ? std::string {n} : std::format(", {}", n);
      }
      result.errors.push_back(
          std::format("reserve_market_options.{} = '{}' must be one of: {}",
                      field,
                      *value,
                      allowed));
    }
  };
  one_of(rmo.clearing_rule,
         "clearing_rule",
         {kClearingRuleHardPriority, kClearingRuleCapPenalty});
  one_of(rmo.priority_rhs,
         "priority_rhs",
         {kPriorityRhsCommitted, kPriorityRhsConstant});
  one_of(rmo.bid_cost, "bid_cost", {kBidCostScaled, kBidCostPrice});
  one_of(rmo.offer_quantity_source,
         "offer_quantity_source",
         {"availability", "offer"});
  one_of(rmo.raw_bands, "raw_bands", {"first", "error"});
  one_of(rmo.raw_zero_price, "raw_zero_price", {"keep", "drop"});
  one_of(rmo.raw_invalid_rows, "raw_invalid_rows", {"error", "discard"});
  const auto non_negative = [&](const OptReal& v, std::string_view field)
  {
    if (v && (!std::isfinite(*v) || *v < 0.0)) {
      result.errors.push_back(std::format(
          "reserve_market_options.{} = {} must be finite and >= 0", field, *v));
    }
  };
  non_negative(rmo.epsilon, "epsilon");
  non_negative(rmo.settlement_nonbidder_cost, "settlement_nonbidder_cost");
  non_negative(rmo.cap_margin, "cap_margin");
  for (const auto& d : rmo.delta_array) {
    if (!std::isfinite(d.delta) || d.delta < 0.0) {
      result.errors.push_back(std::format(
          "reserve_market_options.delta_array ({}, {}): delta {} must be "
          "finite and >= 0",
          d.service,
          d.block,
          confidential_value(d.delta)));
    }
  }
  if (sys.reserve_market_array.empty()) {
    return;
  }
  if (rmo.cap_penalty() && rmo.priority_rhs) {
    result.warnings.emplace_back(
        "reserve_market_options.priority_rhs does not apply under "
        "clearing_rule 'cap_penalty' (no priority cut); ignored");
  }
  if (rmo.cap_penalty() && rmo.bid_cost) {
    result.warnings.emplace_back(
        "reserve_market_options.bid_cost does not apply under clearing_rule "
        "'cap_penalty' (bidders cost their offer price); ignored");
  }
  if (rmo.run_settlement() && !sys.reserve_market_array.empty()
      && planning.options.method.value_or(MethodType::monolithic)
          != MethodType::monolithic)
  {
    result.warnings.emplace_back(
        "reserve_market_options.settlement runs with the monolithic method "
        "only; skipped (the SDDP / cascade passes report stage-1 awards)");
  }

  const auto generator_exists = [&](const SingleId& id)
  {
    return std::ranges::any_of(sys.generator_array,
                               [&](const auto& g)
                               {
                                 const auto* u = std::get_if<Uid>(&id);
                                 return u != nullptr
                                     ? g.uid == *u
                                     : g.name == std::get<Name>(id);
                               })
        || synthetic_battery_gen_exists(id, sys.battery_array);
  };
  const auto find_zone = [&](const SingleId& id) -> const ReserveZone*
  {
    for (const auto& z : sys.reserve_zone_array) {
      const auto* u = std::get_if<Uid>(&id);
      if (u != nullptr ? z.uid == *u : z.name == std::get<Name>(id)) {
        return &z;
      }
    }
    return nullptr;
  };

  // Auction days of the horizon (day = floor(clock hour / 24)) of the
  // blocks of every stage, as ReserveMarketLP partitions them.
  const auto horizon_days = [&](double start_hour)
  {
    const auto& blocks = planning.simulation.block_array;
    std::vector<double> t0(blocks.size() + 1, 0.0);
    for (std::size_t b = 0; b < blocks.size(); ++b) {
      t0[b + 1] = t0[b] + blocks[b].duration;
    }
    std::set<int> days;
    for (const auto& stage : planning.simulation.stage_array) {
      const auto first =
          std::min<std::size_t>(stage.first_block, blocks.size());
      const auto last = stage.count_block == std::dynamic_extent
          ? blocks.size()
          : std::min<std::size_t>(first + stage.count_block, blocks.size());
      for (auto b = first; b < last; ++b) {
        days.insert(reserve_market_day(start_hour + t0[b]));
      }
    }
    return days;
  };
  const bool time_scope = rmo.use_offer_time_scope();
  for (const auto& market : sys.reserve_market_array) {
    const auto res =
        index_reserve_market_book(market, time_scope, rmo.use_offer_quantity());
    result.errors.insert(
        result.errors.end(), res.errors.begin(), res.errors.end());
    if (!res.book.scope_days.empty()
        && !planning.simulation.block_array.empty())
    {
      const auto errs = check_reserve_market_scope(
          res.book, horizon_days(market.start_hour.value_or(0.0)));
      result.errors.insert(result.errors.end(), errs.begin(), errs.end());
    }
    result.warnings.insert(
        result.warnings.end(), res.warnings.begin(), res.warnings.end());
    for (const auto& svc : res.book.services) {
      const auto* zone = find_zone(svc.reserve_zone);
      if (zone == nullptr) {
        result.errors.push_back(
            std::format("ReserveMarket '{}': service '{}' references a "
                        "non-existent ReserveZone ({})",
                        market.name,
                        svc.name,
                        format_single_id(svc.reserve_zone)));
        continue;
      }
      if (svc.up ? !zone->urreq_planes.empty() : !zone->drreq_planes.empty()) {
        result.errors.push_back(std::format(
            "ReserveMarket '{}': service '{}' needs a fixed requirement; "
            "ReserveZone '{}' uses a plane-based (dynamic) requirement",
            market.name,
            svc.name,
            zone->name));
      }
    }
    for (const auto& cfg : res.book.configs) {
      if (!generator_exists(cfg.generator)) {
        result.errors.push_back(
            std::format("ReserveMarket '{}': configuration '{}' references a "
                        "non-existent Generator ({})",
                        market.name,
                        cfg.name,
                        format_single_id(cfg.generator)));
      }
      if (cfg.reserve_provision
          && !std::ranges::any_of(sys.reserve_provision_array,
                                  [&](const auto& rp)
                                  {
                                    const auto& id = *cfg.reserve_provision;
                                    const auto* u = std::get_if<Uid>(&id);
                                    return u != nullptr
                                        ? rp.uid == *u
                                        : rp.name == std::get<Name>(id);
                                  }))
      {
        result.errors.push_back(
            std::format("ReserveMarket '{}': configuration '{}' references a "
                        "non-existent ReserveProvision ({})",
                        market.name,
                        cfg.name,
                        format_single_id(*cfg.reserve_provision)));
      }
    }
  }
}

/// `lp_matrix_options.water_dual_clamp` / `kvl_row_clamp`: the
/// symmetric clamp `k` of a post-equilibration row factor
/// `c = clamp(x, 1/k, k)`.  `k < 1` violates `std::clamp`'s `lo <= hi`
/// precondition and `k = 0` scales the row by inf.
void check_lp_matrix_options(ValidationResult& result, const Planning& planning)
{
  const auto& lm = planning.options.lp_matrix_options;
  const auto check = [&](std::string_view field, const OptReal& v)
  {
    if (v && !is_finite_at_least(*v, 1.0)) {
      result.errors.push_back(
          std::format("lp_matrix_options.{} ({}) must be finite and >= 1 (the "
                      "row factor is clamped to [1/k, k])",
                      field,
                      *v));
    }
  };
  check("water_dual_clamp", lm.water_dual_clamp);
  check("kvl_row_clamp", lm.kvl_row_clamp);
}

/// Bus voltage band `vmin_pu` / `vmax_pu` (LinDistFlow squares them into
/// the bounds of w = |V|^2, which inverts a negative limit).
void check_bus_voltage_band(ValidationResult& result, const System& sys)
{
  for (const auto& bus : sys.bus_array) {
    const auto& lo = bus.vmin_pu;
    const auto& hi = bus.vmax_pu;
    if (lo && !is_finite_at_least(*lo, 0.0)) {
      result.errors.push_back(
          std::format("Bus '{}' (uid {}): vmin_pu ({}) must be finite and >= 0",
                      bus.name,
                      bus.uid,
                      *lo));
    }
    if (hi && !is_finite_positive(*hi)) {
      result.errors.push_back(
          std::format("Bus '{}' (uid {}): vmax_pu ({}) must be finite and > 0",
                      bus.name,
                      bus.uid,
                      *hi));
    }
    if (lo && hi && *lo > *hi) {
      result.errors.push_back(
          std::format("Bus '{}' (uid {}): vmin_pu ({}) > vmax_pu ({})",
                      bus.name,
                      bus.uid,
                      *lo,
                      *hi));
    }
  }
}

/// A HydrogenDemand without a node is a free-standing offtake: a positive
/// `price` rewards every MWh, so it needs a finite bound (`lmax` or
/// `max_energy`), else the LP is unbounded.
void check_hydrogen_demand_bounds(ValidationResult& result, const System& sys)
{
  for (const auto& hd : sys.hydrogen_demand_array) {
    if (hd.hydrogen_node || !hd.price || !field_has_positive(*hd.price)
        || hd.max_energy)
    {
      continue;
    }
    const auto lmax = try_scalar_value(hd.lmax);
    const bool bounded = hd.lmax.has_value()
        && (!lmax || (std::isfinite(*lmax) && *lmax < DblMax));
    if (!bounded) {
      result.errors.push_back(std::format(
          "HydrogenDemand '{}' (uid {}): price > 0 without a hydrogen_node "
          "needs a finite lmax (or max_energy): the LP would be unbounded",
          hd.name,
          hd.uid));
    }
  }
}

/// Every inline value (scalar or nested array) of a real schedule; a
/// file-backed schedule (resolved at load time) yields nothing.
template<typename OptField, typename Fn>
void for_each_inline_value(const OptField& field, const Fn& fn)
{
  if (!field.has_value()) {
    return;
  }
  const auto scan = [&fn](this const auto& self, const auto& val) -> void
  {
    using T = std::remove_cvref_t<decltype(val)>;
    if constexpr (std::is_arithmetic_v<T>) {
      fn(static_cast<double>(val));
    } else if constexpr (std::is_same_v<T, FileSched>) {
      // Unknown until load time.
    } else {
      for (const auto& sub : val) {
        self(sub);
      }
    }
  };
  std::visit(scan, *field);
}

/// First inline value of @p field that fails @p ok, if any.
template<typename OptField, typename Pred>
[[nodiscard]] std::optional<double> first_bad_value(const OptField& field,
                                                    Pred ok)
{
  std::optional<double> bad;
  for_each_inline_value(field,
                        [&](double v)
                        {
                          if (!bad && !ok(v)) {
                            bad = v;
                          }
                        });
  return bad;
}

/// Lifetime of an expansion element (CarrierProcess, Demand) against
/// the phase layout: a build whose retirement falls in another phase
/// cannot be retired (the LP of a phase holds only its own builds).
/// Mirrors the age test of CapacityObjectBase::add_to_lp
/// (build_lifetime.hpp) over the global stage calendar; a stage whose
/// expcap / expmod comes from a file is skipped (the LP build reports
/// it).
template<typename Element>
void check_lifetime_phases(ValidationResult& result,
                           const Planning& planning,
                           const Element& proc,
                           std::string_view class_label)
{
  const auto& sim = planning.simulation;
  const auto& stages = sim.stage_array;
  if (!proc.lifetime || sim.phase_array.size() < 2 || stages.size() < 2) {
    return;
  }
  const auto n = stages.size();
  // Phase of each stage, and the start [h] of each stage.
  std::vector<std::size_t> phase_of(n, 0);
  for (std::size_t p = 0; p < sim.phase_array.size(); ++p) {
    const auto& ph = sim.phase_array[p];
    const std::size_t last = ph.count_stage == std::dynamic_extent
        ? n
        : std::min(n, ph.first_stage + ph.count_stage);
    for (std::size_t i = ph.first_stage; i < last; ++i) {
      phase_of[i] = p;
    }
  }
  std::vector<double> start(n, 0.0);
  for (std::size_t i = 0; i < n; ++i) {
    const auto first =
        std::min<std::size_t>(stages[i].first_block, sim.block_array.size());
    start[i] =
        std::ranges::fold_left(sim.block_array | std::views::take(first)
                                   | std::views::transform(&Block::duration),
                               0.0,
                               std::plus<>());
  }
  const auto expcap = per_stage_values(proc.expcap, n, 0.0);
  const auto expmod = per_stage_values(proc.expmod, n, 0.0);
  if (!expcap || !expmod) {
    return;
  }
  const double life = *proc.lifetime;
  for (std::size_t b = 0; b < n; ++b) {
    if (!((*expcap)[b] * (*expmod)[b] > 0.0)) {
      continue;
    }
    for (std::size_t t = b + 1; t < n; ++t) {
      if (!lifetime_retires_at(
              start[t] - start[b], start[t - 1] - start[b], life))
      {
        continue;
      }
      if (phase_of[t] != phase_of[b]) {
        result.errors.push_back(std::format(
            "{} '{}' (uid {}): lifetime {} retires the build of "
            "stage uid {} (phase {}) in stage uid {} (phase {}); a build "
            "and its retirement must fall in the same phase",
            class_label,
            proc.name,
            proc.uid,
            life,
            stages[b].uid,
            phase_of[b] + 1,
            stages[t].uid,
            phase_of[t] + 1));
        return;  // one error per process
      }
      break;
    }
  }
}

/// `Demand.lifetime` (opt-in build retirement, build_lifetime.hpp): a
/// positive number of years, not combined with `annual_derating` (the
/// retirement removes the whole build, not the derated one), and every
/// retirement in the phase of its build.
void check_demand_lifetime(ValidationResult& result, const Planning& planning)
{
  for (const auto& dem : planning.system.demand_array) {
    if (!dem.lifetime) {
      continue;
    }
    if (const double life = *dem.lifetime; std::isnan(life) || life <= 0.0) {
      result.errors.push_back(
          std::format("Demand '{}' (uid {}): lifetime {} must be > 0 (unset "
                      "or +inf = never retires)",
                      dem.name,
                      dem.uid,
                      life));
      continue;
    }
    if (dem.annual_derating) {
      result.errors.push_back(std::format(
          "Demand '{}' (uid {}): lifetime and annual_derating together are "
          "not supported: the retirement removes the whole build, not the "
          "derated one, so the LP would be wrong",
          dem.name,
          dem.uid));
    }
    check_lifetime_phases(result, planning, dem, "Demand");
  }
}

/// Largest inline value of a per-stage schedule (nullopt when unset or
/// file-backed).
[[nodiscard]] std::optional<Real> datacenter_sched_max(
    const OptTRealFieldSched& field)
{
  const auto vals = per_stage_values(field, 1, 0.0);
  if (!field || !vals) {
    return std::nullopt;
  }
  if (const auto* v = std::get_if<std::vector<Real>>(&*field)) {
    if (v->empty()) {
      return std::nullopt;
    }
    return std::ranges::max(*v);
  }
  return vals->front();
}

/// DataCenter sites (datacenter.hpp): references, ranges, the
/// boundedness guard (a positive token value with no token cap and no
/// capmax builds without limit) and the cheap flexibility realism
/// warnings.
void check_datacenters(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto& mopts = planning.options.model_options;
  if (const auto& prio = mopts.datacenter_priority;
      prio && !enum_from_name<DataCenterPriority>(*prio))
  {
    result.errors.push_back(std::format(
        "model_options.datacenter_priority '{}' is unknown (expected "
        "\"below_public\" or \"economic\")",
        *prio));
  }
  if (sys.datacenter_array.empty()) {
    return;
  }
  const bool economic =
      mopts.datacenter_priority.value_or("below_public") == "economic";
  const double fail_cost = mopts.demand_fail_cost.value_or(
      PlanningOptionsLP::default_demand_fail_cost);

  const auto bus_exists = [&](const SingleId& sid)
  {
    return std::ranges::any_of(sys.bus_array,
                               [&](const Bus& b)
                               {
                                 if (const auto* u = std::get_if<Uid>(&sid)) {
                                   return b.uid == *u;
                                 }
                                 return b.name == std::get<Name>(sid);
                               });
  };
  const auto find_dc = [&](const SingleId& sid) -> const DataCenter*
  {
    const auto it =
        std::ranges::find_if(sys.datacenter_array,
                             [&](const DataCenter& d)
                             {
                               if (const auto* u = std::get_if<Uid>(&sid)) {
                                 return d.uid == *u;
                               }
                               return d.name == std::get<Name>(sid);
                             });
    return it == sys.datacenter_array.end() ? nullptr : &*it;
  };
  const auto expandable = [](const auto& obj)
  {
    return obj.expcap.has_value() && obj.expmod.has_value()
        && field_has_positive(*obj.expcap) && field_has_positive(*obj.expmod);
  };

  for (const auto& dc : sys.datacenter_array) {
    const auto owner = std::format("DataCenter '{}' (uid {})", dc.name, dc.uid);
    if (!bus_exists(dc.bus)) {
      result.errors.push_back(std::format(
          "{}: bus {} does not exist", owner, format_single_id(dc.bus)));
    }
    if (dc.cohort_array.empty()) {
      result.errors.push_back(std::format(
          "{}: cohort_array is empty (a data center needs at least one GPU "
          "cohort)",
          owner));
    }
    if (dc.token_tranches.empty()) {
      result.warnings.push_back(std::format(
          "{}: no token_tranches: the cohorts earn nothing and are never "
          "built or served",
          owner));
    }
    if (dc.token_tranches.size() > datacenter_max_tranches) {
      result.errors.push_back(std::format("{}: {} token_tranches (at most {})",
                                          owner,
                                          dc.token_tranches.size(),
                                          datacenter_max_tranches));
    }
    if (dc.shift_array.size() > datacenter_max_shifts) {
      result.errors.push_back(std::format("{}: {} shifts (at most {})",
                                          owner,
                                          dc.shift_array.size(),
                                          datacenter_max_shifts));
    }

    // ── Ranges ─────────────────────────────────────────────────────
    const auto in_unit = [](OptReal v, bool open_low)
    {
      return !v
          || (std::isfinite(*v) && (open_low ? *v > 0.0 : *v >= 0.0)
              && *v <= 1.0);
    };
    if (!in_unit(dc.firm_share, false)) {
      result.errors.push_back(std::format(
          "{}: firm_share {} must be in [0, 1]", owner, *dc.firm_share));
    }
    if (!in_unit(dc.utilization, true)) {
      result.errors.push_back(std::format(
          "{}: utilization {} must be in (0, 1]", owner, *dc.utilization));
    }
    if (!in_unit(dc.curtail_budget, false)) {
      result.errors.push_back(
          std::format("{}: curtail_budget {} must be in [0, 1]",
                      owner,
                      *dc.curtail_budget));
    }
    if (dc.flex_window && *dc.flex_window != "day"
        && *dc.flex_window != "stage")
    {
      result.errors.push_back(
          std::format(R"({}: flex_window '{}' must be "day" or "stage")",
                      owner,
                      *dc.flex_window));
    }
    if (dc.lifetime && (std::isnan(*dc.lifetime) || *dc.lifetime <= 0.0)) {
      result.errors.push_back(
          std::format("{}: lifetime {} must be > 0 (unset = never retires)",
                      owner,
                      *dc.lifetime));
    }

    // ── Flexibility realism (cheap, default-on warnings) ───────────
    if (dc.firm_share && *dc.firm_share < 0.5) {
      result.warnings.push_back(std::format(
          "{}: flexible share {:.0f} % (1 - firm_share) is implausible: "
          "field-demonstrated AI data-center flexibility is ~25 % for a "
          "few hours",
          owner,
          100.0 * (1.0 - *dc.firm_share)));
    }
    if (dc.curtail_budget && *dc.curtail_budget > 0.05) {
      result.warnings.push_back(std::format(
          "{}: curtail_budget {:.1f} % of the window energy is implausible "
          "(studies use 0.25 - 1 %, 5 % at most)",
          owner,
          100.0 * *dc.curtail_budget));
    }

    // ── Cohorts ────────────────────────────────────────────────────
    double eta_max = 0.0;
    bool cohorts_bounded = true;
    std::unordered_set<std::string_view> cohort_names;
    for (const auto& c : dc.cohort_array) {
      const auto cowner = std::format("{} cohort '{}'", owner, c.name);
      if (!cohort_names.insert(c.name).second) {
        result.errors.push_back(
            std::format("{}: duplicate cohort name", cowner));
      }
      if (!c.tokens_per_mwh || !std::isfinite(*c.tokens_per_mwh)
          || *c.tokens_per_mwh <= 0.0)
      {
        result.errors.push_back(std::format(
            "{}: tokens_per_mwh must be set and > 0 [Gtok/MWh]", cowner));
      } else {
        eta_max = std::max(eta_max, *c.tokens_per_mwh);
      }
      const bool exp = expandable(c);
      if (!c.capacity && !exp) {
        result.errors.push_back(
            std::format("{}: needs a capacity or an expansion (expcap and "
                        "expmod)",
                        cowner));
      }
      if (exp && !c.capmax) {
        cohorts_bounded = false;
      }
      if (c.lifetime && (std::isnan(*c.lifetime) || *c.lifetime <= 0.0)) {
        result.errors.push_back(
            std::format("{}: lifetime {} must be > 0 (unset = never retires)",
                        cowner,
                        *c.lifetime));
      }
      const auto dem_name = dc.cohort_demand_name(c);
      if (std::ranges::any_of(sys.demand_array,
                              [&](const Demand& d)
                              {
                                return d.name == dem_name
                                    && d.type.value_or("") != "datacenter";
                              }))
      {
        result.errors.push_back(
            std::format("{}: Demand '{}' already exists (the cohort's load "
                        "is synthesised under that name)",
                        cowner,
                        dem_name));
      }
    }

    // ── Boundedness: token cap or capmax ───────────────────────────
    bool uncapped_value = false;
    double top_price = 0.0;
    for (const auto& tr : dc.token_tranches) {
      const auto price = datacenter_sched_max(tr.price);
      top_price = std::max(top_price, price.value_or(0.0));
      if (price.value_or(0.0) > 0.0 && !tr.quantity) {
        uncapped_value = true;
      }
    }
    const bool facility_bounded =
        dc.capmax.has_value() || (dc.capacity.has_value() && !expandable(dc));
    if (uncapped_value && !facility_bounded && !cohorts_bounded) {
      result.errors.push_back(std::format(
          "{}: unbounded data center: a token tranche with a positive price "
          "has no quantity and neither the facility nor every expandable "
          "cohort "
          "has a capmax, so the LP would build without limit; set quantity on "
          "every tranche (the token market cap) or a capmax",
          owner));
    }

    // ── Priority against public demand ─────────────────────────────
    if (economic && eta_max * top_price > fail_cost) {
      result.warnings.push_back(std::format(
          "{}: datacenter_priority = economic and the token value {:.0f} "
          "$/MWh exceeds demand_fail_cost {:.0f} $/MWh: public demand is "
          "curtailed before this data center in a scarcity hour",
          owner,
          eta_max * top_price,
          fail_cost));
    }

    // ── Spatial shifts ─────────────────────────────────────────────
    for (const auto& sh : dc.shift_array) {
      const auto* target = find_dc(sh.datacenter);
      if (target == nullptr) {
        result.errors.push_back(
            std::format("{}: shift target datacenter {} does not exist",
                        owner,
                        format_single_id(sh.datacenter)));
      } else if (target == &dc) {
        result.errors.push_back(
            std::format("{}: a shift cannot target its own site", owner));
      }
      if (const auto c = datacenter_sched_max(sh.cost); c && *c < 0.0) {
        result.errors.push_back(
            std::format("{}: shift cost {} must be >= 0 [$/Gtok]", owner, *c));
      }
    }
  }
}

/// The flows of a CarrierProcess and the commodity references of the
/// commodity demands / storages must name an existing node of their
/// carrier (Bus for electric, CommodityNode for commodity, ...).  The
/// numbers that become LP coefficients or bounds are checked too: flow
/// ratio, capacity_to_activity finite and > 0; capacity_factor in
/// [0, 1]; vcost and annual_fixed_cost finite; capmin <= capmax per
/// stage; the mode of each flow in [1, max_modes]; lifetime > 0, not
/// with annual_derating, and its retirements inside the phase of the
/// build.
void check_carrier_process(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto num_stages = planning.simulation.stage_array.size();
  const auto names_node = [](const auto& arr, const SingleId& sid)
  {
    return std::ranges::any_of(arr,
                               [&](const auto& n)
                               {
                                 return std::holds_alternative<Uid>(sid)
                                     ? n.uid == std::get<Uid>(sid)
                                     : n.name == std::get<Name>(sid);
                               });
  };
  const auto node_exists = [&](Carrier carrier, const SingleId& sid)
  {
    switch (carrier) {
      case Carrier::Electric:
        return names_node(sys.bus_array, sid);
      case Carrier::Water:
        return names_node(sys.junction_array, sid);
      case Carrier::Hydrogen:
        return names_node(sys.hydrogen_node_array, sid);
      case Carrier::Thermal:
        return names_node(sys.thermal_node_array, sid);
      case Carrier::Ammonia:
        return names_node(sys.ammonia_node_array, sid);
      case Carrier::Commodity:
        return names_node(sys.commodity_node_array, sid);
    }
    return false;
  };
  const auto sid_str = [](const SingleId& sid)
  {
    return std::holds_alternative<Uid>(sid)
        ? std::format("{}", std::get<Uid>(sid))
        : std::get<Name>(sid);
  };
  const auto set_and_positive = [](const auto& opt)
  { return opt.has_value() && field_has_positive(opt.value()); };
  const auto inline_all_zero = [](const auto& opt)
  {
    return opt.has_value() && !std::holds_alternative<FileSched>(opt.value())
        && !field_has_positive(opt.value());
  };
  for (const auto& proc : sys.carrier_process_array) {
    const auto check_flows = [&](const auto& flows, std::string_view side)
    {
      for (const auto& f : flows) {
        if (!node_exists(f.node_carrier, f.node)) {
          result.errors.push_back(std::format(
              "CarrierProcess '{}' (uid {}): {} node '{}' is not a {} node",
              proc.name,
              proc.uid,
              side,
              sid_str(f.node),
              enum_name(f.node_carrier)));
        }
        if (!f.mode_in_range()) {
          result.errors.push_back(std::format(
              "CarrierProcess '{}' (uid {}): {} mode {} on node '{}' out "
              "of range [1, {}]",
              proc.name,
              proc.uid,
              side,
              f.mode_or_default(),
              sid_str(f.node),
              CarrierProcess::max_modes));
        }
        if (!is_finite_positive(f.ratio)) {
          result.errors.push_back(std::format(
              "CarrierProcess '{}' (uid {}): {} ratio {} on node '{}' must "
              "be finite and > 0",
              proc.name,
              proc.uid,
              side,
              f.ratio,
              sid_str(f.node)));
        }
      }
    };
    check_flows(proc.inputs, "input");
    check_flows(proc.outputs, "output");

    // Modes with no flow: their activity only uses capacity.
    {
      std::array<bool, CarrierProcess::max_modes> used {};
      std::size_t modes = 1;
      for (const auto* flows : {&proc.inputs, &proc.outputs}) {
        for (const auto& f : *flows) {
          if (f.mode_in_range()) {
            used.at(mode_slot(f)) = true;
            modes = std::max(modes, mode_slot(f) + 1);
          }
        }
      }
      for (std::size_t m = 0; m < modes; ++m) {
        if (!used.at(m)) {
          result.warnings.push_back(std::format(
              "CarrierProcess '{}' (uid {}): mode {} has no flow; its "
              "activity column only uses capacity",
              proc.name,
              proc.uid,
              m + 1));
        }
      }
    }

    if (const auto& cta = proc.capacity_to_activity;
        cta && !is_finite_positive(*cta))
    {
      result.errors.push_back(std::format(
          "CarrierProcess '{}' (uid {}): capacity_to_activity {} must be "
          "finite and > 0",
          proc.name,
          proc.uid,
          *cta));
    }
    if (const auto bad =
            first_bad_value(proc.capacity_factor,
                            [](double v) { return v >= 0.0 && v <= 1.0; }))
    {
      result.errors.push_back(std::format(
          "CarrierProcess '{}' (uid {}): capacity_factor {} must be in "
          "[0, 1]",
          proc.name,
          proc.uid,
          *bad));
    } else if (inline_all_zero(proc.capacity_factor)) {
      result.warnings.push_back(std::format(
          "CarrierProcess '{}' (uid {}): capacity_factor is 0 in every "
          "block; the process can never run",
          proc.name,
          proc.uid));
    }
    const auto finite = [](double v) { return std::isfinite(v); };
    if (const auto bad = first_bad_value(proc.vcost, finite)) {
      result.errors.push_back(
          std::format("CarrierProcess '{}' (uid {}): vcost {} must be finite",
                      proc.name,
                      proc.uid,
                      *bad));
    }
    if (const auto bad = first_bad_value(proc.annual_fixed_cost, finite)) {
      result.errors.push_back(std::format(
          "CarrierProcess '{}' (uid {}): annual_fixed_cost {} must be finite",
          proc.name,
          proc.uid,
          *bad));
    }
    if (proc.capmin && proc.capmax) {
      const auto lo = per_stage_values(proc.capmin, num_stages, 0.0);
      const auto hi = per_stage_values(
          proc.capmax, num_stages, std::numeric_limits<double>::infinity());
      for (std::size_t i = 0; lo && hi && i < num_stages; ++i) {
        const double cmax = (*hi)[i];
        if ((*lo)[i] > cmax + (1e-9 * std::max(1.0, std::abs(cmax)))) {
          result.errors.push_back(std::format(
              "CarrierProcess '{}' (uid {}): capmin {} > capmax {} in stage "
              "uid {}",
              proc.name,
              proc.uid,
              (*lo)[i],
              cmax,
              planning.simulation.stage_array[i].uid));
          break;
        }
      }
    }
    if (proc.capmin && !proc.capacity
        && !(set_and_positive(proc.expcap) && set_and_positive(proc.expmod)))
    {
      result.warnings.push_back(std::format(
          "CarrierProcess '{}' (uid {}): capmin is ignored: capacity is unset "
          "(unbounded) and the process is not expandable",
          proc.name,
          proc.uid));
    }

    if (const double life = proc.lifetime.value_or(1.0);
        std::isnan(life) || life <= 0.0)
    {
      result.errors.push_back(std::format(
          "CarrierProcess '{}' (uid {}): lifetime {} must be > 0 (unset or "
          "+inf = never retires)",
          proc.name,
          proc.uid,
          life));
    } else if (proc.lifetime.has_value()) {
      if (proc.annual_derating) {
        result.errors.push_back(std::format(
            "CarrierProcess '{}' (uid {}): lifetime and annual_derating "
            "together are not supported: the retirement removes the whole "
            "build, not the derated one, so the LP would be wrong",
            proc.name,
            proc.uid));
      }
      check_lifetime_phases(result, planning, proc, "CarrierProcess");
    }
  }
  for (const auto& cd : sys.commodity_demand_array) {
    if (cd.commodity_node
        && !names_node(sys.commodity_node_array, *cd.commodity_node))
    {
      result.errors.push_back(std::format(
          "CommodityDemand '{}' (uid {}): commodity_node '{}' not found",
          cd.name,
          cd.uid,
          sid_str(*cd.commodity_node)));
    }
  }
  for (const auto& cs : sys.commodity_storage_array) {
    if (cs.commodity_node
        && !names_node(sys.commodity_node_array, *cs.commodity_node))
    {
      result.errors.push_back(std::format(
          "CommodityStorage '{}' (uid {}): commodity_node '{}' not found",
          cs.name,
          cs.uid,
          sid_str(*cs.commodity_node)));
    }
  }
}

/// Opt-in simulation size limits (`options.resource_limits`).
void check_simulation_limits_family(ValidationResult& result,
                                    const Planning& planning)
{
  // Opt-in simulation size limits (options.resource_limits; unset =
  // unlimited).
  if (auto err =
          check_simulation_limits(planning.options.resource_limits,
                                  planning.simulation.scenario_array.size(),
                                  planning.simulation.stage_array.size(),
                                  planning.simulation.block_array.size()))
  {
    result.errors.push_back(std::move(*err));
  }
}

/// Daily commitment grid, commitment grid / cycle / transition options.
void check_commitment_options(ValidationResult& result,
                              const Planning& planning)
{
  // Daily commitment grid (`commitment_breaks`): hours of the day in
  // [0, 24), strictly increasing, at least one.
  const auto check_breaks =
      [&](std::string_view where, std::span<const Real> breaks)
  {
    if (breaks.empty()) {
      result.errors.push_back(std::format(
          "{}: commitment_breaks needs at least one boundary", where));
      return;
    }
    for (size_t i = 0; i < breaks.size(); ++i) {
      const double b = breaks[i];
      if (!std::isfinite(b) || b < 0.0 || b >= 24.0) {
        result.errors.push_back(
            std::format("{}: commitment_breaks entry {} must be an hour of "
                        "the day in [0, 24)",
                        where,
                        b));
        return;
      }
      if (i > 0 && b <= breaks[i - 1]) {
        result.errors.push_back(
            std::format("{}: commitment_breaks must be strictly increasing "
                        "({} after {})",
                        where,
                        b,
                        breaks[i - 1]));
        return;
      }
    }
  };
  const auto& dflt_breaks = planning.options.model_options.commitment_breaks;
  if (dflt_breaks) {
    check_breaks("model_options", *dflt_breaks);
  }
  for (const auto& stg : planning.simulation.stage_array) {
    if (stg.start_hour
        && (!std::isfinite(*stg.start_hour) || *stg.start_hour < 0.0))
    {
      result.errors.push_back(
          std::format("Stage uid={}: start_hour {} must be >= 0 (clock "
                      "hours after midnight)",
                      stg.uid,
                      *stg.start_hour));
    }
    if (!stg.commitment_breaks.empty()) {
      check_breaks(std::format("Stage uid={}", stg.uid), stg.commitment_breaks);
    }
  }

  // Commitment grid / cycle options
  for (const auto& cm : planning.system.commitment_array) {
    if (!cm.commitment_breaks.empty()) {
      check_breaks(std::format("Commitment '{}'", cm.name),
                   cm.commitment_breaks);
      if (cm.commitment_period) {
        result.errors.push_back(std::format(
            "Commitment '{}': commitment_breaks (daily grid) and "
            "commitment_period (uniform grid) are mutually exclusive; "
            "drop one",
            cm.name));
      }
      if (cm.uses_legacy_point_grid()) {
        result.errors.push_back(std::format(
            "Commitment '{}': commitment_grid '{}' conflicts with "
            "commitment_breaks; use 'overlay' or drop commitment_grid",
            cm.name,
            cm.commitment_grid.value_or("")));
      }
    }
    const bool has_daily_grid = !cm.commitment_breaks.empty()
        || (!cm.commitment_period && !cm.uses_legacy_point_grid()
            && (dflt_breaks
                || std::ranges::any_of(
                    planning.simulation.stage_array,
                    [](const auto& st)
                    { return !st.commitment_breaks.empty(); })));
    if (cm.commitment_grid && *cm.commitment_grid != "block"
        && *cm.commitment_grid != "overlay" && *cm.commitment_grid != "cells")
    {
      result.errors.push_back(
          std::format("Commitment '{}': commitment_grid '{}' must be "
                      "'block', 'overlay' or 'cells'",
                      cm.name,
                      *cm.commitment_grid));
    } else if (cm.commitment_grid == "block" && cm.commitment_period) {
      result.errors.push_back(
          std::format("Commitment '{}': commitment_grid 'block' (one status "
                      "per block) conflicts with commitment_period; use "
                      "'overlay' or drop commitment_period",
                      cm.name));
    } else if ((cm.commitment_grid == "overlay"
                || cm.commitment_grid == "cells")
               && !cm.commitment_period && !has_daily_grid)
    {
      result.errors.push_back(
          std::format("Commitment '{}': commitment_grid '{}' needs "
                      "commitment_period (hours or \"auto\") or "
                      "commitment_breaks",
                      cm.name,
                      *cm.commitment_grid));
    }
    if (cm.ramp_allowance && *cm.ramp_allowance != "boundary"
        && *cm.ramp_allowance != "period")
    {
      result.errors.push_back(
          std::format("Commitment '{}': ramp_allowance '{}' must be "
                      "'boundary' or 'period'",
                      cm.name,
                      *cm.ramp_allowance));
    }
    if (cm.cycle && *cm.cycle != "none" && *cm.cycle != "stage") {
      result.errors.push_back(
          std::format("Commitment '{}': cycle '{}' must be 'none' or 'stage'",
                      cm.name,
                      *cm.cycle));
    }
    for (const auto& mode : cm.long_transition_schedule) {
      if (!mode.empty() && mode != "on" && mode != "off" && mode != "no_uc") {
        result.errors.push_back(std::format(
            "Commitment '{}': long_transition_schedule entry '{}' must be "
            "'on', 'off' or 'no_uc'",
            cm.name,
            mode));
      }
    }
    if (cm.long_transition && *cm.long_transition != "on"
        && *cm.long_transition != "off" && *cm.long_transition != "no_uc")
    {
      result.errors.push_back(
          std::format("Commitment '{}': long_transition '{}' must be 'on', "
                      "'off' or 'no_uc'",
                      cm.name,
                      *cm.long_transition));
    }
    if (cm.is_cyclic()
        && (cm.initial_status || cm.initial_hours || cm.initial_power
            || cm.ini_hours_up || cm.ini_hours_down))
    {
      result.warnings.push_back(
          std::format("Commitment '{}': cycle 'stage' ignores "
                      "initial_status / initial_hours / initial_power (the "
                      "first period wraps to the last)",
                      cm.name));
    }
  }
}

/// Long-transition cyclic units (declared handling, summary table).
void check_long_transitions(ValidationResult& result, const Planning& planning)
{
  // Long-transition cyclic units: min up / down time or start window
  // longer than the typical period cannot be honoured within the cycle.
  // Every such unit must be declared explicitly (`long_transition`: on /
  // off / no_uc); undeclared ones are reported together, declared ones
  // get a warning each plus a summary table.
  {
    const auto& sim = planning.simulation;
    const auto& dflt = planning.options.model_options.long_transition;
    // `active` at stage position @p pos (scalar / per-stage vector;
    // file schedules are not resolved here — treated as active)
    const auto active_at = [](const OptActive& act, std::size_t pos) -> bool
    {
      if (!act) {
        return true;
      }
      return std::visit(
          [&](const auto& v) -> bool
          {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, IntBool>) {
              return v != False;
            } else if constexpr (std::ranges::range<T>
                                 && !std::is_convertible_v<T, std::string>)
            {
              return pos >= v.size() || v[pos] != False;
            } else {
              return true;
            }
          },
          *act);
    };
    std::vector<std::string> undeclared;
    std::string table;
    for (const auto& cm : planning.system.commitment_array) {
      if (!cm.is_cyclic()) {
        continue;
      }
      std::string unit_dropped;
      std::string unit_modes;
      for (std::size_t pos = 0; pos < sim.stage_array.size(); ++pos) {
        const auto& stg = sim.stage_array[pos];
        if (!stg.chronological.value_or(false) || !active_at(cm.active, pos)) {
          continue;
        }
        double cycle = 0.0;
        const auto [first, last] =
            stage_block_range(stg, sim.block_array.size());
        for (std::size_t b = first; b < last; ++b) {
          cycle += sim.block_array[b].duration;
        }
        if (stg.period_hours) {
          cycle = *stg.period_hours;
        }
        const auto longs = cm.long_constraints(cycle);
        if (longs.empty()) {
          continue;
        }
        std::string what;
        for (const auto& [name, hours] : longs) {
          what +=
              std::format("{}{} = {} h", what.empty() ? "" : ", ", name, hours);
        }
        const auto mode = cm.long_transition_at(pos, dflt);
        if (mode.empty()) {
          undeclared.push_back(
              std::format("  - '{}' stage uid={}: {} > typical period {} h",
                          cm.name,
                          stg.uid,
                          what,
                          cycle));
          continue;
        }
        if (unit_dropped.empty()) {
          unit_dropped = what;
        }
        if (!unit_modes.contains(mode)) {
          unit_modes +=
              std::format("{}{}", unit_modes.empty() ? "" : "/", mode);
        }
      }
      if (!unit_modes.empty()) {
        std::string_view source = "per-stage schedule";
        if (cm.long_transition_schedule.empty()) {
          source = cm.long_transition ? "unit" : "model_options default";
        }
        result.warnings.push_back(std::format(
            "Commitment '{}': long_transition {} ({}) — constraints not "
            "emitted: {}",
            cm.name,
            unit_modes,
            source,
            unit_dropped));
        table += std::format("\n  {:<24} {:<10} {:<22} {}",
                             cm.name,
                             unit_modes,
                             source,
                             unit_dropped);
      }
    }
    if (!undeclared.empty()) {
      std::string msg =
          "Cyclic commitments with time constraints longer than the typical "
          "period must declare how to handle them (no silent dropping):";
      for (const auto& u : undeclared) {
        msg += "\n" + u;
      }
      msg +=
          "\nAdd to each listed commitment ONE of:\n"
          R"(  "long_transition": "on"     (committed all period, pmin..pmax))"
          "\n"
          R"(  "long_transition": "off"    (unavailable, output 0))"
          "\n"
          R"(  "long_transition": "no_uc"  (continuous 0..pmax, no commitment))"
          "\nor per stage: \"long_transition_schedule\": [\"on\", \"off\", "
          "...], or a planning default model_options.long_transition.";
      result.errors.push_back(std::move(msg));
    }
    if (!table.empty()) {
      result.warnings.push_back(
          std::format("Long-transition summary:\n  {:<24} {:<10} {:<22} {}{}",
                      "unit",
                      "mode",
                      "source",
                      "dropped constraints",
                      table));
    }
  }
}

/// LineCommitment options and the OTS method gate (issue #509).
void check_line_commitments(ValidationResult& result, const Planning& planning)
{
  // Gates for Optimal Transmission Switching (issue #509).  Count the
  // active LineCommitment rows once; both the method gate (rejects
  // SDDP / cascade) and the Kirchhoff-mode gate (rejects cycle_basis)
  // use it.
  int active_lc_count = 0;
  for (const auto& lc : planning.system.line_commitment_array) {
    // Treat unset / non-zero active as "active".  The OptActive
    // variant carries either a bool, a per-stage vector, or a name
    // — for the gate purpose we only need to detect rows explicitly
    // marked inactive at file scope.
    const bool is_inactive = lc.active.has_value()
        && std::holds_alternative<Int>(*lc.active)
        && std::get<Int>(*lc.active) == 0;
    if (!is_inactive) {
      ++active_lc_count;
    }
  }
  for (const auto& lc : planning.system.line_commitment_array) {
    if (lc.cycle && *lc.cycle != "none" && *lc.cycle != "stage") {
      result.errors.push_back(std::format(
          "LineCommitment '{}': cycle '{}' must be 'none' or 'stage'",
          lc.name,
          *lc.cycle));
    }
    if (lc.is_cyclic() && (lc.initial_status || lc.initial_hours)) {
      result.warnings.push_back(std::format(
          "LineCommitment '{}': cycle = 'stage' wraps the breaker state "
          "around each stage; initial_status / initial_hours are ignored",
          lc.name));
    }
  }

  // Method gate for OTS.  OTS introduces per-line binary u_l decisions
  // that make Benders cuts unsound on SDDP / cascade subproblems
  // (cost-to-go nonconvexity — see issue body §"Why monolithic only,
  // not SDDP" + Zou-Ahmed-Sun 2019).  Reject upfront so the
  // misconfiguration surfaces at JSON load time rather than failing
  // mid-SDDP with an opaque error.  A future SDDiP-style relaxation
  // (Lagrangian cuts) would lift this restriction.
  const auto method = planning.options.method.value_or(MethodType::monolithic);
  if (method != MethodType::monolithic && active_lc_count > 0) {
    const std::string_view method_name = (method == MethodType::sddp)
        ? std::string_view {"sddp"}
        : std::string_view {"cascade"};
    result.errors.push_back(std::format(
        "Optimal Transmission Switching (OTS) is incompatible with the "
        "'{}' planning method: {} active LineCommitment row(s) found, "
        "but Benders cuts on a mixed-integer subproblem are unsound "
        "(Zou-Ahmed-Sun 2019).  Switch to method='monolithic' or "
        "deactivate the LineCommitment rows (issue #509).",
        method_name,
        active_lc_count));
  }

  // Issue #509 v0.6 ``cycle_basis`` gate REMOVED in v1: the cycle-form
  // big-M disjunctive rewrite is now implemented in
  // ``source/kirchhoff_cycle_basis.cpp::add_kvl_rows`` (per-cycle
  // ``M_C = 2θ_max · |C| · row_scale + Σ |φ_e| · row_scale``).  Both
  // Kirchhoff modes (``node_angle`` and ``cycle_basis``) now support
  // ``LineCommitment``; transport mode (``use_kirchhoff = false``)
  // continues to work under capacity gating alone.
}

/// Deprecated options that are ignored.
void check_deprecated_options(ValidationResult& result,
                              const Planning& planning)
{
  if (planning.options.sddp_options.aperture_drop_fcuts.has_value()) {
    result.warnings.emplace_back(
        "sddp_options.aperture_drop_fcuts is deprecated and ignored (no "
        "solver code reads it; the backward pass never adds feasibility "
        "cuts) - remove it from the case");
  }
}

/// `sddp_options.elastic_energy_alpha` in [0, 1] and
/// `sddp_options.elastic_base_cost` > 0 (the elastic slack price blend
/// `(1 − α) · base + α · energy weight` must stay a positive price).
void check_elastic_price_options(ValidationResult& result,
                                 const Planning& planning)
{
  const auto& so = planning.options.sddp_options;
  if (const auto& a = so.elastic_energy_alpha;
      a && (!std::isfinite(*a) || *a < 0.0 || *a > 1.0))
  {
    result.errors.push_back(std::format(
        "sddp_options.elastic_energy_alpha: {} must be in [0, 1] (1 = pure "
        "energy price, 0 = uniform elastic_base_cost)",
        *a));
  }
  if (const auto& b = so.elastic_base_cost;
      b && (!std::isfinite(*b) || *b <= 0.0))
  {
    result.errors.push_back(std::format(
        "sddp_options.elastic_base_cost: {} must be > 0 (the uniform part "
        "of the elastic slack price)",
        *b));
  }
}

}  // namespace

const PlanningCheckRegistry& planning_check_registry()
{
  static const PlanningCheckRegistry registry = []
  {
    PlanningCheckRegistry reg;
    reg.add(PlanningCheckFamily {
        .name = "referential_integrity",
        .num_parts = [](const Planning&) { return kRefParts; },
        .run_part = [](ValidationResult& r, const Planning& p, std::size_t k)
        { check_referential_integrity(r, p.system, k); },
    });
    reg.add("ranges",
            [](ValidationResult& r, const Planning& p) { check_ranges(r, p); });
    reg.add("model_options",
            [](ValidationResult& r, const Planning& p)
            { check_model_options(r, p); });
    reg.add("element_mode_names",
            [](ValidationResult& r, const Planning& p)
            { check_element_mode_names(r, p.system); });
    reg.add("line_dlr",
            [](ValidationResult& r, const Planning& p)
            { check_line_dlr(r, p); });
    reg.add("phase_shifters",
            [](ValidationResult& r, const Planning& p)
            { check_phase_shifters(r, p); });
    reg.add("line_waypoints",
            [](ValidationResult& r, const Planning& p)
            { check_line_waypoints(r, p.system); });
    reg.add("gcost_scenario_shape",
            [](ValidationResult& r, const Planning& p)
            { check_gcost_scenario_shape(r, p); });
    reg.add("gas_elements",
            [](ValidationResult& r, const Planning& p)
            { check_gas_elements(r, p.system, p.options.gas_options); });
    reg.add("lp_matrix_options",
            [](ValidationResult& r, const Planning& p)
            { check_lp_matrix_options(r, p); });
    reg.add("bus_voltage_band",
            [](ValidationResult& r, const Planning& p)
            { check_bus_voltage_band(r, p.system); });
    reg.add("hydrogen_demand_bounds",
            [](ValidationResult& r, const Planning& p)
            { check_hydrogen_demand_bounds(r, p.system); });
    reg.add("carrier_process",
            [](ValidationResult& r, const Planning& p)
            { check_carrier_process(r, p); });
    reg.add("demand_lifetime",
            [](ValidationResult& r, const Planning& p)
            { check_demand_lifetime(r, p); });
    reg.add("datacenters",
            [](ValidationResult& r, const Planning& p)
            { check_datacenters(r, p); });
    reg.add("deprecated_options",
            [](ValidationResult& r, const Planning& p)
            { check_deprecated_options(r, p); });
    reg.add("elastic_price_options",
            [](ValidationResult& r, const Planning& p)
            { check_elastic_price_options(r, p); });
    reg.add("positivity",
            [](ValidationResult& r, const Planning& p)
            { check_positivity(r, p.system); });
    reg.add("flow_right_anchoring",
            [](ValidationResult& r, const Planning& p)
            { check_flow_right_anchoring(r, p.system); });
    reg.add("bound_rules",
            [](ValidationResult& r, const Planning& p)
            { check_bound_rules(r, p.system); });
    reg.add("heat_rate",
            [](ValidationResult& r, const Planning& p)
            { check_heat_rate(r, p.system); });
    reg.add("reserve_planes",
            [](ValidationResult& r, const Planning& p)
            { check_reserve_planes(r, p); });
    reg.add("prev_stage_link",
            [](ValidationResult& r, const Planning& p)
            { check_prev_stage_link(r, p); });
    reg.add("periodic_storage",
            [](ValidationResult& r, const Planning& p)
            { check_periodic_storage(r, p); });
    reg.add("storage_cycle_flags",
            [](ValidationResult& r, const Planning& p)
            { check_storage_cycle_flags(r, p); });
    reg.add("storage_cycle_close",
            [](ValidationResult& r, const Planning& p)
            { check_storage_cycle_close(r, p); });
    reg.add("offline_provisions",
            [](ValidationResult& r, const Planning& p)
            { check_offline_provisions(r, p); });
    reg.add("storage_activation",
            [](ValidationResult& r, const Planning& p)
            { check_storage_activation(r, p); });
    reg.add("battery_exclusive_modes",
            [](ValidationResult& r, const Planning& p)
            { check_battery_exclusive_modes(r, p); });
    reg.add("battery_flow_mode",
            [](ValidationResult& r, const Planning& p)
            { check_battery_flow_mode(r, p); });
    reg.add("demand_emin_mode",
            [](ValidationResult& r, const Planning& p)
            { check_demand_emin_mode(r, p); });
    reg.add("commitment_targets",
            [](ValidationResult& r, const Planning& p)
            { check_commitment_targets(r, p); });
    reg.add("commitment_upper_bounds",
            [](ValidationResult& r, const Planning& p)
            { check_commitment_upper_bounds(r, p); });
    reg.add("water_right_sources",
            [](ValidationResult& r, const Planning& p)
            { check_water_right_sources(r, p); });
    reg.add("coupler_activation",
            [](ValidationResult& r, const Planning& p)
            { check_coupler_activation(r, p); });
    reg.add("fail_segments",
            [](ValidationResult& r, const Planning& p)
            { check_fail_segments(r, p); });
    reg.add("piecewise_feasibility",
            [](ValidationResult& r, const Planning& p)
            { check_piecewise_feasibility(r, p); });
    reg.add("seepage_structure",
            [](ValidationResult& r, const Planning& p)
            { check_seepage_structure(r, p); });
    reg.add("seepage_mode_reservoirs",
            [](ValidationResult& r, const Planning& p)
            { check_seepage_mode_reservoirs(r, p); });
    reg.add("seepage_exact_mip",
            [](ValidationResult& r, const Planning& p)
            { check_seepage_exact_mip(r, p); });
    reg.add("elastic_voll",
            [](ValidationResult& r, const Planning& p)
            { check_elastic_voll(r, p); });
    reg.add("aperture_references",
            [](ValidationResult& r, const Planning& p)
            { check_aperture_references(r, p); });
    reg.add("phase_aperture_probabilities",
            [](ValidationResult& r, const Planning& p)
            { check_phase_aperture_probabilities(r, p); });
    reg.add("aperture_order_wetness",
            [](ValidationResult& r, const Planning& p)
            { check_aperture_order_wetness(r, p); });
    reg.add("completeness",
            [](ValidationResult& r, const Planning& p)
            { check_completeness(r, p); });
    reg.add(PlanningCheckFamily {
        .name = "scenario_probabilities",
        .run_exclusive = [](ValidationResult& r, Planning& p)
        { check_scenario_probabilities(r, p); },
    });
    reg.add(PlanningCheckFamily {
        .name = "model_sanity",
        .num_parts = [](const Planning&) { return kModelSanityParts; },
        .run_part = [](ValidationResult& r, const Planning& p, std::size_t k)
        { check_model_sanity_part(r, p, k); },
    });
    reg.add("uc_formulation",
            [](ValidationResult& r, const Planning& p)
            { check_uc_formulation(r, p); });
    reg.add("emission_captures",
            [](ValidationResult& r, const Planning& p)
            { check_emission_captures(r, p); });
    reg.add("emission_zones",
            [](ValidationResult& r, const Planning& p)
            { check_emission_zones(r, p); });
    reg.add("allowance_pool_capacity",
            [](ValidationResult& r, const Planning& p)
            { check_allowance_pool_capacity(r, p); });
    reg.add("cascade_transitions",
            [](ValidationResult& r, const Planning& p)
            { check_cascade_transitions(r, p); });
    reg.add("reserve_markets",
            [](ValidationResult& r, const Planning& p)
            { check_reserve_markets(r, p); });
    reg.add("contingencies",
            [](ValidationResult& r, const Planning& p)
            { check_contingencies(r, p); });
    reg.add("simulation_limits",
            [](ValidationResult& r, const Planning& p)
            { check_simulation_limits_family(r, p); });
    reg.add("commitment_options",
            [](ValidationResult& r, const Planning& p)
            { check_commitment_options(r, p); });
    reg.add("long_transitions",
            [](ValidationResult& r, const Planning& p)
            { check_long_transitions(r, p); });
    reg.add("line_commitments",
            [](ValidationResult& r, const Planning& p)
            { check_line_commitments(r, p); });
    return reg;
  }();
  return registry;
}

std::size_t planning_work_size(const Planning& planning) noexcept
{
  const auto& sys = planning.system;
  const auto& sim = planning.simulation;
  return sys.bus_array.size() + sys.demand_array.size()
      + sys.generator_array.size() + sys.line_array.size()
      + sys.battery_array.size() + sys.converter_array.size()
      + sys.junction_array.size() + sys.waterway_array.size()
      + sys.reservoir_array.size() + sys.turbine_array.size()
      + sys.flow_array.size() + sys.flow_right_array.size()
      + sys.volume_right_array.size() + sys.commitment_array.size()
      + sys.generator_profile_array.size() + sys.demand_profile_array.size()
      + sys.reserve_provision_array.size() + sys.user_constraint_array.size()
      + sim.block_array.size()
      + (sim.scenario_array.size() * sim.stage_array.size());
}

namespace
{
/// Pre-pass of `validate_planning` (feat/spill-om-cost-v2 merged into
/// the check registry): fills every unset `energy_equivalent_factor` (it
/// mutates @p planning, so it runs before the parallel check families)
/// and validates / summarises the spill O&M cost.
[[nodiscard]] ValidationResult fill_energy_factor_and_spill_om(
    Planning& planning)
{
  ValidationResult result;

  // Fill every unset `energy_equivalent_factor` (hydro chain, heat rate,
  // output efficiency, else 1 with a warning).  Idempotent.
  {
    auto eef = fill_energy_equivalent_factors(planning.system);
    for (auto& w : eef.warnings) {
      result.warnings.push_back(std::move(w));
    }
  }

  // Spill O&M cost (spill_om_cost.hpp): negative values are errors; one
  // info line names the reservoirs whose cap (0.01 $/MWh x E) binds.
  {
    const double global_cost =
        planning.options.model_options.spill_om_cost.value_or(
            PlanningOptionsLP::default_spill_om_cost);
    auto som = summarize_spill_om(planning.system, global_cost);
    const auto join_names = [](const std::vector<std::string>& names)
    {
      if (names.empty()) {
        return std::string {"none"};
      }
      std::string out;
      for (const auto& n : names) {
        out += out.empty() ? n : ", " + n;
      }
      return out;
    };
    for (auto& e : som.errors) {
      result.errors.push_back(std::move(e));
    }
    if (!planning.system.reservoir_array.empty() && som.priced > 0) {
      SPDLOG_INFO(
          "  spill_om_cost: {} of {} reservoir(s) priced (global {:g} $/hm3); "
          "capped at 0.01 $/MWh: {}; no plant downstream (uncapped): {}",
          som.priced,
          planning.system.reservoir_array.size(),
          global_cost,
          join_names(som.capped),
          join_names(som.no_energy));
    }
  }
  return result;
}
}  // namespace

ValidationResult validate_planning(Planning& planning,
                                   int threads,
                                   CheckRunReport* report,
                                   std::size_t min_parallel_size)
{
  CheckRunReport local;
  auto& rep = report != nullptr ? *report : local;
  auto pre = fill_energy_factor_and_spill_om(planning);
  auto result = run_checks(planning_check_registry(),
                           planning,
                           CheckRunOptions {
                               .threads = threads,
                               .work_size = planning_work_size(planning),
                               .min_parallel_size = min_parallel_size,
                               .pool_label = "Validation pool",
                           },
                           &rep);
  result.append(std::move(pre), "energy_factor_spill_om");
  SPDLOG_INFO(
      "Validation pass: {} check families, {} thread(s), {:.1f} ms "
      "(slowest: {})",
      rep.timings.size(),
      rep.threads,
      rep.wall_ms,
      rep.slowest(5));
  for (const auto& t : rep.timings) {
    SPDLOG_TRACE("Validation family '{}': {:.3f} ms ({} part(s){})",
                 t.family,
                 t.ms,
                 t.parts,
                 t.skipped ? ", skipped" : "");
  }

  // Log all findings
  log_validation_result(result);

  if (result.ok()) {
    SPDLOG_INFO("Planning validation passed");
  } else {
    SPDLOG_ERROR("Planning validation failed with {} error(s)",
                 result.errors.size());
  }

  return result;
}

ValidationResult validate_planning_bytes(std::string_view json_bytes,
                                         int threads,
                                         std::size_t min_parallel_size)
{
  Planning planning;
  try {
    planning = parse_planning_json(json_bytes);
  } catch (const std::exception& e) {
    ValidationResult bad;
    bad.add_error(std::format("Invalid planning JSON: {}", e.what()),
                  DiagnosticMeta {.family = "parse"});
    return bad;
  }
  return validate_planning(planning, threads, nullptr, min_parallel_size);
}

ValidationResult validate_planning(Planning& planning)
{
  return validate_planning(
      planning, planning.options.sanity_options.effective_validation_threads());
}

}  // namespace gtopt
