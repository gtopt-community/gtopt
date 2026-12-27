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
#include <charconv>
#include <cmath>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/battery.hpp>
#include <gtopt/battery_flow_mode.hpp>
#include <gtopt/build_lifetime.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/carrier.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/confidential_mode.hpp>
#include <gtopt/constraint_expr.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/cycle_close.hpp>
#include <gtopt/datacenter.hpp>
#include <gtopt/datacenter_priority.hpp>
#include <gtopt/demand_emin_mode.hpp>
#include <gtopt/elastic_demand.hpp>
#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/flow.hpp>
#include <gtopt/gas_enums.hpp>
#include <gtopt/generator_enums.hpp>
#include <gtopt/geo_point.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/operation_runner.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/reserve_market_book.hpp>
#include <gtopt/reserve_negative_cost.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/reservoir_seepage_check.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/risk_measure.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/slack_mode.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/storage_integration.hpp>
#include <gtopt/storage_state_defaults.hpp>
#include <gtopt/time_windows.hpp>
#include <gtopt/transition_integrality.hpp>
#include <gtopt/units.hpp>
#include <gtopt/user_constraint_enums.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/validation/check_runner.hpp>
#include <gtopt/validation/input_table.hpp>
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
/// Probe which other carrier networks name @p sid (for the error that
/// names both networks).  @p skip is the network being checked.
[[nodiscard]] std::string other_networks(IdIndexCache& cache,
                                         const System& sys,
                                         std::string_view skip,
                                         const SingleId& sid)
{
  std::string found;
  const auto probe = [&](std::string_view kind, const auto& arr)
  {
    if (kind != skip && cache.index_for(arr).contains(sid)) {
      found += std::format("{}{}", found.empty() ? "" : ", ", kind);
    }
  };
  probe("GasNode", sys.gas_node_array);
  probe("LngTerminal", sys.lng_terminal_array);
  probe("HydrogenNode", sys.hydrogen_node_array);
  probe("ThermalNode", sys.thermal_node_array);
  probe("AmmoniaNode", sys.ammonia_node_array);
  probe("DieselNode", sys.diesel_node_array);
  probe("FuelOilNode", sys.fuel_oil_node_array);
  probe("CoalNode", sys.coal_node_array);
  probe("FirewoodNode", sys.firewood_node_array);
  probe("LpgNode", sys.lpg_node_array);
  probe("KeroseneNode", sys.kerosene_node_array);
  probe("Bus", sys.bus_array);
  probe("Junction", sys.junction_array);
  return found;
}

/// Reference check of one carrier network: @p sid must name an element
/// of @p nodes (a `<node_kind>`); naming a node of another carrier is an
/// error that names both networks (carriers never mix).
template<typename NodeArray>
void check_carrier_ref(ValidationResult& result,
                       IdIndexCache& cache,
                       const System& sys,
                       const NodeArray& nodes,
                       std::string_view node_kind,
                       std::string_view carrier_word,
                       std::string_view owner_kind,
                       std::string_view owner_name,
                       std::string_view field,
                       const SingleId& sid)
{
  if (cache.index_for(nodes).contains(sid)) {
    return;
  }
  const auto other = other_networks(cache, sys, node_kind, sid);
  if (other.empty()) {
    result.errors.push_back(
        std::format("{} '{}': {} references non-existent {} ({})",
                    owner_kind,
                    owner_name,
                    field,
                    node_kind,
                    format_single_id(sid)));
    return;
  }
  const auto article = [](std::string_view word)
  { return word.find_first_of("aeiouAEIOU") == 0 ? "an" : "a"; };
  result.errors.push_back(std::format(
      "{} '{}': {} ({}) names a {} of another carrier network; {} {} "
      "reference must name a {} (carriers never mix: the {} network is "
      "separate from {})",
      owner_kind,
      owner_name,
      field,
      format_single_id(sid),
      other,
      article(carrier_word),
      carrier_word,
      node_kind,
      carrier_word,
      other));
}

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
    if (ww.flow_ramp.has_value()) {
      if (auto err = flow_ramp_error(std::format("Waterway '{}'", ww.name),
                                     *ww.flow_ramp);
          !err.empty())
      {
        result.errors.push_back(std::move(err));
      }
    }
  }

  // Water travel time on the other water links: Turbine built-in
  // outlet, Reservoir spill, FlowRight return / bypass.
  for (const auto& tur : sys.turbine_array) {
    if (auto err = water_travel_error(tur); !err.empty()) {
      result.errors.push_back(std::move(err));
    }
    if (tur.flow_ramp.has_value()) {
      if (tur.flow.has_value()) {
        result.warnings.push_back(std::format(
            "Turbine '{}': flow_ramp is ignored, the turbine follows the "
            "fixed discharge of its Flow",
            tur.name));
      }
      if (auto err = flow_ramp_error(std::format("Turbine '{}'", tur.name),
                                     *tur.flow_ramp);
          !err.empty())
      {
        result.errors.push_back(std::move(err));
      }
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
        + (rp.battery.has_value() && !rp.generator.has_value() ? 1 : 0)
        + (rp.demand.has_value() ? 1 : 0);
    if (sources != 1) {
      result.errors.push_back(
          std::format("ReserveProvision '{}': needs exactly one of generator, "
                      "battery, capacitor or demand",
                      rp.name));
    }
    if (rp.demand) {
      check_ref(result,
                *rp.demand,
                sys.demand_array,
                "ReserveProvision",
                rp.name,
                "demand",
                "Demand");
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
    // Battery.charge_source -> Generator (optional FK): an unknown name
    // would leave the charge uncapped (BatteryLP skips the row).
    if (bat.charge_source.has_value()) {
      check_ref(result,
                bat.charge_source.value(),
                sys.generator_array,
                "Battery",
                bat.name,
                "charge_source",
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
          "ReservoirDischargeLimit '{}': applies_to '{}' must be 'turbine', "
          "'net_drawdown' or 'net_rise'",
          rdl.name,
          *rdl.applies_to));
    }
    if (rdl.period && !enum_from_name<DischargeLimitPeriod>(*rdl.period)) {
      result.errors.push_back(std::format(
          "ReservoirDischargeLimit '{}': period '{}' must be 'stage', 'day' "
          "or 'block'",
          rdl.name,
          *rdl.period));
    }
    if (scope == DischargeLimitScope::turbine && !rdl.waterway.has_value()
        && !rdl.turbine.has_value())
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

/// Ship arrivals of a carrier supply (shared ``CargoArrival`` option).
template<typename Supply>
void check_arrivals(ValidationResult& result,
                    std::string_view kind,
                    const Supply& sp,
                    const System& /*sys*/)
{
  for (std::size_t i = 0; i < sp.arrivals.size(); ++i) {
    const auto& c = sp.arrivals[i];
    const auto label = c.name.value_or(std::format("#{}", i + 1));
    if (!(c.cargo > 0.0)) {
      result.errors.push_back(
          std::format("{} '{}': arrival '{}' needs cargo > 0 (got {})",
                      kind,
                      sp.name,
                      label,
                      c.cargo));
    }
    if (!(c.unloading_rate.value_or(0.0) > 0.0)) {
      result.errors.push_back(std::format(
          "{} '{}': arrival '{}' needs unloading_rate > 0 (berth rate per "
          "hour)",
          kind,
          sp.name,
          label));
    }
    if (c.arrival < 0.0) {
      result.errors.push_back(
          std::format("{} '{}': arrival '{}' has a negative arrival hour ({})",
                      kind,
                      sp.name,
                      label,
                      c.arrival));
    }
    for (const auto& d : c.delay) {
      if (d.hours < 0.0) {
        result.errors.push_back(std::format(
            "{} '{}': arrival '{}' has a negative delay in scenario {}",
            kind,
            sp.name,
            label,
            d.scenario));
      }
    }
  }
}

/// Diesel-carrier references (an internal design note §2): every
/// `diesel_node*` reference must name a `DieselNode`.  Carriers never
/// mix, so a reference that names a node of another network (a gas node,
/// an LNG terminal, a coal node, a bus, ...) is an error that names both
/// networks.
void check_diesel_references(ValidationResult& result, const System& sys)
{
  IdIndexCache cache;
  const auto check = [&](std::string_view owner_kind,
                         std::string_view owner_name,
                         std::string_view field,
                         const SingleId& sid)
  {
    check_carrier_ref(result,
                      cache,
                      sys,
                      sys.diesel_node_array,
                      "DieselNode",
                      "diesel",
                      owner_kind,
                      owner_name,
                      field,
                      sid);
  };

  for (const auto& t : sys.diesel_tank_array) {
    if (t.diesel_node) {
      check("DieselTank", t.name, "diesel_node", *t.diesel_node);
    }
  }
  for (const auto& r : sys.diesel_route_array) {
    check("DieselRoute", r.name, "diesel_node_a", r.diesel_node_a);
    check("DieselRoute", r.name, "diesel_node_b", r.diesel_node_b);
  }
  for (const auto& sp : sys.diesel_supply_array) {
    check("DieselSupply", sp.name, "diesel_node", sp.diesel_node);
    check_arrivals(result, "DieselSupply", sp, sys);
  }
  for (const auto& d : sys.diesel_demand_array) {
    check("DieselDemand", d.name, "diesel_node", d.diesel_node);
  }
  for (const auto& l : sys.diesel_generator_link_array) {
    check("DieselGeneratorLink", l.name, "diesel_node", l.diesel_node);
    if (!cache.index_for(sys.generator_array).contains(l.generator)) {
      result.errors.push_back(std::format(
          "DieselGeneratorLink '{}': generator references non-existent "
          "Generator ({})",
          l.name,
          format_single_id(l.generator)));
    }
    if (l.fuel && !cache.index_for(sys.fuel_array).contains(*l.fuel)) {
      result.errors.push_back(
          std::format("DieselGeneratorLink '{}': fuel references "
                      "non-existent Fuel ({})",
                      l.name,
                      format_single_id(*l.fuel)));
    }
  }
}

/// Fuel-oil-carrier references (an internal design note §0, §2):
/// every `fuel_oil_node*` reference must name a `FuelOilNode`.  Carriers
/// never mix, so a reference that names a node of another network (a
/// diesel node, a gas node, an LNG terminal, a coal node, a bus, ...) is
/// an error that names both networks.
void check_fuel_oil_references(ValidationResult& result, const System& sys)
{
  IdIndexCache cache;
  const auto check = [&](std::string_view owner_kind,
                         std::string_view owner_name,
                         std::string_view field,
                         const SingleId& sid)
  {
    check_carrier_ref(result,
                      cache,
                      sys,
                      sys.fuel_oil_node_array,
                      "FuelOilNode",
                      "fuel oil",
                      owner_kind,
                      owner_name,
                      field,
                      sid);
  };

  for (const auto& t : sys.fuel_oil_tank_array) {
    if (t.fuel_oil_node) {
      check("FuelOilTank", t.name, "fuel_oil_node", *t.fuel_oil_node);
    }
  }
  for (const auto& r : sys.fuel_oil_route_array) {
    check("FuelOilRoute", r.name, "fuel_oil_node_a", r.fuel_oil_node_a);
    check("FuelOilRoute", r.name, "fuel_oil_node_b", r.fuel_oil_node_b);
  }
  for (const auto& sp : sys.fuel_oil_supply_array) {
    check("FuelOilSupply", sp.name, "fuel_oil_node", sp.fuel_oil_node);
    check_arrivals(result, "FuelOilSupply", sp, sys);
  }
  for (const auto& d : sys.fuel_oil_demand_array) {
    check("FuelOilDemand", d.name, "fuel_oil_node", d.fuel_oil_node);
  }
  for (const auto& l : sys.fuel_oil_generator_link_array) {
    check("FuelOilGeneratorLink", l.name, "fuel_oil_node", l.fuel_oil_node);
    if (!cache.index_for(sys.generator_array).contains(l.generator)) {
      result.errors.push_back(std::format(
          "FuelOilGeneratorLink '{}': generator references non-existent "
          "Generator ({})",
          l.name,
          format_single_id(l.generator)));
    }
    if (l.fuel && !cache.index_for(sys.fuel_array).contains(*l.fuel)) {
      result.errors.push_back(
          std::format("FuelOilGeneratorLink '{}': fuel references "
                      "non-existent Fuel ({})",
                      l.name,
                      format_single_id(*l.fuel)));
    }
  }
}

/// Thermal-use fuel references (an internal design note): every
/// `firewood_node` / `lpg_node` / `kerosene_node` / `thermal_node`
/// reference must name a node of that carrier; the `elastic` curve of a
/// carrier demand must give consistent steps.
void check_thermal_fuel_references(ValidationResult& result, const System& sys)
{
  IdIndexCache cache;
  const auto ref = [&](const auto& nodes,
                       std::string_view node_kind,
                       std::string_view word,
                       std::string_view owner_kind,
                       std::string_view owner_name,
                       std::string_view field,
                       const SingleId& sid)
  {
    check_carrier_ref(result,
                      cache,
                      sys,
                      nodes,
                      node_kind,
                      word,
                      owner_kind,
                      owner_name,
                      field,
                      sid);
  };
  const auto elastic = [&](std::string_view owner_kind, const auto& d)
  {
    if (!d.elastic) {
      return;
    }
    if (auto st = make_elastic_steps(*d.elastic); !st) {
      result.errors.push_back(
          std::format("{} '{}': {}", owner_kind, d.name, st.error()));
    }
  };
  for (const auto& sp : sys.firewood_supply_array) {
    ref(sys.firewood_node_array,
        "FirewoodNode",
        "firewood",
        "FirewoodSupply",
        sp.name,
        "firewood_node",
        sp.firewood_node);
  }
  for (const auto& d : sys.firewood_demand_array) {
    ref(sys.firewood_node_array,
        "FirewoodNode",
        "firewood",
        "FirewoodDemand",
        d.name,
        "firewood_node",
        d.firewood_node);
    elastic("FirewoodDemand", d);
  }
  for (const auto& l : sys.firewood_generator_link_array) {
    ref(sys.firewood_node_array,
        "FirewoodNode",
        "firewood",
        "FirewoodGeneratorLink",
        l.name,
        "firewood_node",
        l.firewood_node);
    if (!cache.index_for(sys.generator_array).contains(l.generator)) {
      result.errors.push_back(std::format(
          "FirewoodGeneratorLink '{}': generator references non-existent "
          "Generator ({})",
          l.name,
          format_single_id(l.generator)));
    }
    if (l.fuel && !cache.index_for(sys.fuel_array).contains(*l.fuel)) {
      result.errors.push_back(
          std::format("FirewoodGeneratorLink '{}': fuel references "
                      "non-existent Fuel ({})",
                      l.name,
                      format_single_id(*l.fuel)));
    }
  }
  for (const auto& sp : sys.lpg_supply_array) {
    ref(sys.lpg_node_array,
        "LpgNode",
        "LPG",
        "LpgSupply",
        sp.name,
        "lpg_node",
        sp.lpg_node);
  }
  for (const auto& d : sys.lpg_demand_array) {
    ref(sys.lpg_node_array,
        "LpgNode",
        "LPG",
        "LpgDemand",
        d.name,
        "lpg_node",
        d.lpg_node);
    elastic("LpgDemand", d);
  }
  for (const auto& sp : sys.kerosene_supply_array) {
    ref(sys.kerosene_node_array,
        "KeroseneNode",
        "kerosene",
        "KeroseneSupply",
        sp.name,
        "kerosene_node",
        sp.kerosene_node);
  }
  for (const auto& d : sys.kerosene_demand_array) {
    ref(sys.kerosene_node_array,
        "KeroseneNode",
        "kerosene",
        "KeroseneDemand",
        d.name,
        "kerosene_node",
        d.kerosene_node);
    elastic("KeroseneDemand", d);
  }
  for (const auto& d : sys.thermal_demand_array) {
    ref(sys.thermal_node_array,
        "ThermalNode",
        "thermal",
        "ThermalDemand",
        d.name,
        "thermal_node",
        d.thermal_node);
    elastic("ThermalDemand", d);
  }
  for (const auto& d : sys.diesel_demand_array) {
    elastic("DieselDemand", d);
  }
}

/// Coal-carrier references and blend rules (an internal design note
/// §7.3c): `coal_node*` references name a `CoalNode`, node grades name a
/// `CoalGrade`, and a burner blend is 1..8 graded nodes (or one ungraded
/// node) with heating values and consistent shares.
void check_coal_references(ValidationResult& result, const System& sys)
{
  IdIndexCache cache;
  const auto check = [&](std::string_view owner_kind,
                         std::string_view owner_name,
                         std::string_view field,
                         const SingleId& sid)
  {
    check_carrier_ref(result,
                      cache,
                      sys,
                      sys.coal_node_array,
                      "CoalNode",
                      "coal",
                      owner_kind,
                      owner_name,
                      field,
                      sid);
  };

  const auto grade_of = [&](const SingleId& node_ref) -> const CoalGrade*
  {
    const auto nit = std::ranges::find_if(
        sys.coal_node_array,
        [&](const CoalNode& n)
        {
          return SingleId {n.uid} == node_ref || SingleId {n.name} == node_ref;
        });
    if (nit == sys.coal_node_array.end() || !nit->grade) {
      return nullptr;
    }
    const auto git =
        std::ranges::find_if(sys.coal_grade_array,
                             [&](const CoalGrade& g)
                             {
                               return SingleId {g.uid} == *nit->grade
                                   || SingleId {g.name} == *nit->grade;
                             });
    return git == sys.coal_grade_array.end() ? nullptr : &*git;
  };

  for (const auto& n : sys.coal_node_array) {
    if (n.grade && !cache.index_for(sys.coal_grade_array).contains(*n.grade)) {
      result.errors.push_back(
          std::format("CoalNode '{}': grade references non-existent "
                      "CoalGrade ({})",
                      n.name,
                      format_single_id(*n.grade)));
    }
  }
  for (const auto& g : sys.coal_grade_array) {
    if (g.heating_value && !(*g.heating_value > 0.0)) {
      result.errors.push_back(std::format(
          "CoalGrade '{}': heating_value must be > 0 [GJ/t]", g.name));
    }
    if (g.sulfur && (*g.sulfur < 0.0 || *g.sulfur > 1.0)) {
      result.errors.push_back(std::format(
          "CoalGrade '{}': sulfur must be in [0, 1] (p.u. by mass)", g.name));
    }
  }
  for (const auto& t : sys.coal_stockpile_array) {
    if (t.coal_node) {
      check("CoalStockpile", t.name, "coal_node", *t.coal_node);
    }
  }
  for (const auto& r : sys.coal_route_array) {
    check("CoalRoute", r.name, "coal_node_a", r.coal_node_a);
    check("CoalRoute", r.name, "coal_node_b", r.coal_node_b);
    const auto* ga = grade_of(r.coal_node_a);
    const auto* gb = grade_of(r.coal_node_b);
    if (ga != gb) {
      result.errors.push_back(std::format(
          "CoalRoute '{}': coal_node_a and coal_node_b hold different "
          "grades ('{}' vs '{}'); grades never mix before the burner — "
          "route each grade between nodes of that grade",
          r.name,
          ga != nullptr ? ga->name : "none",
          gb != nullptr ? gb->name : "none"));
    }
  }
  for (const auto& sp : sys.coal_supply_array) {
    check("CoalSupply", sp.name, "coal_node", sp.coal_node);
    check_arrivals(result, "CoalSupply", sp, sys);
  }
  for (const auto& d : sys.coal_demand_array) {
    check("CoalDemand", d.name, "coal_node", d.coal_node);
  }
  for (const auto& l : sys.coal_generator_link_array) {
    if (!cache.index_for(sys.generator_array).contains(l.generator)) {
      result.errors.push_back(std::format(
          "CoalGeneratorLink '{}': generator references non-existent "
          "Generator ({})",
          l.name,
          format_single_id(l.generator)));
    }
    if (l.fuel && !cache.index_for(sys.fuel_array).contains(*l.fuel)) {
      result.errors.push_back(
          std::format("CoalGeneratorLink '{}': fuel references "
                      "non-existent Fuel ({})",
                      l.name,
                      format_single_id(*l.fuel)));
    }
    if (l.coal_node.has_value() == !l.blend.empty()) {
      result.errors.push_back(std::format(
          "CoalGeneratorLink '{}': set exactly one of coal_node (one node) "
          "or blend (one node per grade)",
          l.name));
      continue;
    }
    if (l.blend.size() > 8) {
      result.errors.push_back(std::format(
          "CoalGeneratorLink '{}': a blend has at most 8 grade nodes (got "
          "{})",
          l.name,
          l.blend.size()));
    }
    std::vector<SingleId> refs;
    if (l.coal_node) {
      refs.push_back(*l.coal_node);
    }
    double min_sum = 0.0;
    for (const auto& b : l.blend) {
      refs.push_back(b.coal_node);
      const double lo = b.min_share.value_or(0.0);
      const double hi = b.max_share.value_or(1.0);
      min_sum += lo;
      if (lo < 0.0 || hi > 1.0 || lo > hi) {
        result.errors.push_back(std::format(
            "CoalGeneratorLink '{}': blend shares of {} must satisfy 0 <= "
            "min_share <= max_share <= 1",
            l.name,
            format_single_id(b.coal_node)));
      }
    }
    if (min_sum > 1.0 + 1e-9) {
      result.errors.push_back(std::format(
          "CoalGeneratorLink '{}': blend min_share values add up to {} > 1",
          l.name,
          min_sum));
    }
    std::size_t graded = 0;
    for (const auto& r : refs) {
      check("CoalGeneratorLink", l.name, "coal_node", r);
      if (const auto* g = grade_of(r)) {
        ++graded;
        if (!g->heating_value) {
          result.errors.push_back(std::format(
              "CoalGeneratorLink '{}': grade '{}' of node {} has no "
              "heating_value; the burner heat balance needs it",
              l.name,
              g->name,
              format_single_id(r)));
        }
      }
    }
    if (graded != 0 && graded != refs.size()) {
      result.errors.push_back(std::format(
          "CoalGeneratorLink '{}': mixes graded and ungraded coal nodes; "
          "a blend is all graded (heat rate in GJ/MWh) or one ungraded "
          "node (heat rate in t/MWh)",
          l.name));
    } else if (graded == 0 && refs.size() > 1) {
      result.errors.push_back(std::format(
          "CoalGeneratorLink '{}': a blend of several nodes needs a grade "
          "(with heating_value) on every node",
          l.name));
    }
    if ((l.max_sulfur || l.min_heating_value) && graded == 0) {
      result.errors.push_back(std::format(
          "CoalGeneratorLink '{}': max_sulfur / min_heating_value need "
          "graded coal nodes",
          l.name));
    }
  }
}

/// Multi-fuel units (``Generator.fuel_schedule``): each switch point
/// names an existing stage (and block), a known carrier, and a carrier
/// the unit has a link for; a unit with several fuel links needs a
/// schedule.
void check_fuel_schedules(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto& sim = planning.simulation;
  const auto links_of = [&](const Generator& g)
  {
    std::vector<Carrier> out;
    const auto mine = [&](const SingleId& ref)
    { return ref == SingleId {g.uid} || ref == SingleId {g.name}; };
    for (const auto& l : sys.diesel_generator_link_array) {
      if (mine(l.generator)) {
        out.push_back(Carrier::Diesel);
      }
    }
    for (const auto& l : sys.fuel_oil_generator_link_array) {
      if (mine(l.generator)) {
        out.push_back(Carrier::FuelOil);
      }
    }
    for (const auto& l : sys.coal_generator_link_array) {
      if (mine(l.generator)) {
        out.push_back(Carrier::Coal);
      }
    }
    for (const auto& l : sys.firewood_generator_link_array) {
      if (mine(l.generator)) {
        out.push_back(Carrier::Firewood);
      }
    }
    return out;
  };
  for (const auto& g : sys.generator_array) {
    const auto links = links_of(g);
    if (g.fuel_schedule.empty()) {
      if (links.size() > 1) {
        result.errors.push_back(std::format(
            "Generator '{}': has {} fuel links (diesel / fuel oil / coal / "
            "firewood) but no "
            "fuel_schedule; declare the fuel in use per period",
            g.name,
            links.size()));
      }
      continue;
    }
    for (const auto& fp : g.fuel_schedule) {
      const auto carrier = enum_from_name<Carrier>(fp.fuel_carrier);
      if (!carrier) {
        result.errors.push_back(std::format(
            "Generator '{}': fuel_schedule carrier '{}' is not a carrier "
            "name",
            g.name,
            fp.fuel_carrier));
      } else if (!std::ranges::contains(links, *carrier)) {
        result.errors.push_back(std::format(
            "Generator '{}': fuel_schedule declares '{}' but the unit has "
            "no {} generator link",
            g.name,
            fp.fuel_carrier,
            fp.fuel_carrier));
      }
      const auto sit = std::ranges::find_if(
          sim.stage_array, [&](const Stage& st) { return st.uid == fp.stage; });
      if (sit == sim.stage_array.end()) {
        result.errors.push_back(std::format(
            "Generator '{}': fuel_schedule names non-existent stage {}",
            g.name,
            fp.stage));
        continue;
      }
      if (fp.block) {
        const Uid block = fp.block.value_or(unknown_uid);
        const auto nblocks = sim.block_array.size();
        const auto first = std::min<std::size_t>(sit->first_block, nblocks);
        const auto count = static_cast<std::size_t>(sit->count_block);
        const auto last = std::min(nblocks, first + std::min(count, nblocks));
        bool found = false;
        for (std::size_t i = first; i < last; ++i) {
          found = found || sim.block_array[i].uid == block;
        }
        if (!found) {
          result.errors.push_back(std::format(
              "Generator '{}': fuel_schedule block {} is not in stage {}",
              g.name,
              block,
              fp.stage));
        }
      }
    }
  }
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
  check(
      "DieselTank", sys.diesel_tank_array, storage_state_defaults::diesel_tank);
  check("FuelOilTank",
        sys.fuel_oil_tank_array,
        storage_state_defaults::fuel_oil_tank);
  check("CoalStockpile",
        sys.coal_stockpile_array,
        storage_state_defaults::coal_stockpile);
  check("CommodityStorage",
        sys.commodity_storage_array,
        storage_state_defaults::commodity_storage);
  check("AllowancePool",
        sys.allowance_pool_array,
        storage_state_defaults::allowance_pool);
}

/// `Reservoir.periodic_bounds`: the names must be valid (error); entries past
/// the last active stage are ignored (warning).
void check_periodic_bounds(ValidationResult& result,
                           const Reservoir& rsv,
                           std::size_t active_stages)
{
  if (!rsv.periodic_bounds) {
    return;
  }
  const auto check_name = [&](const Name& name)
  {
    if (!enum_from_name<PeriodicBounds>(name)) {
      result.errors.push_back(
          std::format("Reservoir '{}': periodic_bounds '{}' must be "
                      "'first_last', 'last' or 'none'",
                      rsv.name,
                      name));
    }
  };
  if (const auto* one = std::get_if<Name>(&*rsv.periodic_bounds)) {
    check_name(*one);
    return;
  }
  const auto& per_stage = std::get<std::vector<Name>>(*rsv.periodic_bounds);
  for (const auto& name : per_stage) {
    if (!name.empty()) {
      check_name(name);
    }
  }
  if (per_stage.size() > active_stages) {
    result.warnings.push_back(
        std::format("Reservoir '{}': periodic_bounds has {} entries for {} "
                    "active stage(s); the extra entries are ignored",
                    rsv.name,
                    per_stage.size(),
                    active_stages));
  }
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
  const auto cmode = planning.options.constraint_mode.value_or(
      DefaultRef<ConstraintMode> {"planning", "constraint-mode"});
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
      planning.options.constraint_mode.value_or(
          DefaultRef<ConstraintMode> {"planning", "constraint-mode"})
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
        std::ranges::any_of(
            sys.commitment_array,
            [&](const auto& c)
            {
              return gen_uid(c.generator) == gu
                  || std::ranges::any_of(
                         c.members,
                         [&](const CommitmentMember& m)
                         { return gen_uid(m.generator) == gu; });
            })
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

/// Reserve provision factor of a capped direction (#1155).  A
/// cap (`urmax` / `drmax`) without its provision factor now defaults the
/// factor to 1 (ReserveProvisionLP); an EXPLICIT factor of 0 with a
/// positive cap is honoured (the direction is not built, so it serves no
/// zone) but is almost never intended, so it is reported.  Only inline
/// values are inspected; a file-backed factor is resolved at load time.
void check_reserve_provision_factors(ValidationResult& result,
                                     const System& sys)
{
  const auto all_zero = [](const OptTBRealFieldSched& f)
  {
    if (!f.has_value() || std::holds_alternative<FileSched>(*f)) {
      return false;
    }
    const auto vals = inline_values(f);
    return !vals.empty()
        && std::ranges::all_of(vals, [](double x) { return x == 0.0; });
  };
  struct CappedDirection
  {
    const OptTBRealFieldSched* cap;
    std::string_view cap_name;
    const OptTBRealFieldSched* factor;
    std::string_view factor_name;
  };
  for (const auto& rp : sys.reserve_provision_array) {
    const std::array<CappedDirection, 2> dirs {{
        {
            .cap = &rp.urmax,
            .cap_name = "urmax",
            .factor = &rp.ur_provision_factor,
            .factor_name = "ur_provision_factor",
        },
        {
            .cap = &rp.drmax,
            .cap_name = "drmax",
            .factor = &rp.dr_provision_factor,
            .factor_name = "dr_provision_factor",
        },
    }};
    for (const auto& d : dirs) {
      if (nonzero_sched(*d.cap) && all_zero(*d.factor)) {
        result.add_warning(
            std::format(
                "ReserveProvision '{}': {} = 0 with {} set — the direction "
                "is not built and serves none of its reserve zones.  Drop "
                "{} (a cap alone defaults the factor to 1) or set {} = 0 "
                "to disable the direction",
                rp.name,
                d.factor_name,
                d.cap_name,
                d.factor_name,
                d.cap_name),
            DiagnosticMeta {
                .rule = "zero_provision_factor",
                .element_class = "ReserveProvision",
                .uid = std::format("{}", rp.uid),
                .name = rp.name,
                .field = std::string {d.factor_name},
                .value = "0",
            });
      }
    }
  }
}

/// Inter-block fields of @p cm the per-block (non-chronological)
/// commitment formulation ignores.  Zero costs are not listed: dropping
/// them changes nothing.
[[nodiscard]] std::vector<std::string_view> uc_inter_block_fields(
    const Commitment& cm)
{
  std::vector<std::string_view> out;
  const auto add = [&out](bool given, std::string_view name)
  {
    if (given) {
      out.push_back(name);
    }
  };
  add(cm.ramp_up.has_value(), "ramp_up");
  add(cm.ramp_down.has_value(), "ramp_down");
  add(cm.startup_ramp.has_value(), "startup_ramp");
  add(cm.shutdown_ramp.has_value(), "shutdown_ramp");
  add(nonzero_sched(cm.startup_cost), "startup_cost");
  add(nonzero_sched(cm.shutdown_cost), "shutdown_cost");
  add(nonzero_sched(cm.startup_wear_cost), "startup_wear_cost");
  add(cm.hot_start_cost.has_value() || cm.warm_start_cost.has_value()
          || cm.cold_start_cost.has_value(),
      "hot/warm/cold_start_cost");
  add(cm.min_up_time.has_value(), "min_up_time");
  add(cm.has_min_up_by_type(), "hot/warm/cold_min_up_time");
  add(cm.min_down_time.has_value(), "min_down_time");
  add(cm.max_starts.has_value() || cm.min_starts.has_value(),
      "max_starts/min_starts");
  add(cm.commitment_period.has_value(), "commitment_period");
  add(cm.initial_power.has_value(), "initial_power");
  return out;
}

/// Commitment inter-block data on non-chronological stages
/// (#1159).  A stage without `chronological: true` builds the
/// per-block commitment formulation, which ignores ramps, start-up /
/// shut-down data, min up / down times, start tiers / counts and
/// `commitment_period`.  A LineCommitment builds nothing at all there
/// (#1181).  `model_options.uc_nonchronological_data`: `warn` (default)
/// = ONE summary warning per element class per run (count + first
/// names), `error` = one error, `ignore` = silent.
void check_uc_nonchronological_data(ValidationResult& result,
                                    const Planning& planning)
{
  const Name mode =
      planning.options.model_options.uc_nonchronological_data.value_or(
          PlanningOptionsLP::default_uc_nonchronological_data);
  if (mode != "warn" && mode != "error" && mode != "ignore") {
    result.errors.push_back(
        std::format("model_options.uc_nonchronological_data '{}' must be "
                    "'warn', 'error' or 'ignore'",
                    mode));
    return;
  }
  const auto& sys = planning.system;
  if (mode == "ignore"
      || (sys.commitment_array.empty() && sys.line_commitment_array.empty()))
  {
    return;
  }

  std::vector<Uid> block_stages;
  for (const auto& st : planning.simulation.stage_array) {
    if (st.is_active() && !st.chronological.value_or(false)) {
      block_stages.push_back(st.uid);
    }
  }
  if (block_stages.empty()) {
    return;
  }

  const auto report = [&](std::string msg, std::string_view element_class)
  {
    DiagnosticMeta meta {
        .rule = "uc_nonchronological_data",
        .element_class = std::string {element_class},
    };
    if (mode == "error") {
      result.add_error(std::move(msg), std::move(meta));
    } else {
      result.add_warning(std::move(msg), std::move(meta));
    }
  };

  constexpr std::size_t max_listed = 5;
  std::size_t affected = 0;
  std::string listed;
  for (const auto& cm : sys.commitment_array) {
    const auto fields = uc_inter_block_fields(cm);
    if (fields.empty()) {
      continue;
    }
    if (++affected > max_listed) {
      continue;
    }
    std::string names;
    for (const auto f : fields) {
      if (!names.empty()) {
        names += ", ";
      }
      names += f;
    }
    if (!listed.empty()) {
      listed += "; ";
    }
    listed += std::format("'{}' ({})", cm.name, names);
  }
  if (affected > 0) {
    if (affected > max_listed) {
      listed += std::format("; ... and {} more", affected - max_listed);
    }
    report(std::format(
               "{} Commitment(s) carry inter-block data, but {} stage(s) are "
               "not chronological (first: stage uid={}): there the per-block "
               "formulation ignores ramps, start-up / shut-down costs and "
               "ramps, min up / down times, start tiers / counts, "
               "commitment_period and initial_power: {}.  A chronological "
               "stage that follows such a stage restarts from initial_status "
               "(commitment_cross_stage links chronological stages only).  "
               "Set Stage.chronological = true to enforce them, or "
               "model_options.uc_nonchronological_data = 'ignore' to silence "
               "('error' rejects the case)",
               affected,
               block_stages.size(),
               block_stages.front(),
               listed),
           "Commitment");
  }

  // LineCommitment (#1181): `LineCommitmentLP::add_to_lp` builds NOTHING
  // on a non-chronological stage (no u_l, no capacity gating, no KVL
  // big-M disjunction), so every LineCommitment counts, whatever data it
  // carries.  Rows explicitly marked inactive (`active: 0`) are skipped,
  // as in `check_line_commitments`.
  std::size_t lc_affected = 0;
  std::string lc_listed;
  for (const auto& lc : sys.line_commitment_array) {
    const bool is_inactive = lc.active.has_value()
        && std::holds_alternative<Int>(*lc.active)
        && std::get<Int>(*lc.active) == 0;
    if (is_inactive) {
      continue;
    }
    if (++lc_affected > max_listed) {
      continue;
    }
    lc_listed += std::format("{}'{}'", lc_listed.empty() ? "" : ", ", lc.name);
  }
  if (lc_affected > 0) {
    if (lc_affected > max_listed) {
      lc_listed += std::format(", ... and {} more", lc_affected - max_listed);
    }
    report(std::format(
               "{} LineCommitment(s) on {} non-chronological stage(s) "
               "(first: stage uid={}): switching is not built there; the "
               "line stays closed in every block (fixed_status / must_run / "
               "costs ignored): {}.  Set Stage.chronological = true to build "
               "it, or model_options.uc_nonchronological_data = 'ignore' to "
               "silence ('error' rejects the case)",
               lc_affected,
               block_stages.size(),
               block_stages.front(),
               lc_listed),
           "LineCommitment");
  }
}

/// Why a ReserveProvision direction builds no LP column (#1178), or
/// nullopt when it is built (or when that cannot be told from the input:
/// unknown zone ids are reported elsewhere and count as built).
/// `ReserveProvisionLP::add_provision` creates the up (down) column only
/// when the direction is wired (`ur_provision_factor`, or `urmax` alone
/// since #1155) AND at least one of its reserve zones has an up (down)
/// requirement row: `urreq` / `urmin` (0 included) or `urreq_planes`.
[[nodiscard]] std::optional<std::string_view> rterm_unbuilt_reason(
    const ReserveProvision& rp,
    bool up,
    const std::map<Uid, const ReserveZone*>& zone_by_uid,
    const std::map<Name, const ReserveZone*, std::less<>>& zone_by_name)
{
  // Mirrors ReserveProvisionLP: a direction is wired by its provision
  // factor, or by its cap alone (factor defaults to 1); a block builds
  // a column only where the factor is > 0; a provision with no zone is
  // a standalone offer whose columns ARE built (corrective N-1, user
  // constraints); a zoned one builds them only where a zone has a
  // requirement in that direction.
  const auto& factor = up ? rp.ur_provision_factor : rp.dr_provision_factor;
  const auto& cap = up ? rp.urmax : rp.drmax;
  if (!factor.has_value() && !cap.has_value()) {
    return up ? "neither urmax nor ur_provision_factor is set"
              : "neither drmax nor dr_provision_factor is set";
  }
  if (factor.has_value() && !std::holds_alternative<FileSched>(*factor)
      && std::ranges::none_of(inline_values(factor),
                              [](double x) { return x > 0.0; }))
  {
    return up ? "ur_provision_factor is not > 0 in any block"
              : "dr_provision_factor is not > 0 in any block";
  }
  if (rp.reserve_zones.empty()) {
    return std::nullopt;  // standalone offer: its columns are built
  }
  for (const auto& sid : rp.reserve_zones) {
    const ReserveZone* zone = nullptr;
    if (const auto* u = std::get_if<Uid>(&sid)) {
      if (const auto it = zone_by_uid.find(*u); it != zone_by_uid.end()) {
        zone = it->second;
      }
    } else if (const auto it = zone_by_name.find(std::get<Name>(sid));
               it != zone_by_name.end())
    {
      zone = it->second;
    }
    if (zone == nullptr) {
      return std::nullopt;  // unknown zone: not this check's business
    }
    const bool has_req = up
        ? (zone->urreq.has_value() || zone->urmin.has_value()
           || !zone->urreq_planes.empty())
        : (zone->drreq.has_value() || zone->drmin.has_value()
           || !zone->drreq_planes.empty());
    if (has_req) {
      return std::nullopt;
    }
  }
  return up ? "none of its reserve zones has an up requirement"
            : "none of its reserve zones has a down requirement";
}

/// Visit every element / sum reference of @p terms, nested wrappers
/// (`abs`, `min` / `max`, `if`, `sum{...}`) included.
template<typename OnRef, typename OnSum>
void rterm_walk(const std::vector<ConstraintTerm>& terms,
                const OnRef& on_ref,
                const OnSum& on_sum)
{
  for (const auto& t : terms) {
    if (t.element) {
      on_ref(*t.element);
    }
    if (t.sum_ref) {
      on_sum(*t.sum_ref);
    }
    for (const auto& r : t.element_param_factors) {
      on_ref(r);
    }
    if (t.abs_expr) {
      rterm_walk(t.abs_expr->inner, on_ref, on_sum);
    }
    if (t.minmax_expr) {
      for (const auto& arg : t.minmax_expr->args) {
        rterm_walk(arg, on_ref, on_sum);
      }
    }
    if (t.if_expr) {
      rterm_walk(t.if_expr->then_branch, on_ref, on_sum);
      rterm_walk(t.if_expr->else_branch, on_ref, on_sum);
    }
    if (t.time_agg) {
      rterm_walk(t.time_agg->inner, on_ref, on_sum);
    }
  }
}

/// Operation tables: expressions, `table.output` references of the rights,
/// the elements the inputs read and the length of the `per_stage` lists.
void check_operation_tables(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  try {
    const OperationRunner runner(sys);
  } catch (const std::invalid_argument& e) {
    result.errors.emplace_back(e.what());
    return;
  }
  const auto stages = planning.simulation.stage_array.size();
  for (const auto& table : sys.operation_table_array) {
    const auto check = [&](const Name& input,
                           const auto& elements,
                           std::string_view class_name,
                           const Name& name)
    {
      if (std::ranges::none_of(elements,
                               [&](const auto& e) { return e.name == name; }))
      {
        result.errors.push_back(
            std::format("operation_table '{}': input '{}' reads the unknown "
                        "{} '{}'",
                        table.name,
                        input,
                        class_name,
                        name));
      }
    };
    for (const auto& input : table.inputs) {
      if (const auto& name = input.volume) {
        check(input.name, sys.reservoir_array, "Reservoir", *name);
      }
      if (const auto& name = input.seepage) {
        check(input.name, sys.reservoir_array, "Reservoir", *name);
      }
      if (const auto& name = input.right_in) {
        check(input.name, sys.volume_right_array, "VolumeRight", *name);
      }
      for (const auto& name : input.inflow) {
        check(input.name, sys.flow_array, "Flow", name);
      }
    }
    for (const auto& [name, values] : table.per_stage) {
      if (values.size() < stages) {
        result.errors.push_back(
            std::format("operation_table '{}': per_stage '{}' has {} values "
                        "for {} stages",
                        table.name,
                        name,
                        values.size(),
                        stages));
      }
    }
  }
}

/// User-constraint reserve terms that resolve to no LP column (#1178).
/// A `reserve_provision(X).up` / `.dn` term whose provision direction
/// builds no column (its zones have no requirement in that direction, or
/// the direction is not wired) silently counts as 0 in the row, which
/// can make the case infeasible with no hint.  ONE warning per run: the
/// number of affected constraints, the first five with their dropped
/// terms and reasons, and the constraints that lose EVERY reserve term.
/// Cheap: expressions are parsed only when some provision direction is
/// unbuilt and the expression mentions `reserve_provision`.
void check_user_constraint_reserve_terms(ValidationResult& result,
                                         const System& sys)
{
  if (sys.reserve_provision_array.empty() || sys.user_constraint_array.empty())
  {
    return;
  }
  std::map<Uid, const ReserveZone*> zone_by_uid;
  std::map<Name, const ReserveZone*, std::less<>> zone_by_name;
  for (const auto& rz : sys.reserve_zone_array) {
    zone_by_uid.emplace(rz.uid, &rz);
    zone_by_name.emplace(rz.name, &rz);
  }

  // Unbuilt reason per direction, by provision uid and name.
  struct RtermUnbuilt
  {
    std::optional<std::string_view> up;
    std::optional<std::string_view> dn;
  };
  std::map<Uid, RtermUnbuilt> by_uid;
  std::map<Name, RtermUnbuilt, std::less<>> by_name;
  bool any_unbuilt = false;
  bool all_up_unbuilt = true;
  bool all_dn_unbuilt = true;
  for (const auto& rp : sys.reserve_provision_array) {
    const RtermUnbuilt u {
        .up = rterm_unbuilt_reason(rp, /*up=*/true, zone_by_uid, zone_by_name),
        .dn = rterm_unbuilt_reason(rp, /*up=*/false, zone_by_uid, zone_by_name),
    };
    any_unbuilt = any_unbuilt || u.up.has_value() || u.dn.has_value();
    all_up_unbuilt = all_up_unbuilt && u.up.has_value();
    all_dn_unbuilt = all_dn_unbuilt && u.dn.has_value();
    by_uid.emplace(rp.uid, u);
    by_name.emplace(rp.name, u);
  }
  if (!any_unbuilt) {
    return;
  }

  const auto lookup = [&](std::string_view id) -> const RtermUnbuilt*
  {
    if (id.starts_with("uid:")) {
      Uid uid {};
      const auto digits = id.substr(4);
      const auto* const first = std::to_address(digits.begin());
      const auto* const last = std::to_address(digits.end());
      const auto [ptr, ec] = std::from_chars(first, last, uid);
      if (ec != std::errc {} || ptr != last) {
        return nullptr;
      }
      const auto it = by_uid.find(uid);
      return it == by_uid.end() ? nullptr : &it->second;
    }
    const auto it = by_name.find(id);
    return it == by_name.end() ? nullptr : &it->second;
  };
  // Direction of a canonical reserve_provision attribute; nullopt for any
  // other attribute (the parser folds `uprovision` etc. onto `up` / `dn`).
  const auto direction = [](std::string_view attr) -> std::optional<bool>
  {
    if (attr == "up" || attr == "up_prev") {
      return true;
    }
    if (attr == "dn" || attr == "dn_prev") {
      return false;
    }
    return std::nullopt;
  };

  constexpr std::string_view rp_type = "reserve_provision";
  constexpr std::size_t max_listed = 5;
  constexpr std::size_t max_terms_listed = 3;
  std::size_t affected = 0;
  std::string listed;
  std::vector<std::string_view> all_dropped;

  for (const auto& uc : sys.user_constraint_array) {
    if (!uc.expression.contains(rp_type)) {
      continue;
    }
    ConstraintExpr expr;
    try {
      expr = ConstraintParser::parse(uc.name, uc.expression);
    } catch (const std::exception&) {
      continue;  // syntax errors are reported when the LP is built
    }
    std::size_t n_terms = 0;
    std::vector<std::string> dropped;
    rterm_walk(
        expr.terms,
        [&](const ElementRef& ref)
        {
          if (ref.element_type != rp_type) {
            return;
          }
          const auto dir = direction(ref.attribute);
          if (!dir) {
            return;
          }
          ++n_terms;
          if (const auto* u = lookup(ref.element_id)) {
            if (const auto& why = *dir ? u->up : u->dn) {
              dropped.push_back(std::format("{}('{}').{}: {}",
                                            rp_type,
                                            ref.element_id,
                                            ref.attribute,
                                            *why));
            }
          }
        },
        [&](const SumElementRef& sum)
        {
          if (sum.element_type != rp_type) {
            return;
          }
          const auto dir = direction(sum.attribute);
          if (!dir) {
            return;
          }
          if (sum.all_elements) {
            ++n_terms;
            if (sum.filters.empty()
                && (*dir ? all_up_unbuilt : all_dn_unbuilt)) {
              dropped.push_back(
                  std::format("sum({}(all).{}): no reserve provision builds "
                              "that column",
                              rp_type,
                              sum.attribute));
            }
            return;
          }
          for (const auto& id : sum.element_ids) {
            ++n_terms;
            if (const auto* u = lookup(id)) {
              if (const auto& why = *dir ? u->up : u->dn) {
                dropped.push_back(std::format(
                    "sum({}('{}').{}): {}", rp_type, id, sum.attribute, *why));
              }
            }
          }
        });
    if (dropped.empty()) {
      continue;
    }
    if (dropped.size() == n_terms) {
      all_dropped.push_back(uc.name);
    }
    if (++affected > max_listed) {
      continue;
    }
    std::string terms;
    for (std::size_t k = 0; k < dropped.size() && k < max_terms_listed; ++k) {
      terms += std::format("{}{}", k == 0 ? "" : ", ", dropped[k]);
    }
    if (dropped.size() > max_terms_listed) {
      terms += std::format(", ... {} more", dropped.size() - max_terms_listed);
    }
    listed += std::format("{}'{}' ({} of {} reserve terms: {})",
                          listed.empty() ? "" : "; ",
                          uc.name,
                          dropped.size(),
                          n_terms,
                          terms);
  }
  if (affected == 0) {
    return;
  }
  if (affected > max_listed) {
    listed += std::format("; ... and {} more", affected - max_listed);
  }

  std::string all_part;
  if (!all_dropped.empty()) {
    std::string names;
    for (std::size_t k = 0; k < all_dropped.size() && k < max_listed; ++k) {
      names += std::format("{}'{}'", k == 0 ? "" : ", ", all_dropped[k]);
    }
    if (all_dropped.size() > max_listed) {
      names +=
          std::format(", ... and {} more", all_dropped.size() - max_listed);
    }
    all_part = std::format(
        "  {} of them lose EVERY reserve term, so the row keeps only its "
        "other terms (often infeasible): {}.",
        all_dropped.size(),
        names);
  }

  result.add_warning(
      std::format(
          "{} UserConstraint(s) reference reserve provision terms that build "
          "no LP column, so each such term counts as 0: {}.{}  A provision "
          "column exists only where one of its reserve zones has a "
          "requirement in that direction: give the zone urreq / drreq (0 is "
          "enough) or urmin / drmin",
          affected,
          listed,
          all_part),
      DiagnosticMeta {
          .rule = "user_constraint_reserve_terms",
          .element_class = "UserConstraint",
      });
}

/// Daily cap of a `Fuel` or a `FuelGroup`: `offtake_day_start_hour` is a
/// clock hour and the cap is not negative (inline values; a file is not
/// read).
template<typename Element>
void check_day_cap(ValidationResult& result,
                   std::string_view class_name,
                   const std::vector<Element>& elements)
{
  for (const auto& e : elements) {
    if (const auto& start = e.offtake_day_start_hour;
        start && (!std::isfinite(*start) || *start < 0.0 || *start >= 24.0))
    {
      result.errors.push_back(
          std::format("{} '{}': offtake_day_start_hour = {} must be in "
                      "[0, 24)",
                      class_name,
                      e.name,
                      *start));
    }
    if (std::ranges::any_of(inline_values(e.max_offtake_day),
                            [](double v) { return !(v >= 0.0); }))
    {
      result.errors.push_back(
          std::format("{} '{}': max_offtake_day must be >= 0 [fuel unit/day]",
                      class_name,
                      e.name));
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

/// Negative inline values of signed reserve costs (`allow_negative_cost`).
struct NegativeCostScan
{
  std::size_t count {0};  ///< negative cells
  std::size_t provisions {0};  ///< provisions with a negative cell
  double min {0.0};  ///< most negative value [USD/MW·h]
  std::string where {};  ///< element, field and [stage][block] of `min`
};

/// Count the negative inline cells of @p fs (file references unknown).
/// Returns true when @p fs has at least one negative cell.
template<typename FieldSched>
bool scan_negative_cost(const FieldSched& fs,
                        std::string_view owner_name,
                        std::string_view field_name,
                        NegativeCostScan& out)
{
  bool found = false;
  std::vector<std::size_t> path;
  const auto scan = [&](this const auto& self, const auto& val) -> void
  {
    using T = std::remove_cvref_t<decltype(val)>;
    if constexpr (std::is_arithmetic_v<T>) {
      const auto v = static_cast<double>(val);
      if (v < 0.0) {
        found = true;
        ++out.count;
        if (v < out.min) {
          out.min = v;
          std::string idx;
          for (const auto i : path) {
            idx += std::format("[{}]", i);
          }
          out.where = std::format(
              "ReserveProvision '{}' {}{}", owner_name, field_name, idx);
        }
      }
    } else if constexpr (std::is_same_v<T, FileSched>) {
      // Unknown until load time: the LP builder tallies it.
    } else {
      std::size_t i = 0;
      for (const auto& sub : val) {
        path.push_back(i++);
        self(sub);
        path.pop_back();
      }
    }
  };
  std::visit(scan, fs);
  return found;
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
    // An `fmax_rule` cap is always min(fmax, rule): `combine` (a floor
    // option) would be silently ignored.
    if (fr.fmax_rule.has_value()
        && fr.fmax_rule->combine != RuleCombine::replace)
    {
      result.errors.push_back(std::format(
          "FlowRight '{}': fmax_rule sets \"combine\"; the cap is always "
          "min(fmax, rule) (combine is only supported on fmin_rule)",
          fr.name));
    }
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
    // `reset_debit_mode` only says how the `reset_debit_right` state
    // enters the reset row: without the reference it is dangling.
    if (vr.reset_debit_mode.has_value() && !vr.reset_debit_right.has_value()) {
      result.errors.push_back(
          std::format("VolumeRight '{}': reset_debit_mode is set but "
                      "reset_debit_right is not (the mode has no effect)",
                      vr.name));
    }
    // `remaining` offsets the reset row by the DEBIT right's emax (A in
    // `eini - a = provision - A`): without it the row has no meaning.
    const bool debit_remaining =
        vr.reset_debit_mode == ResetDebitMode::remaining;
    if (const auto* sid =
            vr.reset_debit_right ? &*vr.reset_debit_right : nullptr;
        debit_remaining && sid != nullptr)
    {
      const auto it = std::ranges::find_if(
          sys.volume_right_array,
          [sid](const VolumeRight& d)
          {
            const auto* n = std::get_if<Name>(sid);
            return n != nullptr ? d.name == *n : d.uid == std::get<Uid>(*sid);
          });
      if (it != sys.volume_right_array.end() && !it->emax.has_value()) {
        result.errors.push_back(std::format(
            "VolumeRight '{}': reset_debit_mode remaining on '{}' needs an "
            "emax on its debit right '{}'",
            vr.name,
            vr.name,
            it->name));
      }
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

  // ReserveZone: `urcost` / `drcost` price the requirement SHORTAGE
  // ($/MW short).  Negative, the fixed-requirement form rewards leaving
  // the requirement unmet (the bookkeeping column `rcol ∈ [0, req]`
  // carries `−cost`, so `rcol = 0` is optimal) and the `*req_planes`
  // form pays for every MW of the free shortage column, so `R = s → ∞`
  // is unbounded.  File-backed values and the
  // `model_options.reserve_shortage_cost` fallback are checked when the
  // zone is built.
  for (const auto& rz : sys.reserve_zone_array) {
    check_opt_field_positive(result,
                             rz.urcost,
                             Positivity::non_negative,
                             "ReserveZone",
                             rz.name,
                             "urcost");
    check_opt_field_positive(result,
                             rz.drcost,
                             Positivity::non_negative,
                             "ReserveZone",
                             rz.name,
                             "drcost");
  }

  // ReserveProvision: `urcost` / `drcost` are the DIRECT provision
  // cost (wear, regulation VOM) of holding 1 MW of reserve for 1 h.  A
  // negative value would pay the LP to hold reserve (it then fills
  // `urmax` for free and leaks a credit into the energy price through
  // the shared headroom row).  Per-service pricing of one unit uses one
  // provision per service, each with its own non-negative cost.
  //
  // `allow_negative_cost: true` (opt-in, e.g. the CEN PCP activation
  // credit) accepts a signed cost; each side that has a cost must then
  // carry its capability bound (`urmax` / `drmax`) so the credited
  // column stays bounded.
  NegativeCostScan negative;
  std::size_t opt_ins = 0;
  for (const auto& rp : sys.reserve_provision_array) {
    if (rp.allow_negative_cost.value_or(false)) {
      ++opt_ins;
      bool any = false;
      for (const auto& [field, fname] :
           {std::pair {&rp.urcost, std::string_view {"urcost"}},
            std::pair {&rp.drcost, std::string_view {"drcost"}}})
      {
        if (field->has_value()) {
          any = scan_negative_cost(**field, rp.name, fname, negative) || any;
        }
      }
      if (any) {
        ++negative.provisions;
      }
    }
    const std::array<std::tuple<const OptTBRealFieldSched*,
                                const OptTBRealFieldSched*,
                                std::string_view,
                                std::string_view>,
                     2>
        sides {{
            {&rp.urcost, &rp.urmax, "urcost", "urmax"},
            {&rp.drcost, &rp.drmax, "drcost", "drmax"},
        }};
    for (const auto& [cost, cap, cname, capname] : sides) {
      if (rp.allow_negative_cost.value_or(false)) {
        if (cost->has_value() && !cap->has_value()) {
          result.errors.push_back(std::format(
              "ReserveProvision '{}': allow_negative_cost needs {} when {} "
              "is set (a negative reserve cost needs a capability bound)",
              rp.name,
              capname,
              cname));
        }
        continue;
      }
      ValidationResult sign;
      check_opt_field_positive(sign,
                               *cost,
                               Positivity::non_negative,
                               "ReserveProvision",
                               rp.name,
                               cname);
      for (auto& e : sign.errors) {
        result.errors.push_back(
            std::move(e)
            + " (set allow_negative_cost: true to accept a signed cost)");
      }
    }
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
  // Signed reserve costs are an error-prone operator-replica mode: report
  // every use loudly, and a useless opt-in quietly.
  if (negative.count > 0) {
    warn_negative_reserve_costs(negative.provisions,
                                negative.count,
                                negative.min,
                                negative.where,
                                "validation");
    result.warnings.push_back(std::format(
        "NEGATIVE RESERVE COSTS: {} ReserveProvision(s), {} block cost(s) "
        "< 0 (allow_negative_cost), min {:.4g} USD/MW·h at {}: results may "
        "be non-physical (operator-replica mode only)",
        negative.provisions,
        negative.count,
        negative.min,
        negative.where));
  } else if (opt_ins > 0) {
    SPDLOG_INFO(
        "allow_negative_cost is set on {} ReserveProvision(s) but no inline "
        "urcost / drcost is negative: the opt-in is unused (file-backed "
        "costs are checked by the LP builder)",
        opt_ins);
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
    // `constant + slope * V` cancels at a break-point: a difference of the
    // size of the rounding of its terms is no violation.
    const auto dust = [constant](Real f, Real bound)
    {
      constexpr Real ulps = 16.0;
      const Real tol = ulps * std::numeric_limits<Real>::epsilon()
          * (std::abs(constant) + std::abs(f - constant) + std::abs(bound));
      return std::isfinite(tol) ? tol : 0.0;
    };

    if (fr.fmin() < lower_bounds[s] - dust(fr.fmin(), lower_bounds[s])) {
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
    if (fr.fmax() > upper_bounds[s] + dust(fr.fmax(), upper_bounds[s])) {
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
  const auto method = planning.options.method.value_or(
      DefaultRef<MethodType> {"planning", "method"});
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
      || !sys.ammonia_storage_array.empty() || !sys.diesel_tank_array.empty()
      || !sys.coal_stockpile_array.empty()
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
  const auto method = planning.options.method.value_or(
      DefaultRef<MethodType> {"planning", "method"});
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
    const auto check_spill_profile =
        [&](std::string_view what, const OptName& value)
    {
      if (value && !enum_from_name<SpillProfile>(*value)) {
        result.errors.push_back(std::format(
            "{} '{}' must be 'auto', 'uniform' or 'free'", what, *value));
      }
    };
    if (const double margin = mo.storage_cap_margin.value_or(
            DefaultRef<Real> {"model", "storage-cap-margin"});
        !std::isfinite(margin) || margin < 0.0)
    {
      result.errors.push_back(std::format(
          "model_options.storage_cap_margin {} must be a finite number >= 0",
          margin));
    }
    check_spill_mode("model_options.reservoir_spill_mode",
                     mo.reservoir_spill_mode);
    check_spill_profile("model_options.reservoir_spill_profile",
                        mo.reservoir_spill_profile);
    if (const auto& value = mo.reservoir_periodic_bounds;
        value && !enum_from_name<PeriodicBounds>(*value))
    {
      result.errors.push_back(
          std::format("model_options.reservoir_periodic_bounds '{}' must be "
                      "'first_last', 'last' or 'none'",
                      *value));
    }
    const auto active_stages =
        std::ranges::count_if(planning.simulation.stage_array,
                              [](const Stage& st) { return st.is_active(); });
    for (const auto& rsv : planning.system.reservoir_array) {
      check_periodic_bounds(
          result, rsv, static_cast<std::size_t>(active_stages));
      check_spill_mode(std::format("Reservoir '{}': spill_mode", rsv.name),
                       rsv.spill_mode);
      check_spill_profile(
          std::format("Reservoir '{}': spill_profile", rsv.name),
          rsv.spill_profile);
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

  // Daily-cycle batteries with eini above emax: see the bound check
  // (`check_battery_close`), which also reads the input tables.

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
/// (see the original a large hydrothermal case configuration where 2 of 16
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

/// The per-phase inflow energy of every aperture of the phase lists
/// `want_phase` selects: what both the wetness-order safeguard
/// (`check_aperture_order_wetness`) and the `aperture_order = auto` index
/// (`compute_aperture_wet_orders`) rank by.
struct PhaseWetness
{
  /// Effective list: `Phase.apertures`, else the active definitions of
  /// `aperture_array` in definition order (the runtime fallback).
  std::vector<Uid> list {};
  /// Inflow energy of each entry of @ref list; empty = not scored.
  std::vector<double> wet {};
};

struct ApertureWetnessScores
{
  std::vector<PhaseWetness> phases {};  ///< parallel to `phase_array`
  /// Why the ranking was impossible (first reason per phase, or global).
  std::vector<std::string> unverifiable {};
  /// A global reason (unreadable / refused table, no scenario-varying
  /// inflow): no phase was scored.
  bool global_failure {false};
  std::size_t unscored_phases {0};  ///< phases with a reason
};

/// Score each listed aperture of the phases `want_phase(phase, list length)`
/// accepts by its per-phase inflow energy — Σ `Flow.discharge` over the
/// phase's (stage, block) cells, weighted by block duration, indexed by
/// the aperture's `source_scenario`.  Sources: inline per-scenario
/// `[scenario][stage][block]` arrays (by scenario position) and
/// file-backed long tables with a `scenario` column (by scenario uid),
/// scored together, each table read once through the bound check's
/// reader and guards (never outside the input directory), indexing only
/// the rows of the inflows that need it.  An aperture whose source
/// scenario is not a forward scenario reads the `aperture_directory`
/// data, as the backward pass does.  Nothing is read when no phase is
/// wanted.
[[nodiscard]] ApertureWetnessScores score_aperture_wetness(
    const Planning& planning,
    const PlanningOptionsLP& opts,
    const std::function<bool(const Phase&, std::size_t)>& want_phase)
{
  ApertureWetnessScores out;
  const auto& sim = planning.simulation;
  const auto& sys = planning.system;
  auto& unverifiable = out.unverifiable;
  out.phases.resize(sim.phase_array.size());
  if (sim.phase_array.empty() || sim.scenario_array.empty()) {
    return out;
  }

  std::vector<bool> want(sim.phase_array.size(), false);
  bool any_wanted = false;
  for (std::size_t pi = 0; pi < sim.phase_array.size(); ++pi) {
    const auto& ph = sim.phase_array[pi];
    auto& list = out.phases[pi].list;
    if (!ph.apertures.empty()) {
      list.assign(ph.apertures.begin(), ph.apertures.end());
    } else {
      for (const auto& ap : sim.aperture_array) {
        if (ap.is_active()) {
          list.push_back(ap.uid);
        }
      }
    }
    want[pi] = !list.empty() && want_phase(ph, list.size());
    any_wanted = any_wanted || want[pi];
  }
  if (!any_wanted) {
    return out;
  }

  // Scenario uid → position in `scenario_array` (positions index the
  // inline [scenario] axis of an STB array — the same convention the
  // LP-side schedule lookup uses).  Only an ACTIVE scenario is a forward
  // scenario an aperture can read (the runtime's `all_scenarios`).
  const auto scen_pos = [&sim](Uid uid) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < sim.scenario_array.size(); ++i) {
      if (sim.scenario_array[i].uid == uid) {
        if (!sim.scenario_array[i].is_active()) {
          return std::nullopt;
        }
        return i;
      }
    }
    return std::nullopt;
  };

  // Scorable inflow flows: active inflows whose discharge varies by
  // scenario — an inline per-scenario 3-D array, or a file-backed long
  // table with a `scenario` column (read here once per table, only the
  // rows of the flows that need it).  Scalar / per-(stage, block) arrays
  // and tables without a `scenario` column are scenario-invariant (no
  // ranking information).
  using Vec3D = std::vector<std::vector<std::vector<Real>>>;
  struct WetInflow
  {
    const Flow* flow {nullptr};
    const Vec3D* data {nullptr};  ///< inline per-scenario array
    std::string table_path {};  ///< file-backed: the table's path
    Uid table_uid {unknown_uid};  ///< file-backed: the uid in the table
  };
  std::vector<WetInflow> inflows;
  std::size_t invariant_tables = 0;
  // path → the uids wanted from it, and its "Class/field" label.
  std::map<std::string, std::pair<std::vector<Uid>, std::string>> wanted;
  const auto input_dir = std::string(opts.input_directory());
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
      inflows.push_back(WetInflow {
          .flow = &flow,
          .data = data,
      });
    } else if (const auto* fsched = std::get_if<FileSched>(&*flow.discharge)) {
      const auto ref =
          parse_file_sched_ref(Flow::class_name.full_name(), *fsched);
      if (const auto why = unsafe_table_ref(ref.class_name, ref.field_name)) {
        // Never read outside the input directory.
        unverifiable.push_back(std::format(
            "Flow '{}' (uid {}) discharge table '{}' is refused ({})",
            flow.name,
            flow.uid,
            *fsched,
            *why));
        continue;
      }
      auto path =
          build_table_path(input_dir, ref.class_name, ref.field_name).string();
      auto& slot = wanted[path];
      slot.first.push_back(ref.uid.value_or(flow.uid));
      slot.second = std::format("{}/{}", ref.class_name, ref.field_name);
      inflows.push_back(WetInflow {
          .flow = &flow,
          .table_path = std::move(path),
          .table_uid = ref.uid.value_or(flow.uid),
      });
    }
  }

  // Read each needed table once (the bound check's reader and guards).
  std::map<std::string, ScenarioLongTable> tables;
  for (const auto& [path, uids_label] : wanted) {
    const auto& [uids, label] = uids_label;
    auto loaded = read_validation_table(path,
                                        opts.input_format() == "parquet",
                                        opts.resource_limits().input_file_cap(),
                                        opts.input_options());
    if (!loaded) {
      unverifiable.push_back(std::format(
          "cannot read discharge table {} ({})", label, loaded.error()));
      continue;
    }
    auto indexed = ScenarioLongTable::index(*loaded, uids);
    if (!indexed) {
      unverifiable.push_back(
          std::format("discharge table {}: {}", label, indexed.error()));
      continue;
    }
    tables.emplace(path, std::move(*indexed));
  }
  // Drop the scenario-invariant file inflows; every other one must be
  // in its table (a partial ranking could nag about a correct file).
  std::erase_if(inflows,
                [&](const WetInflow& in)
                {
                  if (in.data != nullptr) {
                    return false;
                  }
                  const auto it = tables.find(in.table_path);
                  if (it == tables.end()) {
                    return true;  // unreadable: already reported
                  }
                  if (!it->second.has_uid(in.table_uid)) {
                    unverifiable.push_back(std::format(
                        "Flow '{}' (uid {}) has no rows in discharge table {}",
                        in.flow->name,
                        in.flow->uid,
                        wanted.at(in.table_path).second));
                    return true;
                  }
                  if (!it->second.has_scenario()) {
                    ++invariant_tables;
                    return true;
                  }
                  return false;
                });
  if (!unverifiable.empty()) {
    out.global_failure = true;
    return out;
  }

  // Apertures whose source scenario is not a forward scenario read the
  // `aperture_directory` data (the runtime's aperture cache), loaded here
  // only when such an aperture is listed.
  const auto aperture_dir = opts.sddp_aperture_directory();
  // The process-wide instance (`ApertureDataCache::shared`): the aperture
  // ordering and the SDDP backward pass reuse this load.
  std::shared_ptr<const ApertureDataCache> ap_cache;
  std::optional<std::string> ap_cache_refused;
  const auto aperture_cache = [&] -> const ApertureDataCache*
  {
    if (aperture_dir.empty()) {
      return nullptr;
    }
    if (ap_cache == nullptr && !ap_cache_refused.has_value()) {
      if (const auto why = unsafe_table_ref(aperture_dir, "Flow")) {
        ap_cache_refused = *why;
        return nullptr;
      }
      ap_cache = ApertureDataCache::shared(
          std::filesystem::path {input_dir} / aperture_dir,
          opts.resource_limits().input_file_cap());
    }
    return ap_cache.get();
  };

  if (inflows.empty()) {
    unverifiable.push_back(std::format(
        "no active inflow varies by scenario ({} discharge table(s) without "
        "a `scenario` column)",
        invariant_tables));
    out.global_failure = true;
    return out;
  }

  // Aperture uid → its active aperture.
  const auto find_aperture = [&sim](Uid ap_uid) -> const Aperture*
  {
    const auto it = std::ranges::find_if(sim.aperture_array,
                                         [ap_uid](const Aperture& ap)
                                         { return ap.uid == ap_uid; });
    return it == sim.aperture_array.end() || !it->is_active() ? nullptr : &*it;
  };

  // An inflow the aperture directory has no file for keeps the
  // forward-pass value in every aperture of a scene (`update_aperture`
  // skips a missing value): it carries no ranking information, so a
  // phase that lists an aperture read from the directory leaves it out
  // of every aperture's energy (e.g. the gas allotment flows of a daily
  // case, which only the forward scenarios carry).
  const auto absent_from_cache = [&](const WetInflow& in) -> bool
  {
    const auto* cache = aperture_cache();
    return cache != nullptr
        && !cache->has_element(Flow::class_name.full_name(), in.flow->name);
  };

  // Per-phase inflow energy of one aperture: Σ duration × discharge over
  // the phase's (stage, block) cells, from its source scenario (inline
  // position, table scenario uid, or the aperture cache).  With
  // @p skip_absent the inflows `absent_from_cache` selects count for no
  // aperture.  The error says why the aperture cannot be scored.
  const auto phase_wetness =
      [&](const Phase& ph,
          const Aperture& ap,
          bool skip_absent) -> std::expected<double, std::string>
  {
    const auto src_uid = ap.source_scenario;
    const auto src_pos = scen_pos(src_uid);
    const ApertureDataCache* cache = nullptr;
    if (!src_pos.has_value()) {
      cache = aperture_cache();
      if (cache == nullptr) {
        // No aperture_directory: the runtime skips this aperture and
        // check_aperture_references reports it (empty reason: silent).
        return std::unexpected(
            ap_cache_refused.has_value()
                ? std::format("its source scenario {} is not a forward "
                              "scenario and aperture_directory '{}' is "
                              "refused ({})",
                              src_uid,
                              aperture_dir,
                              *ap_cache_refused)
                : std::string {});
      }
    }
    const auto src = make_uid<Scenario>(src_uid);
    if (src_pos.has_value()) {
      for (const auto& in : inflows) {
        if (in.data == nullptr
            && !tables.at(in.table_path).has_scenario_rows(src))
        {
          return std::unexpected(
              std::format("its source scenario {} has no rows in discharge "
                          "table {}",
                          src_uid,
                          wanted.at(in.table_path).second));
        }
      }
    }
    const auto nstages = sim.stage_array.size();
    const auto nblocks = sim.block_array.size();
    const auto first =
        std::min<std::size_t>(ph.first_stage, nstages);  // NOLINT
    const auto last = ph.count_stage == std::dynamic_extent
        ? nstages
        : std::min<std::size_t>(ph.first_stage + ph.count_stage, nstages);
    double total = 0.0;
    for (std::size_t t = first; t < last; ++t) {
      const auto& stg = sim.stage_array[t];
      const auto stage_uid = make_uid<Stage>(stg.uid);
      const auto bfirst = std::min<std::size_t>(stg.first_block, nblocks);
      const auto blast =
          std::min<std::size_t>(stg.first_block + stg.count_block, nblocks);
      for (std::size_t b = bfirst; b < blast; ++b) {
        const auto& blk = sim.block_array[b];
        const auto block_uid = make_uid<Block>(blk.uid);
        if (cache != nullptr) {
          // The aperture cache serves this aperture's inflows.  A
          // scenario-varying inflow with no cache value keeps the scene's
          // own hydrology at run time: not rankable.
          for (const auto& in : inflows) {
            if (skip_absent && absent_from_cache(in)) {
              continue;
            }
            const auto v = cache->lookup(Flow::class_name.full_name(),
                                         in.flow->name,
                                         src,
                                         stage_uid,
                                         block_uid);
            if (!v.has_value() || !std::isfinite(*v)) {
              return std::unexpected(std::format(
                  "aperture_directory has no Flow '{}' value for its source "
                  "scenario {} (stage {}, block {})",
                  in.flow->name,
                  src_uid,
                  stg.uid,
                  blk.uid));
            }
            total += blk.duration * *v;
          }
          continue;
        }
        for (const auto& in : inflows) {
          if (skip_absent && absent_from_cache(in)) {
            continue;
          }
          double v = 0.0;
          if (in.data != nullptr) {
            const auto& data = *in.data;
            if (*src_pos >= data.size() || t >= data[*src_pos].size()
                || b - bfirst >= data[*src_pos][t].size())
            {
              return std::unexpected(std::format(
                  "Flow '{}' inline discharge has no [scenario {}][stage "
                  "{}][block {}] entry",
                  in.flow->name,
                  *src_pos,
                  t,
                  b - bfirst));
            }
            v = data[*src_pos][t][b - bfirst];
          } else {
            v = tables.at(in.table_path)
                    .value(in.table_uid, src, stage_uid, block_uid)
                    .value_or(0.0);
          }
          if (!std::isfinite(v)) {
            return std::unexpected(std::format(
                "Flow '{}' discharge is not finite at scenario {} stage {} "
                "block {}",
                in.flow->name,
                src_uid,
                stg.uid,
                blk.uid));
          }
          total += blk.duration * v;
        }
      }
    }
    return total;
  };

  for (std::size_t pi = 0; pi < sim.phase_array.size(); ++pi) {
    if (!want[pi]) {
      continue;
    }
    const auto& ph = sim.phase_array[pi];
    auto& pw = out.phases[pi];
    pw.wet.reserve(pw.list.size());
    // Does the phase list an aperture read from the aperture directory?
    const bool skip_absent = std::ranges::any_of(
        pw.list,
        [&](Uid ap_uid)
        {
          const auto* ap = find_aperture(ap_uid);
          return ap != nullptr && !scen_pos(ap->source_scenario).has_value();
        });
    if (skip_absent && std::ranges::all_of(inflows, absent_from_cache)) {
      unverifiable.push_back(std::format(
          "Phase uid={}: aperture_directory '{}' has none of the {} "
          "scenario-varying inflow(s)",
          ph.uid,
          aperture_dir,
          inflows.size()));
      ++out.unscored_phases;
      continue;
    }
    for (const auto ap_uid : pw.list) {
      const auto* ap = find_aperture(ap_uid);
      if (ap == nullptr) {
        // Unknown / inactive aperture: check_aperture_references
        // reports it; the runtime skips it.
        pw.wet.clear();
        break;
      }
      const auto w = phase_wetness(ph, *ap, skip_absent);
      if (!w.has_value()) {
        if (!w.error().empty()) {
          unverifiable.push_back(std::format(
              "Phase uid={} aperture uid={}: {}", ph.uid, ap_uid, w.error()));
          ++out.unscored_phases;
        }
        pw.wet.clear();
        break;
      }
      pw.wet.push_back(*w);
    }
  }
  return out;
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
/// wetness extreme.  Purely advisory: the check itself never changes the
/// selection.  With `sddp_options.aperture_order = "auto"` (default since
/// gtopt 1.5.0) every phase list gtopt can rank is selected through its
/// own inflow-energy index (`compute_aperture_wet_orders`, same measure),
/// so the per-phase warning is only issued for `"given"` cases and for
/// phases without a list of their own; the "could not verify" warning
/// stays in both modes.
///
/// Sources (`score_aperture_wetness`): inline per-scenario
/// `[scenario][stage][block]` arrays (by scenario position) and file-backed
/// long tables with a `scenario` column (`Flow/discharge.parquet` / `.csv` /
/// `.zst`, what every converter writes; by scenario uid), scored together. Each
/// table is read once, through the bound check's reader and guards (never
/// outside the input directory), indexing only the rows of the inflows that
/// need it.  An aperture whose source scenario is not a forward scenario reads
/// the `aperture_directory` data, as the backward pass does.  Scalar /
/// per-(stage, block) inflows and tables without a `scenario` column are
/// scenario-invariant and carry no order information.
///
/// When the ranking is impossible — a refused or unreadable table, an
/// inflow missing from its table, a source scenario absent from it, an
/// index out of range, no scenario-varying inflow at all — and the check
/// is on, ONE warning names the first reason ("could not verify"): a
/// partial ranking could nag about a correct list, so nothing else is
/// reported for those phases.  With the check "off", or without
/// sub-selection, nothing is read.
void check_aperture_order_wetness(ValidationResult& result,
                                  const Planning& planning)
{
  const auto& sim = planning.simulation;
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
  // Unset: the built-in default (`strata`).
  const auto global_mode = global_sddp.aperture_selection_mode.value_or(
      std::string {enum_name(PlanningOptionsLP {planning.options}
                                 .sddp_aperture_selection_mode())});
  // A cascade level without a rule of its own inherits the cascade-wide
  // one, else an explicitly set global one, else `strata` (the default
  // since gtopt 1.5.0, `cascade_default_aperture_selection_mode`).
  const auto level_default_mode = [&]
  {
    const PlanningOptionsLP lp_opts {planning.options};
    if (const auto d = lp_opts.cascade_default_aperture_selection_mode()) {
      return std::string {enum_name(*d)};
    }
    return planning.options.cascade_options.sddp_options.aperture_selection_mode
        .value_or(global_mode);
  }();
  // Under a cascade the global scope stands for the levels without
  // `sddp_options` of their own: they select with the level default.
  const bool cascade_run = planning.options.method.value_or(
                               DefaultRef<MethodType> {"planning", "method"})
      == MethodType::cascade;
  scopes.push_back(Scope {
      .num = global_sddp.num_apertures,
      .mode = cascade_run ? level_default_mode : global_mode,
      .label = "sddp_options",
  });
  for (const auto& level : planning.options.cascade_options.level_array) {
    if (level.sddp_options.has_value()) {
      scopes.push_back(Scope {
          .num = level.sddp_options->num_apertures.has_value()
              ? level.sddp_options->num_apertures
              : global_sddp.num_apertures,
          .mode = level.sddp_options->aperture_selection_mode.value_or(
              level_default_mode),
          .label = std::format("cascade level '{}'",
                               level.name.value_or(std::string {"?"})),
      });
    }
  }

  // Nothing to check unless an SDDP run (or a cascade, whose levels are
  // SDDP) sub-selects apertures somewhere: 0 < num_apertures < the length
  // of some phase's effective aperture list.  Otherwise the order cannot
  // change what is solved and the check stays silent — also about
  // file-backed inflows it could not rank.
  const auto method = planning.options.method.value_or(
      DefaultRef<MethodType> {"planning", "method"});
  if (method != MethodType::sddp && method != MethodType::cascade) {
    return;
  }
  const auto active_apertures = static_cast<std::size_t>(std::ranges::count_if(
      sim.aperture_array, [](const Aperture& ap) { return ap.is_active(); }));
  const auto subselects = std::ranges::any_of(
      scopes,
      [&](const Scope& scope)
      {
        if (!scope.num.has_value() || *scope.num <= 0) {
          return false;
        }
        const auto n = static_cast<std::size_t>(*scope.num);
        return std::ranges::any_of(sim.phase_array,
                                   [&](const Phase& ph)
                                   {
                                     const auto len = ph.apertures.empty()
                                         ? active_apertures
                                         : ph.apertures.size();
                                     return len > n;
                                   });
      });
  if (!subselects) {
    return;
  }

  // The check is off: nothing is read, nothing is reported.
  const PlanningOptionsLP opts(planning.options);
  if (opts.sddp_aperture_order_check() == ApertureOrderCheck::off) {
    return;
  }
  // `aperture_order = auto` (default): every phase list gtopt can rank is
  // solved through its inflow-energy index (`compute_aperture_wet_orders`),
  // so only phases WITHOUT a list of their own can still be out of order;
  // the "could not verify" reasons are reported in both modes.
  const bool auto_order =
      opts.sddp_aperture_order() == ApertureOrder::automatic;

  // Score the phases some scope truncates (list longer than its N).
  std::size_t min_n = std::numeric_limits<std::size_t>::max();
  for (const auto& scope : scopes) {
    if (scope.num.has_value() && *scope.num > 0) {
      min_n = std::min(min_n, static_cast<std::size_t>(*scope.num));
    }
  }
  auto scores = score_aperture_wetness(
      planning,
      opts,
      [min_n](const Phase& /*ph*/, std::size_t len) { return len > min_n; });

  // Why the ordering could not be verified: reported once, as a warning
  // naming the first reason (the check stays advisory).
  std::vector<std::string> unverifiable = std::move(scores.unverifiable);
  const auto report_unverifiable =
      [&result, &unverifiable](std::string_view scope_text)
  {
    if (unverifiable.empty()) {
      return;
    }
    const auto more = unverifiable.size() > 1
        ? std::format(" (and {} more)", unverifiable.size() - 1)
        : std::string {};
    result.warnings.push_back(std::format(
        "aperture_order_check could not verify Phase.apertures ordering{}: "
        "{}{}.  The wetness ranking needs every aperture's per-scenario "
        "inflow energy; sort Phase.apertures by per-phase inflow energy in "
        "the converter, or silence with "
        "sddp_options.aperture_order_check=\"off\".",
        scope_text,
        unverifiable.front(),
        more));
  };

  if (scores.global_failure) {
    report_unverifiable("");
    return;
  }

  constexpr double rel_tol = 1e-6;

  for (const auto& scope : scopes) {
    const auto mode = enum_from_name<ApertureSelectionMode>(scope.mode)
                          .value_or(ApertureSelectionMode::head);
    if (!scope.num.has_value() || *scope.num <= 0) {
      continue;  // no sub-selection
    }
    const auto n = static_cast<std::size_t>(*scope.num);

    for (std::size_t pi = 0; pi < sim.phase_array.size(); ++pi) {
      const auto& ph = sim.phase_array[pi];
      const auto& list = scores.phases[pi].list;
      const auto& wet = scores.phases[pi].wet;
      if (list.size() <= n || wet.empty()) {
        continue;  // no truncation, or not scorable (reported above)
      }
      if (auto_order && !ph.apertures.empty()) {
        continue;  // selected through gtopt's own wetness index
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
            "Phase.apertures by per-phase inflow energy ({}), let gtopt "
            "rank it (sddp_options.aperture_order=\"auto\"), or silence "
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
        case ApertureSelectionMode::strata:
        case ApertureSelectionMode::strata_probability:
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
  report_unverifiable(std::format(" for {} phase(s)", scores.unscored_phases));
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

ApertureWetOrders compute_aperture_wet_orders(const Planning& planning)
{
  ApertureWetOrders out;
  // The method the run resolves (the same accessor the runner reads).
  const PlanningOptionsLP opts(planning.options);
  const auto method = opts.method_type_enum();
  if (method != MethodType::sddp && method != MethodType::cascade) {
    return out;
  }
  if (opts.sddp_aperture_order() != ApertureOrder::automatic) {
    return out;
  }
  // Only an ACTIVE phase with a list of its own and at least two entries
  // has an order to rank (a phase without a list keeps the definition
  // order: its "every definition" list is resolved at run time against
  // the `sddp_options.apertures` whitelist).
  auto scores = score_aperture_wetness(
      planning,
      opts,
      [](const Phase& ph, std::size_t /*len*/)
      { return ph.is_active() && ph.apertures.size() >= 2; });
  out.unverifiable = std::move(scores.unverifiable);
  constexpr double rel_tol = 1e-6;
  const auto& phases = planning.simulation.phase_array;
  for (std::size_t pi = 0; pi < phases.size(); ++pi) {
    const auto& pw = scores.phases[pi];
    if (pw.wet.empty()) {
      continue;
    }
    ++out.ranked;
    const auto [min_it, max_it] = std::ranges::minmax_element(pw.wet);
    if (*max_it - *min_it <= rel_tol * std::max(1.0, std::abs(*max_it))) {
      continue;  // no wetness spread: nothing to rank, keep the list
    }
    out.energies.emplace_back(phases[pi].uid, pw.wet);
    auto order = aperture_wet_order(pw.wet, pw.list);
    if (is_identity_order(order)) {
      continue;
    }
    out.orders.emplace_back(phases[pi].uid, std::move(order));
  }
  return out;
}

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
  if (mo.reliability_mode
      && !enum_from_name<ReliabilityMode>(*mo.reliability_mode))
  {
    bad("reliability_mode",
        *mo.reliability_mode,
        names(std::type_identity<ReliabilityMode> {}));
  }
  if (mo.reliability_upstream_form
      && !enum_from_name<ReliabilityUpstreamForm>(
          *mo.reliability_upstream_form))
  {
    bad("reliability_upstream_form",
        *mo.reliability_upstream_form,
        names(std::type_identity<ReliabilityUpstreamForm> {}));
  }
  if (mo.kvl_big_m_mode && !enum_from_name<KvlBigMMode>(*mo.kvl_big_m_mode)) {
    bad("kvl_big_m_mode",
        *mo.kvl_big_m_mode,
        names(std::type_identity<KvlBigMMode> {}));
  }
  if (mo.ldf_phase_model && !enum_from_name<LdfPhaseModel>(*mo.ldf_phase_model))
  {
    bad("ldf_phase_model",
        *mo.ldf_phase_model,
        names(std::type_identity<LdfPhaseModel> {}));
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
  // Risk-averse objective (`risk_measure = cvar` / `trim`).
  //  * monolithic: the end-of-horizon CVaR couples the scenarios of a
  //    scene in one LP row set, so it needs a single phase (a multi-phase
  //    monolithic run solves its phases one after the other: no LP holds
  //    a scenario's total cost);
  //  * sddp / cascade (experimental): the NESTED mean-CVaR of the
  //    backward pass over each cell's apertures
  //    (`include/gtopt/sddp_nested_cvar.hpp`).  Only `cvar` with the
  //    endogenous cost ranking is defined there; the measure is read from
  //    the top-level model_options (one measure for every level), and the
  //    user-authored future cost (`use_user_alpha`) bypasses the aperture
  //    cut, so it is rejected.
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
    const auto method =
        opts.method.value_or(DefaultRef<MethodType> {"planning", "method"});
    if (cascade_cvar) {
      result.errors.emplace_back(
          "cascade_options model_options.risk_measure: the risk measure of a "
          "cascade is set once, in the top-level model_options (every level "
          "applies the same nested mean-CVaR); per-level risk_measure is not "
          "supported");
    }
    if (is_cvar(opts.model_options) && method != MethodType::monolithic) {
      const auto& measure_name = opts.model_options.risk_measure;
      const auto measure = measure_name.has_value()
          ? enum_from_name<RiskMeasure>(*measure_name)
                .value_or(RiskMeasure::expected)
          : RiskMeasure::expected;
      const auto rank_name =
          opts.model_options.risk_rank_by.value_or(std::string {
              enum_name(PlanningOptionsLP::default_risk_rank_by.value())});
      if (measure != RiskMeasure::cvar || rank_name != "cost") {
        result.errors.push_back(std::format(
            "model_options.risk_measure under method '{}' (nested mean-CVaR "
            "of the SDDP backward pass) supports only risk_measure = 'cvar' "
            "with risk_rank_by = 'cost' and risk_tail = 'upper' (got "
            "risk_measure = '{}', risk_rank_by = '{}'); trim and index "
            "ranking are monolithic only",
            enum_name(method),
            enum_name(measure),
            rank_name));
      }
      for (const auto& fc : planning.system.future_cost_array) {
        if (fc.use_user_alpha.value_or(
                DefaultRef<Bool> {"future-cost", "use-user-alpha"}))
        {
          result.errors.push_back(std::format(
              "model_options.risk_measure = 'cvar' under method '{}' cannot "
              "be combined with FutureCost.use_user_alpha: the user-authored "
              "future cost is cut by the plain Benders backward pass, which "
              "the nested mean-CVaR does not reach",
              enum_name(method)));
          break;
        }
      }
      const bool boundary_file =
          opts.sddp_options.boundary_cuts_file.has_value()
          && !opts.sddp_options.boundary_cuts_file->empty();
      const bool fc_file = std::ranges::any_of(
          planning.system.future_cost_array,
          [](const FutureCost& fc)
          { return fc.cuts_file.has_value() && !fc.cuts_file->empty(); });
      if (boundary_file || fc_file) {
        result.warnings.emplace_back(
            "model_options.risk_measure = 'cvar' (nested mean-CVaR, "
            "experimental) with boundary cuts loaded from a file: the "
            "post-horizon future cost they carry is the source run's "
            "(usually risk-neutral) value, so the risk measure covers the "
            "planning horizon only");
      }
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
  // `sddp_options.simulation_state_mode` (1.4.0) was removed in 1.5.0:
  // the simulation pass is free again.  Still parsed so 1.4 inputs load,
  // ignored here with one warning.
  if (opts.sddp_options.simulation_state_mode.has_value()
      || opts.cascade_options.sddp_options.simulation_state_mode.has_value())
  {
    result.warnings.emplace_back(
        "sddp_options.simulation_state_mode was removed in 1.5.0 and is "
        "ignored: the simulation pass re-optimises its states (free), as "
        "before 1.4.0; simulation_ub_check still reports a simulated upper "
        "bound that departs from the training one");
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
/// `model_options.reliability_mode` (an internal design note):
/// the reliability rows need LinDistFlow radiality with parent binaries,
/// exactly one ReliabilityZone, one circuit per bus pair, and
/// non-negative reliability data.
void check_reliability(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  for (const auto& line : sys.line_array) {
    for (const auto& [fname, field] :
         {std::pair {"failure_rate", &line.failure_rate},
          std::pair {"repair_time", &line.repair_time},
          std::pair {"switching_time", &line.switching_time}})
    {
      check_opt_field_positive(
          result, *field, Positivity::non_negative, "Line", line.name, fname);
    }
    if (const auto len = line.length.value_or(0.0); !(len >= 0.0)) {
      result.errors.push_back(std::format(
          "Line '{}': length = {} km must be >= 0", line.name, len));
    }
  }
  for (const auto& dem : sys.demand_array) {
    check_opt_field_positive(result,
                             dem.customers,
                             Positivity::non_negative,
                             "Demand",
                             dem.name,
                             "customers");
  }
  for (const auto& z : sys.reliability_zone_array) {
    for (const auto& [fname, field] :
         {
             std::pair {"eens_cost", &z.eens_cost},
             std::pair {"saidi_incentive_rate", &z.saidi_incentive_rate},
             std::pair {"saidi_reward_rate", &z.saidi_reward_rate},
             std::pair {"saidi_penalty_rate", &z.saidi_penalty_rate},
             std::pair {"saifi_incentive_rate", &z.saifi_incentive_rate},
             std::pair {"saifi_reward_rate", &z.saifi_reward_rate},
             std::pair {"saifi_penalty_rate", &z.saifi_penalty_rate},
         })
    {
      check_opt_field_positive(result,
                               *field,
                               Positivity::non_negative,
                               "ReliabilityZone",
                               z.name,
                               fname);
    }
  }

  const PlanningOptionsLP opts {planning.options};
  if (opts.reliability_mode() == ReliabilityMode::none) {
    if (!sys.reliability_zone_array.empty()) {
      result.warnings.emplace_back(
          "reliability_zone_array is set but model_options.reliability_mode "
          "is \"none\": the zones add nothing to the LP");
    }
    return;
  }
  if (!opts.use_lindistflow() || !opts.ldf_radiality()) {
    result.errors.emplace_back(
        "model_options.reliability_mode = radial_flow needs network_model = "
        "\"lindistflow\", use_single_bus = false and ldf_radiality = true");
  }
  if (planning.options.model_options.ldf_radiality_form
      && opts.ldf_radiality_form() == LdfRadialityForm::scf)
  {
    result.errors.emplace_back(
        "model_options.reliability_mode = radial_flow needs the parent "
        "binaries of ldf_radiality_form = \"st_scf\" or \"mcf_st\" (got "
        "\"scf\"; leave it unset for st_scf)");
  }
  if (sys.reliability_zone_array.size() != 1) {
    result.errors.push_back(std::format(
        "model_options.reliability_mode = radial_flow needs exactly one "
        "ReliabilityZone (got {})",
        sys.reliability_zone_array.size()));
  }

  // One circuit per bus pair: a line and its `replaces` alternatives.
  // Parallel circuits that can be in service together are not modelled
  // (TODO in the design doc).
  std::map<std::pair<std::string, std::string>, std::vector<const Line*>>
      by_pair;
  for (const auto& line : sys.line_array) {
    auto a = format_single_id(line.bus_a);
    auto b = format_single_id(line.bus_b);
    if (b < a) {
      std::swap(a, b);
    }
    by_pair[{std::move(a), std::move(b)}].push_back(&line);
  }
  const auto replaces = [](const Line& alt, const Line& orig)
  {
    if (!alt.replaces) {
      return false;
    }
    if (const auto* u = std::get_if<Uid>(&*alt.replaces)) {
      return *u == orig.uid;
    }
    return std::get<Name>(*alt.replaces) == orig.name;
  };
  for (const auto& [pair, plines] : by_pair) {
    if (plines.size() <= 1) {
      continue;
    }
    const bool family = std::ranges::any_of(
        plines,
        [&](const Line* orig)
        {
          return !orig->replaces
              && std::ranges::all_of(
                  plines,
                  [&](const Line* l)
                  { return l == orig || replaces(*l, *orig); });
        });
    if (family) {
      continue;
    }
    std::string names;
    for (const auto* l : plines) {
      names += std::format(
          "{}'{}' (uid {})", names.empty() ? "" : ", ", l->name, l->uid);
    }
    result.errors.push_back(std::format(
        "reliability_mode = radial_flow: the edge between buses {} and {} "
        "has parallel circuits that can be in service together: {}; the "
        "reliability rows model one circuit per section (a line and its "
        "`replaces` alternatives): merge them into one line",
        pair.first,
        pair.second,
        names));
  }
}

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

/// Three-phase coupling fields (`Line.ldf_phase`, `ldf_mutual_*`),
/// O(lines + partners), always on.  Errors: arrays of unequal length,
/// an unknown phase label, a partner that is missing, is the line
/// itself, has no phase or the line's own phase, a non-finite mutual
/// ohm, mutual lines without `ldf_phase`.  Warning: coupling data
/// without `model_options.ldf_phase_model = "coupled"` (ignored).
void check_line_ldf_phase_coupling(ValidationResult& result,
                                   const Planning& planning)
{
  const auto& lines = planning.system.line_array;
  std::unordered_map<Uid, std::size_t> by_uid;
  std::unordered_map<Name, std::size_t> by_name;
  bool any = false;
  for (const auto& [i, line] : gtopt::compat::enumerate(lines)) {
    by_uid.emplace(line.uid, static_cast<std::size_t>(i));
    by_name.emplace(line.name, static_cast<std::size_t>(i));
    any = any || !line.ldf_mutual_lines.empty() || line.ldf_phase.has_value()
        || !line.ldf_mutual_resistance.empty()
        || !line.ldf_mutual_reactance.empty();
  }
  if (!any) {
    return;
  }
  const auto find = [&](const SingleId& sid) -> const Line*
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      const auto it = by_uid.find(*u);
      return it == by_uid.end() ? nullptr : &lines[it->second];
    }
    const auto it = by_name.find(std::get<Name>(sid));
    return it == by_name.end() ? nullptr : &lines[it->second];
  };
  for (const auto& line : lines) {
    const auto who = std::format("Line '{}' (uid {})", line.name, line.uid);
    std::optional<int> phase;
    if (line.ldf_phase) {
      phase = ldf_phase_index(*line.ldf_phase);
      if (!phase) {
        result.errors.push_back(std::format(
            "{}: ldf_phase '{}' (expected a, b or c)", who, *line.ldf_phase));
      }
    }
    const auto n = line.ldf_mutual_lines.size();
    if (line.ldf_mutual_resistance.size() != n
        || line.ldf_mutual_reactance.size() != n)
    {
      result.errors.push_back(std::format(
          "{}: ldf_mutual_lines ({}), ldf_mutual_resistance ({}) and "
          "ldf_mutual_reactance ({}) must have the same length",
          who,
          n,
          line.ldf_mutual_resistance.size(),
          line.ldf_mutual_reactance.size()));
      continue;
    }
    if (n > 0 && !line.ldf_phase) {
      result.errors.push_back(
          std::format("{}: ldf_mutual_lines needs ldf_phase (a, b or c)", who));
    }
    for (std::size_t k = 0; k < n; ++k) {
      const double r = line.ldf_mutual_resistance[k];
      const double x = line.ldf_mutual_reactance[k];
      if (!std::isfinite(r) || !std::isfinite(x)) {
        result.errors.push_back(std::format(
            "{}: ldf_mutual_resistance / reactance [{}] must be finite",
            who,
            k));
      }
      const auto& sid = line.ldf_mutual_lines[k];
      const auto* other = find(sid);
      if (other == nullptr) {
        result.errors.push_back(
            std::format("{}: ldf_mutual_lines[{}] {} is not a line",
                        who,
                        k,
                        format_single_id(sid)));
        continue;
      }
      if (other == &line) {
        result.errors.push_back(std::format(
            "{}: ldf_mutual_lines[{}] names the line itself", who, k));
        continue;
      }
      const auto other_phase =
          other->ldf_phase ? ldf_phase_index(*other->ldf_phase) : std::nullopt;
      if (!other_phase) {
        result.errors.push_back(
            std::format("{}: ldf_mutual_lines[{}] '{}' has no valid ldf_phase",
                        who,
                        k,
                        other->name));
      } else if (phase && *phase == *other_phase) {
        result.errors.push_back(std::format(
            "{}: ldf_mutual_lines[{}] '{}' is on the same phase '{}'",
            who,
            k,
            other->name,
            line.ldf_phase.value_or("")));
      }
    }
  }
  const auto& mo = planning.options.model_options;
  const bool coupled = mo.ldf_phase_model
      && enum_from_name<LdfPhaseModel>(*mo.ldf_phase_model)
          == LdfPhaseModel::coupled;
  if (!coupled) {
    result.warnings.emplace_back(
        "Line ldf_phase / ldf_mutual_* data is ignored without "
        "model_options.ldf_phase_model = \"coupled\"");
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

/// Hard / soft mode words of the relaxable constraints (#1104, "0 always
/// means 0"): the same `resolve_slack()` table the LP layer applies, here
/// for every element at once so all errors are reported together (exit
/// 2) instead of one at a time from `add_to_lp`.
void check_slack_modes(ValidationResult& result, const System& sys)
{
  const auto check = [&](std::string_view cls,
                         const auto& elem,
                         SlackFieldNames names,
                         const auto& mode,
                         const auto& cost)
  {
    if (auto r = resolve_slack(
            std::format("{} '{}'", cls, elem.name), names, mode, cost);
        !r.has_value())
    {
      result.errors.push_back(std::move(r.error()));
    }
  };
  const auto check_efin = [&](std::string_view cls, const auto& array)
  {
    for (const auto& e : array) {
      check(cls,
            e,
            {.mode = "efin_mode", .cost = "efin_cost"},
            e.efin_mode,
            e.efin_cost);
    }
  };
  check_efin("Reservoir", sys.reservoir_array);
  check_efin("Battery", sys.battery_array);
  check_efin("LngTerminal", sys.lng_terminal_array);
  check_efin("ThermalStorage", sys.thermal_storage_array);
  check_efin("HydrogenStorage", sys.hydrogen_storage_array);
  check_efin("AmmoniaStorage", sys.ammonia_storage_array);
  check_efin("CommodityStorage", sys.commodity_storage_array);
  check_efin("AllowancePool", sys.allowance_pool_array);
  check_efin("VolumeRight", sys.volume_right_array);
  check_efin("DieselTank", sys.diesel_tank_array);
  check_efin("FuelOilTank", sys.fuel_oil_tank_array);
  check_efin("CoalStockpile", sys.coal_stockpile_array);

  for (const auto& uc : sys.user_constraint_array) {
    const OptReal cost = uc.directive.has_value()
        ? uc.directive->effective_penalty(uc.penalty)
        : uc.penalty;
    check("UserConstraint",
          uc,
          {.mode = "penalty_mode", .cost = "penalty"},
          uc.penalty_mode,
          cost);
  }
  for (const auto& fg : sys.flowgate_array) {
    check("Flowgate",
          fg,
          {.mode = "penalty_mode", .cost = "penalty"},
          fg.penalty_mode,
          fg.penalty);
  }
}

}  // namespace

namespace
{

/// #1157: a `weymouth_mode: none` pipe carries flow a → b only
/// unless `bidirectional` is set.  Warn (one message, cheap: one pass,
/// a union-find over the gas nodes) for such pipes with `bidirectional`
/// unset and no reverse arc (a pipe or compressor b → a) whose gas
/// network either has a loop or is fed at more than one node
/// (GasSupply / LngTerminal send-out): there the flow direction is not
/// known in advance and a one-way arc may cut a node off.
void warn_one_way_gas_pipes(ValidationResult& result, const System& sys)
{
  const auto& nodes = sys.gas_node_array;
  if (nodes.empty()
      || std::ranges::none_of(sys.gas_pipe_array,
                              [](const GasPipe& p)
                              {
                                return !p.bidirectional.has_value()
                                    && p.weymouth_mode_enum()
                                    == GasWeymouthMode::none;
                              }))
  {
    return;
  }
  std::map<Uid, std::size_t> by_uid;
  std::map<Name, std::size_t, std::less<>> by_name;
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    by_uid.emplace(nodes[i].uid, i);
    by_name.emplace(nodes[i].name, i);
  }
  const auto index_of = [&](const SingleId& sid) -> std::optional<std::size_t>
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      const auto it = by_uid.find(*u);
      return it == by_uid.end() ? std::nullopt
                                : std::optional<std::size_t> {it->second};
    }
    const auto it = by_name.find(std::get<Name>(sid));
    return it == by_name.end() ? std::nullopt
                               : std::optional<std::size_t> {it->second};
  };

  std::vector<std::size_t> parent(nodes.size());
  for (std::size_t i = 0; i < parent.size(); ++i) {
    parent[i] = i;
  }
  const auto root_of = [&](std::size_t i)
  {
    while (parent[i] != i) {
      parent[i] = parent[parent[i]];
      i = parent[i];
    }
    return i;
  };
  std::set<std::pair<std::size_t, std::size_t>> arcs;  // directed a → b
  std::set<std::pair<std::size_t, std::size_t>> edges;  // undirected
  const auto add_arc = [&](const SingleId& from, const SingleId& to)
  {
    const auto a = index_of(from);
    const auto b = index_of(to);
    if (!a || !b || *a == *b) {
      return;
    }
    arcs.emplace(*a, *b);
    edges.emplace(std::min(*a, *b), std::max(*a, *b));
    parent[root_of(*a)] = root_of(*b);
  };
  for (const auto& p : sys.gas_pipe_array) {
    add_arc(p.gas_node_a, p.gas_node_b);
  }
  for (const auto& c : sys.gas_compressor_array) {
    add_arc(c.gas_node_in, c.gas_node_out);
  }

  // Per component: nodes, distinct undirected edges, fed nodes.
  std::vector<std::size_t> ncount(nodes.size(), 0);
  std::vector<std::size_t> ecount(nodes.size(), 0);
  std::vector<std::size_t> fcount(nodes.size(), 0);
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    ++ncount[root_of(i)];
  }
  for (const auto& [a, b] : edges) {
    ++ecount[root_of(a)];
  }
  std::set<std::size_t> fed;
  for (const auto& gs : sys.gas_supply_array) {
    if (const auto i = index_of(gs.gas_node)) {
      fed.insert(*i);
    }
  }
  for (const auto& t : sys.lng_terminal_array) {
    if (t.gas_node) {
      if (const auto i = index_of(*t.gas_node)) {
        fed.insert(*i);
      }
    }
  }
  for (const auto i : fed) {
    ++fcount[root_of(i)];
  }

  std::vector<std::string> names;
  for (const auto& p : sys.gas_pipe_array) {
    if (p.bidirectional.has_value()
        || p.weymouth_mode_enum() != GasWeymouthMode::none)
    {
      continue;
    }
    const auto a = index_of(p.gas_node_a);
    const auto b = index_of(p.gas_node_b);
    if (!a || !b || *a == *b || arcs.contains({*b, *a})) {
      continue;
    }
    const auto root = root_of(*a);
    const bool meshed = ecount[root] >= ncount[root];
    if (meshed || fcount[root] > 1) {
      names.push_back(std::format("'{}' (uid {})", p.name, p.uid));
    }
  }
  if (names.empty()) {
    return;
  }
  constexpr std::size_t kMaxListed = 10;
  std::string listed;
  for (std::size_t k = 0; k < names.size(); ++k) {
    if (k == kMaxListed) {
      listed += std::format(", ... ({} more)", names.size() - kMaxListed);
      break;
    }
    listed += k == 0 ? names[k] : std::format(", {}", names[k]);
  }
  result.warnings.push_back(std::format(
      "GasPipe: {} weymouth_mode none pipe(s) carry flow gas_node_a -> "
      "gas_node_b only, have no reverse arc and sit in a gas network with "
      "a loop or more than one fed node: {}.  Set bidirectional: true for "
      "a two-way pipe (or bidirectional: false to keep it one-way and "
      "silence this warning)",
      names.size(),
      listed));
}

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
    if (pipe.bidirectional.value_or(false)
        && pipe.weymouth_mode_enum() == GasWeymouthMode::radial)
    {
      err(cls,
          pipe,
          "bidirectional",
          "true with weymouth_mode radial (the tangent outer approximation "
          "holds for a -> b flow only; a free flow sign makes the Weymouth "
          "equation non-convex and needs a direction binary).  Use "
          "weymouth_mode linearized (signed flow, pressures) or none "
          "(capacity only)");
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

  warn_one_way_gas_pipes(result, sys);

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
    // A negative cost would pay for shaft work that moves no gas.
    check_opt_field_positive(result,
                             cs.vom_cost,
                             Positivity::non_negative,
                             cls,
                             cs.name,
                             "vom_cost");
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
    // Gas-side flare: cost, capacity and emission factors are finite and
    // >= 0 (capacity 0 = no flare column).
    const auto check_flare = [&](std::string_view field, const OptReal& v)
    {
      if (v.has_value() && (!std::isfinite(*v) || *v < 0.0)) {
        err(cls, t, field, std::format("{} (expected finite and >= 0)", *v));
      }
    };
    check_flare("flare_cost", t.flare_cost);
    check_flare("flare_capacity", t.flare_capacity);
    check_flare("flare_co2_factor", t.flare_co2_factor);
    check_flare("flare_ch4_factor", t.flare_ch4_factor);
    check_flare("combustion_co2_factor", t.combustion_co2_factor);
    check_flare("regas_co2_factor", t.regas_co2_factor);
    check_flare("regas_ch4_factor", t.regas_ch4_factor);
    check_flare("regas_fugitive_factor", t.regas_fugitive_factor);
    check_flare("boil_off_handling_cost", t.boil_off_handling_cost);
    // Vaporizer own fuel gas: a small share of the gas regasified (SCV
    // burns 1.5–2 %); 10 % or more is a unit error.
    if (const auto& a = t.regas_fuel_share;
        a && (!std::isfinite(*a) || *a < 0.0 || *a >= 0.1))
    {
      err(cls,
          t,
          "regas_fuel_share",
          std::format("{} (expected in [0, 0.1): the vaporizer's own fuel "
                      "gas as a share of the gas regasified, e.g. 0.015 for "
                      "a submerged combustion vaporizer)",
                      *a));
    }
    // Surplus outlet: a known mode (unset = hard), and no data of another
    // outlet (it would be silently ignored).
    if (!t.surplus_mode_valid()) {
      err(cls,
          t,
          "surplus_mode",
          std::format("'{}' (expected 'hard', 'reroute' or 'flare')",
                      t.surplus_mode.value_or("")));
    } else {
      const auto mode = t.surplus_mode_enum().value_or(LngSurplusMode::hard);
      const bool has_release = t.diversion_cost.has_value()
          || t.diversion_value.has_value() || t.diversion_max.has_value()
          || t.diversion_integer.has_value();
      const bool has_flare =
          t.flare_cost.has_value() || t.flare_capacity.has_value();
      const bool clash =
          (mode == LngSurplusMode::hard && (has_release || has_flare))
          || (mode == LngSurplusMode::reroute && has_flare)
          || (mode == LngSurplusMode::flare && has_release);
      if (clash) {
        err(cls,
            t,
            "surplus_mode",
            std::format("'{}' conflicts with the {} fields: one outlet per "
                        "terminal (hard, the default: none; reroute: "
                        "diversion_*; flare: flare_cost / flare_capacity)",
                        t.surplus_mode.value_or("hard"),
                        has_release ? "diversion_*" : "flare_*"));
      }
      // The flare burns vapour at the terminal's gas node, downstream of
      // the vaporizers: flare mode needs a `gas_node`.
      if (mode == LngSurplusMode::flare && !t.gas_node.has_value()) {
        err(cls,
            t,
            "gas_node",
            "unset with surplus_mode 'flare': the flare burns regasified "
            "vapour at a GasNode; add a GasNode for the terminal (e.g. "
            "{\"name\": \"<terminal>_gas\"}) and set gas_node");
      }
      // Reroute: the cargo is sold elsewhere, so it needs its net-back
      // (never defaulted to the cargo price) and it must be >= the
      // separate diversion_cost.
      if (mode == LngSurplusMode::reroute) {
        if (!t.diversion_value.has_value()) {
          err(cls,
              t,
              "diversion_value",
              "unset with surplus_mode 'reroute': give the net-back of a "
              "rerouted cargo ($/m3: resale or destination price - freight "
              "/ regas differential - the seller's profit share)");
        }
        const auto& value_sched = t.diversion_value;
        const auto at = [](const OptTRealFieldSched& f,
                           std::size_t i) -> std::optional<Real>
        {
          if (!f.has_value()) {
            return std::nullopt;
          }
          if (const auto* r = std::get_if<Real>(&*f)) {
            return *r;
          }
          if (const auto* v = std::get_if<std::vector<Real>>(&*f);
              v != nullptr && i < v->size())
          {
            return (*v)[i];
          }
          return std::nullopt;
        };
        const auto len = [](const OptTRealFieldSched& f) -> std::size_t
        {
          if (f.has_value()) {
            if (const auto* v = std::get_if<std::vector<Real>>(&*f)) {
              return v->size();
            }
          }
          return 1;
        };
        const auto n = std::max(len(value_sched), len(t.diversion_cost));
        for (std::size_t i = 0; i < n; ++i) {
          const auto value = at(value_sched, i);
          const auto cost = t.diversion_cost.has_value()
              ? at(t.diversion_cost, i)
              : std::optional<Real> {LngTerminal::default_diversion_cost};
          if (value.has_value() && cost.has_value() && *value < *cost) {
            err(cls,
                t,
                "diversion_value",
                std::format("{} $/m3 below the diversion_cost {} $/m3 (stage "
                            "index {}): a negative net-back would make "
                            "rerouting a cost and the gas value negative; "
                            "the resale value must cover the reroute cost",
                            *value,
                            *cost,
                            i));
            break;
          }
        }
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

/// True when an inline floor schedule has a positive entry (a scalar,
/// or any element of a per-block table).  File-backed schedules are left
/// to the LP build, which checks the resolved column floors.
[[nodiscard]] bool mode_binary_floor_positive(const OptTBRealFieldSched& f)
{
  if (!f) {
    return false;
  }
  if (const auto* v = std::get_if<double>(&*f)) {
    return *v > 0.0;
  }
  if (const auto* t = std::get_if<std::vector<std::vector<double>>>(&*f)) {
    return std::ranges::any_of(
        *t,
        [](const auto& row)
        { return std::ranges::any_of(row, [](double x) { return x > 0.0; }); });
  }
  return false;
}

/// ``Battery.mode_binary`` / ``Converter.mode_binary`` (single
/// charge/discharge mode binary): one integer per block works only
/// without minimum levels and without another exclusivity form.
void check_battery_mode_binary(ValidationResult& result,
                               const Planning& planning)
{
  const auto& sys = planning.system;
  const PlanningOptionsLP options(planning.options);
  const auto matches = [](const SingleId& sid, Uid uid, const Name& name)
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      return *u == uid;
    }
    const auto* n = std::get_if<Name>(&sid);
    return n != nullptr && *n == name;
  };
  for (const auto& bat : sys.battery_array) {
    if (!bat.mode_binary.value_or(false)) {
      continue;
    }
    if (bat.commitment.value_or(false)) {
      result.errors.push_back(std::format(
          "Battery '{}': mode_binary = true and commitment = true are two "
          "forms of charge/discharge exclusivity; use commitment (two "
          "mode binaries) when the battery has minimum charge / discharge "
          "levels, else mode_binary alone",
          bat.name));
    }
    const bool mode_cmt = std::ranges::any_of(
        sys.commitment_array,
        [&](const Commitment& c)
        { return c.battery && matches(*c.battery, bat.uid, bat.name); });
    if (mode_cmt) {
      result.errors.push_back(std::format(
          "Battery '{}': mode_binary = true together with a battery-mode "
          "Commitment; use one exclusivity form",
          bat.name));
    }
    for (const auto& [field, sched] :
         {
             std::pair {"pmin_charge", &bat.pmin_charge},
             std::pair {"pmin_discharge", &bat.pmin_discharge},
         })
    {
      if (mode_binary_floor_positive(*sched)) {
        result.errors.push_back(std::format(
            "Battery '{}': mode_binary = true with a positive {}: one mode "
            "binary cannot gate a minimum level; use commitment = true "
            "(two independent mode binaries) instead",
            bat.name,
            field));
      }
    }
    if (!bat.exclusive_charge_discharge.value_or(true)) {
      result.errors.push_back(std::format(
          "Battery '{}': mode_binary = true makes charge and discharge "
          "exclusive; it contradicts exclusive_charge_discharge = false",
          bat.name));
    }
    if (bat.bus
        && options.battery_flow_mode(bat.flow_mode) == BatteryFlowMode::single)
    {
      result.warnings.push_back(std::format(
          "Battery '{}': mode_binary is a no-op with flow_mode = single "
          "(one signed flow, nothing to exclude)",
          bat.name));
      continue;
    }
    if (bat.bus
        && (!bat.pmax_charge
            || (!bat.pmax_discharge && !battery_discharge_power_bound(bat))))
    {
      result.errors.push_back(std::format(
          "Battery '{}': mode_binary = true needs a finite charge and "
          "discharge rating (set pmax_charge and pmax_discharge); the "
          "mode rows use them as big-M",
          bat.name));
    }
  }
  for (const auto& conv : sys.converter_array) {
    if (conv.mode_binary.value_or(false) && conv.commitment.value_or(false)) {
      result.errors.push_back(std::format(
          "Converter '{}': mode_binary = true and commitment = true are "
          "two forms of charge/discharge exclusivity; use one",
          conv.name));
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

/// Lossless mode charges the cycling cost on an envelope z ≥ |p|: a
/// negative cost would let z grow for free.  (File schedules are checked
/// when the LP is built.)
void check_lossless_battery_costs(ValidationResult& result,
                                  const Planning& planning)
{
  if (!PlanningOptionsLP::lossless_of(planning.options.model_options)) {
    return;
  }
  const auto negative = [](const OptTBRealFieldSched& f)
  {
    const auto* v = f ? std::get_if<double>(&*f) : nullptr;
    return v != nullptr && *v < 0.0;
  };
  for (const auto& bat : planning.system.battery_array) {
    for (const auto& [field, sched] :
         {std::pair {"charge_cost", &bat.charge_cost},
          std::pair {"discharge_cost", &bat.discharge_cost}})
    {
      if (negative(*sched)) {
        result.errors.push_back(std::format(
            "Battery '{}': {} must be >= 0 under model_options.lossless",
            bat.name,
            field));
      }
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
    if (bat.charge_source) {
      reject("`charge_source` (charge capped by a co-located plant)");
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

/// `Commitment.reserve_ramp_minutes`: a positive time, on a commitment of
/// one generator with a ramp limit, with the default ramp rows.
void check_reserve_ramp_minutes(ValidationResult& result,
                                const Planning& planning,
                                const Commitment& cm)
{
  if (!cm.reserve_ramp_minutes) {
    return;
  }
  if (!std::isfinite(*cm.reserve_ramp_minutes)
      || *cm.reserve_ramp_minutes <= 0.0)
  {
    result.errors.push_back(
        std::format("Commitment uid={} '{}': reserve_ramp_minutes = {} must "
                    "be finite and > 0 (leave it unset for no coupling)",
                    cm.uid,
                    cm.name,
                    *cm.reserve_ramp_minutes));
  }
  if (cm.demand || cm.battery || cm.is_configuration()) {
    result.errors.push_back(
        std::format("Commitment uid={} '{}': reserve_ramp_minutes applies to "
                    "single-generator commitments only",
                    cm.uid,
                    cm.name));
  }
  if (planning.options.model_options.ramp_formula.value_or("") == "central2") {
    result.errors.push_back(
        std::format("Commitment uid={} '{}': reserve_ramp_minutes needs "
                    "model_options.ramp_formula = 'backward' (not 'central2')",
                    cm.uid,
                    cm.name));
  }
  if (!cm.ramp_up && !cm.ramp_down) {
    result.warnings.push_back(
        std::format("Commitment uid={} '{}': reserve_ramp_minutes without "
                    "ramp_up / ramp_down has no effect",
                    cm.uid,
                    cm.name));
  }
}

/// Configuration commitment (`members`): every member generator exists,
/// appears once, and is gated by no other commitment; the
/// generator-only fields (noload_fuel, power_based, trajectories) are
/// rejected (the configuration gates an aggregate output, not one
/// generator).
template<typename Matches>
void check_configuration_members(ValidationResult& result,
                                 const System& sys,
                                 const Commitment& cm,
                                 const Matches& matches)
{
  const auto gen_of = [&](const SingleId& sid) -> const Generator*
  {
    const auto it = std::ranges::find_if(
        sys.generator_array,
        [&](const Generator& g) { return matches(sid, g.uid, g.name); });
    return it == sys.generator_array.end() ? nullptr : &*it;
  };
  std::set<Uid> seen;
  for (const auto& m : cm.members) {
    const auto* gen = gen_of(m.generator);
    if (gen == nullptr) {
      result.errors.push_back(
          std::format("Commitment uid={} '{}': member generator '{}' not found",
                      cm.uid,
                      cm.name,
                      format_single_id(m.generator)));
      continue;
    }
    if (!seen.insert(gen->uid).second) {
      result.errors.push_back(
          std::format("Commitment uid={} '{}': member generator '{}' is "
                      "listed twice",
                      cm.uid,
                      cm.name,
                      gen->name));
      continue;
    }
    for (const auto& other : sys.commitment_array) {
      if (&other == &cm) {
        continue;
      }
      const bool gates =
          (other.targets_generator() && gen_of(other.generator) == gen)
          || std::ranges::any_of(other.members,
                                 [&](const CommitmentMember& om)
                                 { return gen_of(om.generator) == gen; });
      if (gates) {
        result.errors.push_back(std::format(
            "Commitment uid={} '{}': member generator '{}' is also gated by "
            "Commitment '{}' (one commitment per generator)",
            cm.uid,
            cm.name,
            gen->name,
            other.name));
      }
    }
  }
  if (cm.noload_fuel.value_or(0.0) != 0.0
      || cm.uc_formulation.value_or("") == "power_based"
      || !cm.startup_trajectory.empty() || !cm.shutdown_trajectory.empty())
  {
    result.errors.push_back(std::format(
        "Commitment uid={} '{}': noload_fuel, uc_formulation = power_based "
        "and start-up / shut-down trajectories apply to single-generator "
        "commitments only (a configuration gates the aggregate output of "
        "its members)",
        cm.uid,
        cm.name));
  }
  if (!cm.member_startup_cost()
      && std::ranges::any_of(cm.members,
                             [](const CommitmentMember& m)
                             { return m.startup_cost.has_value(); }))
  {
    result.warnings.push_back(std::format(
        "Commitment uid={} '{}': member startup_cost is used only with "
        "startup_cost_mode = 'member'; ignored",
        cm.uid,
        cm.name));
  }
}

/// `Commitment.status_sum`: every term names another commitment (or a
/// member of a configuration) once, with a coefficient > 0, and the terms
/// are no sums themselves.  A machine commitment (no target) has no
/// output, so the fields that need one are rejected.
template<typename Matches>
void check_commitment_status_sum(ValidationResult& result,
                                 const Planning& planning,
                                 const Commitment& cm,
                                 const Matches& matches)
{
  const auto& all = planning.system.commitment_array;
  const auto error = [&](std::string_view what)
  {
    result.errors.push_back(
        std::format("Commitment uid={} '{}': {}", cm.uid, cm.name, what));
  };
  if (cm.demand || cm.battery) {
    error("status_sum is not valid with demand or battery");
  }

  // The commitment behind a term; a member name gives its configuration.
  const auto find = [&](const SingleId& sid) -> const Commitment*
  {
    for (const auto& c : all) {
      if (matches(sid, c.uid, c.name)) {
        return &c;
      }
      for (const auto& m : c.members) {
        if (matches(sid, unknown_uid, commitment_member_name(c, m))) {
          return &c;
        }
      }
    }
    return nullptr;
  };
  const auto& dflt = planning.options.model_options.long_transition;
  const auto no_uc = [&](const Commitment& c)
  {
    return c.is_cyclic()
        && (c.long_transition_at(c.long_transition_schedule.size(), dflt)
                == "no_uc"
            || std::ranges::contains(c.long_transition_schedule,
                                     std::string_view {"no_uc"}));
  };
  std::set<std::string> seen;
  double initial = 0.0;
  bool initial_known = cm.initial_status.has_value() && !cm.is_cyclic();
  for (const auto& term : cm.status_sum) {
    const auto label = format_single_id(term.commitment);
    const auto* other = find(term.commitment);
    if (other == nullptr) {
      error(std::format("status_sum: commitment '{}' not found", label));
      continue;
    }
    if (!seen.insert(label).second) {
      error(std::format("status_sum: '{}' is listed twice", label));
    }
    const double coefficient = term.coefficient.value_or(1.0);
    if (!std::isfinite(coefficient) || coefficient <= 0.0) {
      error(
          std::format("status_sum: the coefficient of '{}' is {}; it must "
                      "be a number > 0",
                      label,
                      coefficient));
    }
    if (!other->status_sum.empty()) {
      error(
          std::format("status_sum: '{}' has a status_sum itself; list the "
                      "commitments of that sum",
                      label));
    }
    if (no_uc(*other)) {
      error(
          std::format("status_sum: '{}' can lose its status "
                      "(long_transition = no_uc)",
                      label));
    }
    // (a member has no initial status of its own)
    initial_known = initial_known && other->initial_status.has_value()
        && matches(term.commitment, other->uid, other->name);
    initial += coefficient * other->initial_status.value_or(0.0);
  }
  const double own = cm.initial_status.value_or(0.0);
  if (initial_known && std::abs(initial - own) > 0.5) {
    result.warnings.push_back(std::format(
        "Commitment uid={} '{}': initial_status is {} but the initial "
        "statuses of its status_sum add up to {}; the first block may count "
        "a start or a stop that does not happen",
        cm.uid,
        cm.name,
        own,
        initial));
  }

  if (cm.is_machine()
      && (cm.pmin || cm.ramp_up || cm.ramp_down || cm.startup_ramp
          || cm.shutdown_ramp || cm.initial_power || cm.wear_hour_cost
          || cm.wear_load_cost || cm.noload_fuel || cm.reserve_ramp_minutes
          || cm.uc_formulation.value_or("") == "power_based"
          || !cm.startup_trajectory.empty() || !cm.shutdown_trajectory.empty()))
  {
    error(
        "a machine commitment (status_sum without generator or members) has "
        "no output: pmin, ramp_up, ramp_down, startup_ramp, shutdown_ramp, "
        "initial_power, wear_hour_cost, wear_load_cost, noload_fuel, "
        "reserve_ramp_minutes, uc_formulation = power_based and trajectories "
        "are not valid; give them to the commitments of the sum");
  }
}

/// Output range of a provision (`output_min` / `output_max`): it is the
/// output of one generator in service, so another provider or a cold
/// (`offline`) reserve is an error, and so is a value below 0 or not
/// finite.  `output_min > output_max` and a range above the unit's pmax
/// are found by the bound check (validate_planning_bounds.cpp).
void check_reserve_output_ranges(ValidationResult& result, const System& sys)
{
  for (const auto& rp : sys.reserve_provision_array) {
    if (!rp.output_min.has_value() && !rp.output_max.has_value()) {
      continue;
    }
    if (rp.demand || rp.capacitor || rp.battery || !rp.generator) {
      result.errors.push_back(std::format(
          "ReserveProvision '{}': output_min / output_max are the output of a "
          "generator [MW]; they do not apply to a demand, capacitor or "
          "battery provider",
          rp.name));
    }
    if (rp.offline.value_or(false)) {
      result.errors.push_back(std::format(
          "ReserveProvision '{}': offline (cold) reserve is given while the "
          "unit is off, so output_min / output_max cannot hold",
          rp.name));
    }
    const std::array<std::pair<const OptTBRealFieldSched*, std::string_view>, 2>
        fields {{
            {&rp.output_min, "output_min"},
            {&rp.output_max, "output_max"},
        }};
    for (const auto& [field, fname] : fields) {
      check_opt_field_positive(result,
                               *field,
                               Positivity::non_negative,
                               "ReserveProvision",
                               rp.name,
                               fname);
    }
  }
}

/// `Commitment.prohibited_zones`: each zone 0 ≤ lower < upper, at most
/// `max_prohibited_zones`, on a generator target only (a demand, battery
/// or configuration commitment has no single generation column).
void check_commitment_prohibited_zones(ValidationResult& result,
                                       const Planning& planning)
{
  for (const auto& cm : planning.system.commitment_array) {
    if (cm.prohibited_zones.empty()) {
      continue;
    }
    if (!cm.targets_generator()) {
      result.errors.push_back(
          std::format("Commitment uid={} '{}': prohibited_zones apply to "
                      "generator commitments only (not demand, battery or "
                      "configuration targets)",
                      cm.uid,
                      cm.name));
    }
    if (cm.prohibited_zones.size() > max_prohibited_zones) {
      result.errors.push_back(
          std::format("Commitment uid={} '{}': {} prohibited_zones, at most "
                      "{} are supported",
                      cm.uid,
                      cm.name,
                      cm.prohibited_zones.size(),
                      max_prohibited_zones));
    }
    for (const auto& z : cm.prohibited_zones) {
      if (!std::isfinite(z.lower) || !std::isfinite(z.upper) || z.lower < 0.0
          || z.upper <= z.lower)
      {
        result.errors.push_back(
            std::format("Commitment uid={} '{}': prohibited zone [{}, {}] MW "
                        "must satisfy 0 <= lower < upper",
                        cm.uid,
                        cm.name,
                        z.lower,
                        z.upper));
      }
    }
  }
}

/// Commitment targets: exactly one of `generator`, `members`,
/// `demand`, `battery` (none: a machine, `status_sum`); `mode` only with
/// `battery`; one commitment per battery mode; generator-only fields rejected
/// on a demand / charge target; `model_options.battery_commitment_model` name.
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
    const int ntargets = static_cast<int>(cm.has_generator())
        + static_cast<int>(cm.demand.has_value())
        + static_cast<int>(cm.battery.has_value())
        + static_cast<int>(cm.is_configuration());
    if (!cm.status_sum.empty()) {
      check_commitment_status_sum(result, planning, cm, matches);
    }
    if (ntargets != 1 && !cm.is_machine()) {
      result.errors.push_back(std::format(
          "Commitment uid={} '{}': set exactly one of generator, members, "
          "demand or battery (got {}); only a commitment with status_sum "
          "can have none",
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
    if (cm.startup_cost_mode && *cm.startup_cost_mode != "configuration"
        && *cm.startup_cost_mode != "member")
    {
      result.errors.push_back(
          std::format("Commitment uid={} '{}': startup_cost_mode '{}' must "
                      "be 'configuration' or 'member'",
                      cm.uid,
                      cm.name,
                      *cm.startup_cost_mode));
    }
    if (cm.is_configuration()) {
      check_configuration_members(result, sys, cm, matches);
    } else if (cm.startup_cost_mode) {
      result.warnings.push_back(
          std::format("Commitment uid={} '{}': startup_cost_mode applies to "
                      "configuration commitments (members) only; ignored",
                      cm.uid,
                      cm.name));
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
    // Battery discharge mode (charge: above): an inverter steps its output
    // within a block, while the power trajectory (block energy = trapezoid
    // of the boundary powers) forbids a 0 -> full discharge step.  Battery
    // modes always use the energy-block rows (System::expand_batteries).
    if (cm.battery && !cm.is_charge_mode()
        && cm.uc_formulation.value_or("") == "power_based")
    {
      result.errors.push_back(std::format(
          "Commitment uid={} '{}': uc_formulation = power_based does not "
          "apply to battery commitments (battery modes always use the "
          "energy-block rows)",
          cm.uid,
          cm.name));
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
      // battery modes are always energy-block (System::expand_batteries)
      || (!c.demand && !c.battery && c.is_power_based(global_power_based));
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
    // A configuration member always gates its output by its share
    // (p_k <= Pmax_k*u_k): every member needs a finite Pmax.
    for (const auto& m : cm.members) {
      const auto gen =
          std::ranges::find_if(sys.generator_array,
                               [&](const Generator& g)
                               { return matches(m.generator, g.uid, g.name); });
      if (gen != sys.generator_array.end()
          && !commitment_generator_has_upper_bound(*gen))
      {
        result.errors.push_back(std::format(
            "Commitment uid={} '{}': member generator '{}' (uid {}) has no "
            "finite upper bound (set pmax or capacity); its share gate "
            "p <= Pmax*u needs it",
            cm.uid,
            cm.name,
            gen->name,
            gen->uid));
      }
    }
    if (cm.battery || cm.is_configuration() || cm.is_machine()
        || !commitment_uses_pmax(cm, global_pb))
    {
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
                                 std::span {sys.diesel_tank_array},
                                 DieselTank::class_name.full_name(),
                                 sd::diesel_tank);
  check_state_storage_activation(result,
                                 planning,
                                 std::span {sys.coal_stockpile_array},
                                 CoalStockpile::class_name.full_name(),
                                 sd::coal_stockpile);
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

/// `find_by_sid` with a table by uid and by name, for a check that looks
/// up many elements of one class.  Two equal ids give the first element.
template<typename Element>
class SidIndex
{
public:
  explicit SidIndex(const std::vector<Element>& elements)
  {
    m_by_uid_.reserve(elements.size());
    m_by_name_.reserve(elements.size());
    for (const auto& e : elements) {
      m_by_uid_.emplace(e.uid, &e);
      m_by_name_.emplace(std::string_view {e.name}, &e);
    }
  }

  [[nodiscard]] const Element* find(const SingleId& sid) const
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      const auto it = m_by_uid_.find(*u);
      return it == m_by_uid_.end() ? nullptr : it->second;
    }
    const auto it = m_by_name_.find(std::string_view {std::get<Name>(sid)});
    return it == m_by_name_.end() ? nullptr : it->second;
  }

private:
  std::unordered_map<Uid, const Element*> m_by_uid_ {};
  std::unordered_map<std::string_view, const Element*> m_by_name_ {};
};

/// Carrier generator links (diesel, fuel oil, coal, firewood;
/// an internal design note §3): per-link and per-unit rules that
/// keep one burn = one fuel draw = one fuel cost.
///
/// * a link `heat_rate`, when set, is > 0 (0 or negative would burn
///   without drawing, i.e. free fuel);
/// * route `efficiency` (diesel, fuel oil, coal) is in (0, 1];
/// * at most one link per (generator, carrier): with two, both draw the
///   full burn of the unit (fuel_schedule picks a carrier, not a link);
/// * a unit drawing gas from an `LngTerminal` / `GasTurbine` (those
///   ignore `fuel_schedule`) must not have a carrier link active in the
///   same stage: both would draw the full burn;
/// * warning when a linked generator also has a `Fuel` with a price:
///   the carrier fuel is paid on its supplies / routes, the plant would
///   pay it twice (same rule as LngTerminal / GasTurbine).
void check_carrier_links(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto nstages = planning.simulation.stage_array.size();

  struct LinkRef
  {
    std::string_view kind;
    const Name* name;
    const SingleId* generator;
    const OptReal* heat_rate;
    const OptActive* active;
    Carrier carrier;
  };
  std::vector<LinkRef> links;
  const auto collect = [&](const auto& arr, std::string_view kind, Carrier c)
  {
    for (const auto& l : arr) {
      links.push_back({
          .kind = kind,
          .name = &l.name,
          .generator = &l.generator,
          .heat_rate = &l.heat_rate,
          .active = &l.active,
          .carrier = c,
      });
    }
  };
  collect(
      sys.diesel_generator_link_array, "DieselGeneratorLink", Carrier::Diesel);
  collect(sys.fuel_oil_generator_link_array,
          "FuelOilGeneratorLink",
          Carrier::FuelOil);
  collect(sys.coal_generator_link_array, "CoalGeneratorLink", Carrier::Coal);
  collect(sys.firewood_generator_link_array,
          "FirewoodGeneratorLink",
          Carrier::Firewood);

  for (const auto& l : links) {
    if (const auto& hr = *l.heat_rate; hr && !(*hr > 0.0)) {
      result.errors.push_back(std::format(
          "{} '{}': heat_rate must be > 0 (got {}); unset it to draw along "
          "the generator's own fuel curve",
          l.kind,
          *l.name,
          *hr));
    }
  }

  const auto check_eff = [&](const auto& arr, std::string_view kind)
  {
    for (const auto& r : arr) {
      for (const double e : inline_values(r.efficiency)) {
        // Negated form on purpose: a NaN efficiency fails it too.
        // NOLINTNEXTLINE(readability-simplify-boolean-expr)
        if (!(e > 0.0 && e <= 1.0)) {
          result.errors.push_back(
              std::format("{} '{}': efficiency must be in (0, 1] (got {})",
                          kind,
                          r.name,
                          e));
          break;
        }
      }
    }
  };
  check_eff(sys.diesel_route_array, "DieselRoute");
  check_eff(sys.fuel_oil_route_array, "FuelOilRoute");
  check_eff(sys.coal_route_array, "CoalRoute");

  // Activity overlap of two elements: a stage where both are active.
  // Undecidable stages (file schedules) do not count.
  const auto overlap = [&](const OptActive& a,
                           const OptActive& b) -> std::optional<std::size_t>
  {
    for (std::size_t i = 0; i < std::max<std::size_t>(nstages, 1); ++i) {
      if (active_at(a, i).value_or(false) && active_at(b, i).value_or(false)) {
        return i;
      }
    }
    return std::nullopt;
  };

  for (const auto& g : sys.generator_array) {
    const auto mine = [&](const SingleId& ref)
    { return ref == SingleId {g.uid} || ref == SingleId {g.name}; };

    std::vector<const LinkRef*> own;
    for (const auto& l : links) {
      if (mine(*l.generator)) {
        own.push_back(&l);
      }
    }
    if (own.empty()) {
      continue;
    }

    // One link per carrier.
    for (std::size_t i = 0; i < own.size(); ++i) {
      for (std::size_t j = i + 1; j < own.size(); ++j) {
        if (own[i]->carrier == own[j]->carrier) {
          result.errors.push_back(std::format(
              "Generator '{}': two {} links ({} '{}' and '{}'): each draws "
              "the full burn of the unit; keep one link per carrier",
              g.name,
              to_string(own[i]->carrier),
              own[i]->kind,
              *own[i]->name,
              *own[j]->name));
        }
      }
    }

    // Cross-family: LNG terminal / gas turbine draw beside a carrier link.
    const auto cross =
        [&](std::string_view gkind, const Name& gname, const OptActive& gactive)
    {
      for (const auto* l : own) {
        if (const auto i = overlap(gactive, *l->active)) {
          result.errors.push_back(std::format(
              "Generator '{}': {} '{}' and {} '{}' are both active in stage "
              "index {}: the {} draw ignores fuel_schedule, so both would "
              "draw the full burn; make their `active` schedules disjoint "
              "or model one generator per fuel",
              g.name,
              gkind,
              gname,
              l->kind,
              *l->name,
              *i,
              gkind));
        }
      }
    };
    for (const auto& t : sys.lng_terminal_array) {
      if (std::ranges::any_of(
              t.generators, [&](const auto& gl) { return mine(gl.generator); }))
      {
        cross("LngTerminal", t.name, t.active);
      }
    }
    for (const auto& gt : sys.gas_turbine_array) {
      if (mine(gt.generator)) {
        cross("GasTurbine", gt.name, gt.active);
      }
    }

    // Double fuel cost.  A carrier link pays the fuel of the burn on its
    // supplies / routes (node dual); a priced `Fuel` on the unit adds
    // `price · heat_rate` to its dispatch cost, i.e. the same fuel twice.
    // Every block of a linked unit draws through a link (each scheduled
    // carrier is a link's; an inactive link pins the unit to 0), so the
    // Fuel price is always a second charge: an error, for
    // `Generator.fuel` and for every fuel named by `fuel_per_block`.
    std::vector<std::pair<const Fuel*, std::string_view>> priced;
    const auto note_priced = [&](const SingleId& ref, std::string_view via)
    {
      if (const auto* f = find_by_sid(sys.fuel_array, ref); f != nullptr
          && nonzero_sched(f->price)
          && std::ranges::none_of(priced,
                                  [f](const auto& p) { return p.first == f; }))
      {
        priced.emplace_back(f, via);
      }
    };
    if (const auto& fuel = g.fuel; fuel.has_value()) {
      note_priced(fuel.value_or(SingleId {}), "fuel");
    }
    if (const auto& fpb = g.fuel_per_block; fpb.has_value()) {
      if (const auto* u = std::get_if<Uid>(&*fpb)) {
        if (*u != Uid {0}) {
          note_priced(SingleId {*u}, "fuel_per_block");
        }
      } else if (const auto* v =
                     std::get_if<std::vector<std::vector<Uid>>>(&*fpb))
      {
        for (const auto& row : *v) {
          for (const auto u2 : row) {
            if (u2 != Uid {0}) {
              note_priced(SingleId {u2}, "fuel_per_block");
            }
          }
        }
      } else {
        result.warnings.push_back(std::format(
            "{} '{}': linked generator '{}' has a file-backed "
            "fuel_per_block: a priced Fuel there is paid a second time on "
            "top of the {} supplies / routes; keep the link's fuels "
            "unpriced",
            own.front()->kind,
            *own.front()->name,
            g.name,
            to_string(own.front()->carrier)));
      }
    }
    for (const auto& [f, via] : priced) {
      result.errors.push_back(std::format(
          "{} '{}': linked generator '{}' has Fuel '{}' ({}) with a price: "
          "the {} is paid on its supplies / routes (node dual), so the "
          "plant would pay its fuel twice; drop Fuel.price (gcost = "
          "non-fuel VOM) and keep the emission factors on the link's "
          "`fuel`",
          own.front()->kind,
          *own.front()->name,
          g.name,
          f->name,
          via,
          to_string(own.front()->carrier)));
    }
  }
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
    const auto method = planning.options.method.value_or(
        DefaultRef<MethodType> {"planning", "method"});
    if (method != MethodType::monolithic) {
      result.errors.emplace_back(
          "contingency_mode is supported on method = 'monolithic' only "
          "(the SDDP / cascade row pool is not implemented yet); set "
          "contingency_mode = 'off' or method = 'monolithic'");
    }
    if (planning.options.model_options.use_single_bus.value_or(
            DefaultRef<Bool> {"model", "use-single-bus"}))
    {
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
    if (c.lines.empty() && c.generators.empty()) {
      result.errors.push_back(std::format(
          "Contingency '{}': 'lines' is empty (give the branches or "
          "generators that trip together)",
          c.name));
    }
    for (const auto& sid : c.generators) {
      if (find_by_sid(sys.generator_array, sid) == nullptr) {
        result.errors.push_back(
            std::format("Contingency '{}': unknown generator {}",
                        c.name,
                        std::holds_alternative<Uid>(sid)
                            ? std::format("uid {}", std::get<Uid>(sid))
                            : std::format("'{}'", std::get<Name>(sid))));
      }
    }
    if (!c.generators.empty() && cfg
        && cfg->mode == ContingencyMode::preventive)
    {
      result.errors.push_back(std::format(
          "Contingency '{}': generator contingencies ('generators') are "
          "not supported in 'preventive' mode; use 'corrective' or 'report'",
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

/// Fuel groups: at least one fuel, known fuels without repetition, one
/// finite positive coefficient per fuel (or none).
void check_fuel_groups(ValidationResult& result, const System& sys)
{
  for (const auto& group : sys.fuel_group_array) {
    const auto fail = [&](std::string_view msg)
    {
      result.errors.push_back(std::format(
          "FuelGroup '{}' (uid {}): {}", group.name, group.uid, msg));
    };
    if (group.fuels.empty()) {
      fail("'fuels' is empty (give the fuels that share the cap)");
    }
    if (!group.coefficients.empty()
        && group.coefficients.size() != group.fuels.size())
    {
      fail(
          std::format("{} coefficients for {} fuels (give one per fuel, or "
                      "none for 1 each)",
                      group.coefficients.size(),
                      group.fuels.size()));
    }
    for (const double c : group.coefficients) {
      if (!std::isfinite(c) || c <= 0.0) {
        fail(
            std::format("coefficient {:g} [group unit per fuel unit] must be "
                        "finite and > 0",
                        c));
      }
    }
    std::set<Uid> seen;
    for (const auto& sid : group.fuels) {
      const auto* fuel = find_by_sid(sys.fuel_array, sid);
      if (fuel == nullptr) {
        fail(std::format("unknown fuel {}",
                         std::holds_alternative<Uid>(sid)
                             ? std::format("uid {}", std::get<Uid>(sid))
                             : std::format("'{}'", std::get<Name>(sid))));
      } else if (!seen.insert(fuel->uid).second) {
        fail(std::format("fuel '{}' is given twice", fuel->name));
      }
    }
  }
}

/// Flowgates: at least one line, known lines without repetition, one
/// finite nonzero coefficient per line (or none), finite limits.
void check_flowgates(ValidationResult& result, const System& sys)
{
  for (const auto& fg : sys.flowgate_array) {
    const auto fail = [&](std::string_view msg)
    {
      result.errors.push_back(
          std::format("Flowgate '{}' (uid {}): {}", fg.name, fg.uid, msg));
    };
    if (fg.lines.empty()) {
      fail("'lines' is empty (give the lines whose flows are added)");
    }
    if (!fg.coefficients.empty() && fg.coefficients.size() != fg.lines.size()) {
      fail(
          std::format("{} coefficients for {} lines (give one per line, or "
                      "none for 1 each)",
                      fg.coefficients.size(),
                      fg.lines.size()));
    }
    for (const double c : fg.coefficients) {
      if (!std::isfinite(c) || c == 0.0) {
        fail(std::format("coefficient {:g} must be finite and not 0", c));
      }
    }
    std::set<Uid> seen;
    for (const auto& sid : fg.lines) {
      const auto* line = find_by_sid(sys.line_array, sid);
      if (line == nullptr) {
        fail(std::format("unknown line {}",
                         std::holds_alternative<Uid>(sid)
                             ? std::format("uid {}", std::get<Uid>(sid))
                             : std::format("'{}'", std::get<Name>(sid))));
      } else if (!seen.insert(line->uid).second) {
        fail(std::format("line '{}' is given twice", line->name));
      }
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

  // Generator of every coupler: one table for the whole check.
  const SidIndex<Generator> generators {sys.generator_array};

  // generator → turbines feeding it (two turbines on one generator).
  // Keyed by array index so the report order is deterministic.
  std::map<std::size_t, std::vector<const Turbine*>> gen_turb;
  for (const auto& t : sys.turbine_array) {
    const auto cls = Turbine::class_name.full_name();
    const auto* gen = generators.find(t.generator);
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
               generators.find(gt.generator),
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
               generators.find(cv.generator),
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
    const auto* gen = generators.find(cm.generator);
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
      if (generators.find(t.generator) == gen) {
        report(Turbine::class_name.full_name(), t.uid, t.name, t.active);
      }
    }
    for (const auto& gt : sys.gas_turbine_array) {
      if (generators.find(gt.generator) == gen) {
        report(GasTurbine::class_name.full_name(), gt.uid, gt.name, gt.active);
      }
    }
    for (const auto& cv : sys.converter_array) {
      if (generators.find(cv.generator) == gen) {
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
    // battery modes are always energy-block (System::expand_batteries)
    if (cm.battery || !cm.is_power_based(global_pb)) {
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
/// (`inherit_cuts_lb_failed`, #1100) and the demand loss estimate.
void check_cascade_transitions(ValidationResult& result,
                               const Planning& planning)
{
  for (const auto& [i, level] :
       gtopt::compat::enumerate(planning.options.cascade_options.level_array))
  {
    if (!level.transition) {
      continue;
    }
    if (const auto& mode = level.transition->demand_loss_estimate;
        mode && !enum_from_name<DemandLossEstimateMode>(*mode))
    {
      result.errors.push_back(std::format(
          "cascade_options.level_array[{}].transition.demand_loss_estimate "
          "'{}' must be 'none' or 'previous_level'",
          i,
          *mode));
    }
    if (const auto scale = level.transition->demand_loss_scale;
        scale && (!std::isfinite(*scale) || *scale < 0.0))
    {
      result.errors.push_back(std::format(
          "cascade_options.level_array[{}].transition.demand_loss_scale {} "
          "must be finite and >= 0",
          i,
          *scale));
    }
    if (!level.transition->inherit_cuts_lb_failed) {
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
      && planning.options.method.value_or(
             DefaultRef<MethodType> {"planning", "method"})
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

/// Pricing nodes (pure metadata, no LP effect).  An unset
/// `Bus.pricing_node` means true: in a PLP / PLEXOS case every bus is a
/// pricing node; only an explicit `false` marks a bus that is not.
/// Every element `pricing_node` must name an existing bus (error); a
/// target bus with an explicit `pricing_node = false` is a warning, and so
/// is a `pricing_node_key` set on such a bus.  Two buses may share a key:
/// a model splits one billing bar into sections (`_BP1`, `_BP2`, ...).
void check_pricing_nodes(ValidationResult& result, const System& sys)
{
  std::unordered_map<Uid, const Bus*> by_uid;
  std::unordered_map<std::string_view, const Bus*> by_name;
  by_uid.reserve(sys.bus_array.size());
  by_name.reserve(sys.bus_array.size());
  for (const auto& bus : sys.bus_array) {
    by_uid.emplace(bus.uid, &bus);
    by_name.emplace(std::string_view {bus.name}, &bus);
    if (!bus.pricing_node_key) {
      continue;
    }
    if (!bus.pricing_node.value_or(true)) {
      result.warnings.push_back(std::format(
          "Bus '{}' (uid {}): pricing_node_key '{}' is set but the bus has "
          "pricing_node = false",
          bus.name,
          bus.uid,
          *bus.pricing_node_key));
    }
  }

  const auto find_bus = [&](const SingleId& sid) -> const Bus*
  {
    if (const auto* u = std::get_if<Uid>(&sid)) {
      const auto it = by_uid.find(*u);
      return it == by_uid.end() ? nullptr : it->second;
    }
    const auto it = by_name.find(std::string_view {std::get<Name>(sid)});
    return it == by_name.end() ? nullptr : it->second;
  };

  const auto check = [&](std::string_view cls, const auto& elem)
  {
    if (!elem.pricing_node) {
      return;
    }
    const auto* bus = find_bus(*elem.pricing_node);
    if (bus == nullptr) {
      result.errors.push_back(
          std::format("{} '{}' (uid {}): pricing_node {} is not a bus",
                      cls,
                      elem.name,
                      elem.uid,
                      format_single_id(*elem.pricing_node)));
      return;
    }
    if (!bus->pricing_node.value_or(true)) {
      result.warnings.push_back(
          std::format("{} '{}' (uid {}): pricing_node bus '{}' (uid {}) has "
                      "pricing_node = false (not a pricing node)",
                      cls,
                      elem.name,
                      elem.uid,
                      bus->name,
                      bus->uid));
    }
  };
  for (const auto& e : sys.generator_array) {
    check("Generator", e);
  }
  for (const auto& e : sys.demand_array) {
    check("Demand", e);
  }
  for (const auto& e : sys.battery_array) {
    check("Battery", e);
  }
  for (const auto& e : sys.datacenter_array) {
    check("DataCenter", e);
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
  const bool economic = mopts.datacenter_priority
      ? *mopts.datacenter_priority == "economic"
      : PlanningOptionsLP::default_datacenter_priority.value()
          == DataCenterPriority::economic;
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
/// OperatingMap (stages 1 and 6): host, units, axis sources, formulation and
/// extrapolate names, flow references, value names, inline point shape
/// and the AMPL references.  The table itself (monotone grids, domain,
/// duplicates) is checked when `System::expand_operating_maps` builds
/// it; this pass is the cheap static part, so `--check` reports it
/// without building.
void check_operating_maps(ValidationResult& result, const Planning& planning)
{
  const auto& sys = planning.system;
  const auto& override_mode = planning.options.model_options.operating_map_mode;
  if (override_mode && !enum_from_name<MapFormulation>(*override_mode)) {
    result.errors.push_back(
        std::format("model_options.operating_map_mode '{}' is not a map "
                    "formulation",
                    *override_mode));
  }
  for (const auto& map : sys.operating_map_array) {
    const auto err = [&](std::string msg)
    {
      result.errors.push_back(std::format(
          "OperatingMap '{}' (uid {}): {}", map.name, map.uid, msg));
    };
    const auto host =
        std::ranges::find_if(sys.carrier_process_array,
                             [&](const CarrierProcess& p)
                             {
                               return std::holds_alternative<Uid>(map.host)
                                   ? p.uid == std::get<Uid>(map.host)
                                   : p.name == std::get<Name>(map.host);
                             });
    const auto host_class = enum_from_name<MapHostClass>(
        map.host_class.value_or(Name {"carrier_process"}));
    const bool hydro = host_class && is_hydro_host(*host_class);
    const auto names_host = [&](const auto& unit)
    {
      return std::holds_alternative<Uid>(map.host)
          ? unit.uid == std::get<Uid>(map.host)
          : unit.name == std::get<Name>(map.host);
    };
    if (!host_class) {
      err(
          std::format("host_class '{}' is not carrier_process, turbine or "
                      "pump",
                      map.host_class.value_or(Name {})));
    } else if (*host_class == MapHostClass::turbine) {
      if (std::ranges::none_of(sys.turbine_array, names_host)) {
        err("host is not a Turbine (uid or name)");
      }
    } else if (*host_class == MapHostClass::pump) {
      if (std::ranges::none_of(sys.pump_array, names_host)) {
        err("host is not a Pump (uid or name)");
      }
    } else if (host == sys.carrier_process_array.end()) {
      err("host is not a CarrierProcess (uid or name)");
    }
    if (hydro) {
      // One attribute axis (reservoir volume), at most one load axis
      // (unit flow), one binding on the host's factor.
      std::size_t attribute = 0;
      std::size_t load = 0;
      for (const auto& a : map.axes) {
        const auto src =
            enum_from_name<MapAxisSource>(a.source.value_or(Name {"schedule"}));
        if (src == MapAxisSource::attribute) {
          ++attribute;
          if (a.ref && !parse_reservoir_axis_ref(*a.ref)) {
            err(
                std::format("axis '{}': ref '{}' is not "
                            "`reservoir(\"NAME\").vavg` or "
                            "`reservoir(UID).vavg`",
                            a.name,
                            *a.ref));
          }
        } else if (src == MapAxisSource::load) {
          ++load;
        } else {
          err(
              std::format("axis '{}': a {} map takes one `attribute` axis "
                          "(reservoir volume) and optionally one `load` "
                          "axis (unit flow)",
                          a.name,
                          map.host_class.value_or(Name {})));
        }
      }
      if (attribute != 1 || load > 1) {
        err(
            std::format("a {} map needs one `attribute` axis and at most "
                        "one `load` axis ({} and {} given)",
                        map.host_class.value_or(Name {}),
                        attribute,
                        load));
      }
      const std::string_view factor = *host_class == MapHostClass::pump
          ? std::string_view {"pump_factor"}
          : std::string_view {"production_factor"};
      if (map.flows.size() != 1 || map.flows.front().flow != factor) {
        err(std::format("a {} map binds exactly one flow, `{}`",
                        map.host_class.value_or(Name {}),
                        factor));
      }
    }
    if (map.axes.empty() || map.axes.size() > operating_map_max_axes) {
      err(std::format("{} axes (expected 1 to {})",
                      map.axes.size(),
                      operating_map_max_axes));
    }
    for (const auto& a : map.axes) {
      if (!a.unit || a.unit->empty()) {
        err(std::format("axis '{}' has no unit", a.name));
      }
      if (a.source && !enum_from_name<MapAxisSource>(*a.source)) {
        err(
            std::format("axis '{}': source '{}' is not schedule, choice, "
                        "load, node_quality or attribute",
                        a.name,
                        *a.source));
      }
      if (a.grid && !ampl_ref_name(*a.grid, "set:")) {
        err(std::format(
            "axis '{}': grid '{}' is not `set:NAME`", a.name, *a.grid));
      }
    }
    if (map.values.empty()) {
      err("no value columns");
    }
    for (const auto& v : map.values) {
      if (!v.unit || v.unit->empty()) {
        err(std::format("value '{}' has no unit", v.name));
      }
      if (v.param && !ampl_ref_name(*v.param, "param:")) {
        err(std::format(
            "value '{}': param '{}' is not `param:NAME`", v.name, *v.param));
      }
    }
    const auto width = map.axes.size() + map.values.size();
    for (const auto& [k, row] : enumerate(map.points)) {
      if (row.size() != width) {
        err(std::format("point {} has {} entries, expected {} (ragged table)",
                        k + 1,
                        row.size(),
                        width));
        break;
      }
    }
    if (map.flows.size() > operating_map_max_flows) {
      err(std::format("{} flow bindings (at most {})",
                      map.flows.size(),
                      operating_map_max_flows));
    }
    for (const auto& f : map.flows) {
      // (a hydro binding name was checked above)
      const auto ref = parse_map_flow_ref(f.flow);
      if (!hydro && !ref) {
        err(std::format("flow '{}' is not `inputs[i]` or `outputs[i]`",
                        f.flow));
      } else if (!hydro && ref && host != sys.carrier_process_array.end()
                 && ref->index
                     >= (ref->output ? host->outputs : host->inputs).size())
      {
        err(std::format("flow '{}' is not a flow of the host", f.flow));
      }
      if (std::ranges::find(map.values, f.value, &MapValue::name)
          == map.values.end())
      {
        err(std::format(
            "flow '{}' binds the unknown value '{}'", f.flow, f.value));
      }
    }
    if (map.capacity_value
        && std::ranges::find(map.values, *map.capacity_value, &MapValue::name)
            == map.values.end())
    {
      err(std::format("capacity_value '{}' is not a value column",
                      *map.capacity_value));
    }
    if (map.extrapolate && !enum_from_name<MapExtrapolate>(*map.extrapolate)) {
      err(std::format("extrapolate '{}' is not error or clamp",
                      *map.extrapolate));
    }
    if (map.formulation) {
      const auto f = enum_from_name<MapFormulation>(*map.formulation);
      if (!f) {
        err(std::format("formulation '{}' is unknown", *map.formulation));
      } else if (!map_formulation_available(
                     *f, host_class.value_or(MapHostClass::carrier_process)))
      {
        err(
            std::format("formulation '{}' is not available yet on a {} host "
                        "(carrier_process: fixed, indexed, modes; turbine: "
                        "fixed, iterative, taylor; pump: fixed, iterative)",
                        *map.formulation,
                        map.host_class.value_or(Name {"carrier_process"})));
      }
    }
  }
}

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
      case Carrier::Diesel:
        return names_node(sys.diesel_node_array, sid);
      case Carrier::FuelOil:
        return names_node(sys.fuel_oil_node_array, sid);
      case Carrier::Coal:
        return names_node(sys.coal_node_array, sid);
      case Carrier::Firewood:
        return names_node(sys.firewood_node_array, sid);
      case Carrier::Lpg:
        return names_node(sys.lpg_node_array, sid);
      case Carrier::Kerosene:
        return names_node(sys.kerosene_node_array, sid);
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
  const int max_modes =
      std::clamp(planning.options.model_options.process_max_modes.value_or(
                     PlanningOptionsLP::default_process_max_modes),
                 1,
                 CarrierProcess::max_modes);
  for (const auto& proc : sys.carrier_process_array) {
    // A process hosting an OperatingMap may have one mode per map point.
    const bool hosted = std::ranges::any_of(
        sys.operating_map_array,
        [&](const OperatingMap& map)
        { return map_hosts_process(map, proc.uid, proc.name); });
    const int mode_limit = hosted ? CarrierProcess::max_modes : max_modes;
    const auto mode_ok = [&](const ProcessFlow& f)
    { return f.mode_in_range() && f.mode_or_default() <= mode_limit; };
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
        if (!mode_ok(f)) {
          result.errors.push_back(std::format(
              "CarrierProcess '{}' (uid {}): {} mode {} on node '{}' out "
              "of range [1, {}] (model_options.process_max_modes)",
              proc.name,
              proc.uid,
              side,
              f.mode_or_default(),
              sid_str(f.node),
              mode_limit));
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
      std::vector<bool> used(static_cast<std::size_t>(mode_limit), false);
      std::size_t modes = 1;
      for (const auto* flows : {&proc.inputs, &proc.outputs}) {
        for (const auto& f : *flows) {
          if (mode_ok(f)) {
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

/// Minimum up times by start type (`hot_ / warm_ / cold_min_up_time`) of
/// one commitment: valid hours, ordered type thresholds, a known
/// `initial_start_type`; @p transitions = the planning's
/// `transition_integrality`.
void check_min_up_by_type(ValidationResult& result,
                          const Commitment& cm,
                          const OptName& transitions)
{
  const auto error = [&](std::string_view field, std::string_view what)
  {
    result.add_error(
        std::format(
            "Commitment uid={} '{}': {} {}", cm.uid, cm.name, field, what),
        DiagnosticMeta {
            .rule = "min_up_time_by_start_type",
            .element_class = "Commitment",
            .uid = std::format("{}", cm.uid),
            .name = cm.name,
            .field = std::string {field},
        });
  };
  const auto warn = [&](std::string_view field, std::string_view what)
  {
    result.add_warning(
        std::format(
            "Commitment uid={} '{}': {} {}", cm.uid, cm.name, field, what),
        DiagnosticMeta {
            .rule = "min_up_time_by_start_type",
            .element_class = "Commitment",
            .uid = std::format("{}", cm.uid),
            .name = cm.name,
            .field = std::string {field},
        });
  };
  if (const auto& type = cm.initial_start_type;
      type && *type != "hot" && *type != "warm" && *type != "cold")
  {
    error("initial_start_type",
          std::format("'{}' must be 'hot', 'warm' or 'cold'", *type));
  }
  if (!cm.has_min_up_by_type()) {
    if (cm.initial_start_type) {
      warn("initial_start_type",
           "is used only with hot_ / warm_ / cold_min_up_time; ignored");
    }
    return;
  }
  const auto bad_hours = [](const OptReal& h)
  { return h.has_value() && (!std::isfinite(*h) || *h < 0.0); };
  for (const auto& [field, hours] :
       {std::pair {"hot_min_up_time", cm.hot_min_up_time},
        std::pair {"warm_min_up_time", cm.warm_min_up_time},
        std::pair {"cold_min_up_time", cm.cold_min_up_time},
        std::pair {"hot_start_time", cm.hot_start_time},
        std::pair {"cold_start_time", cm.cold_start_time}})
  {
    if (bad_hours(hours)) {
      error(field,
            std::format("= {} must be a finite number of hours >= 0",
                        hours.value_or(0.0)));
    }
  }
  if (!cm.hot_start_time || !cm.cold_start_time) {
    error("hot_min_up_time / warm_min_up_time / cold_min_up_time",
          "need hot_start_time and cold_start_time: these hours offline "
          "define the type of a start (hot < hot_start_time <= warm < "
          "cold_start_time <= cold)");
  } else if (*cm.cold_start_time < *cm.hot_start_time) {
    error("cold_start_time",
          std::format("= {} h must be >= hot_start_time = {} h",
                      *cm.cold_start_time,
                      *cm.hot_start_time));
  }
  if ((cm.transition_integrality ? cm.transition_integrality : transitions)
          .value_or("auto")
      == "continuous")
  {
    warn("transition_integrality",
         "'continuous' does not apply with hot_ / warm_ / cold_min_up_time: "
         "startup / shutdown stay binary, or the start type would not be "
         "exact");
  }
  // Unknown type of the start before the horizon: the longest time.
  if (!cm.initial_start_type && !cm.is_cyclic() && cm.initial_hours
      && cm.initial_status.value_or(0.0) >= 0.5)
  {
    const double served = std::abs(*cm.initial_hours);
    const double longest = cm.longest_min_up_time().value_or(0.0);
    double shortest = longest;
    for (const auto& t : cm.min_up_times()) {
      shortest = std::min(shortest, t.value_or(0.0));
    }
    if (served < longest && shortest < longest) {
      warn("initial_start_type",
           std::format("is not given for a unit online for {} h at the "
                       "start: the longest minimum up time ({} h) is kept; "
                       "set 'hot', 'warm' or 'cold'",
                       served,
                       longest));
    }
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
    if (stg.start_date && !parse_iso_date(*stg.start_date)) {
      result.errors.push_back(
          std::format("Stage uid={}: start_date '{}' is not a date "
                      "\"YYYY-MM-DD\"",
                      stg.uid,
                      *stg.start_date));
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
    check_reserve_ramp_minutes(result, planning, cm);
    check_min_up_by_type(
        result, cm, planning.options.model_options.transition_integrality);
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
            || cm.ini_hours_up || cm.ini_hours_down || cm.initial_start_type))
    {
      result.warnings.push_back(
          std::format("Commitment '{}': cycle 'stage' ignores "
                      "initial_status / initial_hours / initial_power (the "
                      "first period wraps to the last)",
                      cm.name));
    }
  }
  // `initial_hours` = hours already in `initial_status` (non-negative).
  // The former signed convention (negative = hours down) is read as its
  // magnitude; one summary warning for the whole case.
  std::vector<std::string_view> negative_hours;
  for (const auto& cm : planning.system.commitment_array) {
    if (cm.initial_hours.value_or(0.0) < 0.0) {
      negative_hours.push_back(cm.name);
    }
  }
  if (!negative_hours.empty()) {
    constexpr std::size_t shown = 5;
    std::string names;
    for (std::size_t i = 0; i < std::min(shown, negative_hours.size()); ++i) {
      names += std::format("{}'{}'", i == 0 ? "" : ", ", negative_hours[i]);
    }
    result.warnings.push_back(std::format(
        "{} Commitment(s) with negative initial_hours ({}{}): read as the "
        "hours already spent in initial_status (|initial_hours|); write "
        "the non-negative hours ON (initial_status 1) or OFF "
        "(initial_status 0)",
        negative_hours.size(),
        names,
        negative_hours.size() > shown ? ", ..." : ""));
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

  // internal #1214: a LineCommitment has no cross-stage coupling (unlike
  // Commitment with `commitment_cross_stage`): every chronological stage
  // restarts the breaker from `initial_status` (open when unset), and its
  // start / stop costs, min up / down windows, start tiers and start
  // counts are cut at the stage boundary.  Say so when that matters: a
  // non-cyclic row with time-coupled data on a horizon of several
  // chronological stages.
  const auto chrono_stages = std::ranges::count_if(
      planning.simulation.stage_array,
      [](const Stage& st) { return st.chronological.value_or(false); });
  if (chrono_stages > 1) {
    for (const auto& lc : planning.system.line_commitment_array) {
      const bool coupled = lc.startup_cost.value_or(0.0) != 0.0
          || lc.shutdown_cost.value_or(0.0) != 0.0
          || lc.min_up_time.value_or(0.0) > 0.0
          || lc.min_down_time.value_or(0.0) > 0.0 || lc.max_starts.has_value()
          || lc.min_starts.has_value() || lc.has_startup_tiers();
      if (!lc.is_cyclic() && !lc.must_run.value_or(false) && coupled) {
        result.warnings.push_back(std::format(
            "LineCommitment '{}': the breaker state is not carried across "
            "stages: each of the {} chronological stages restarts from "
            "initial_status (open when unset) and its start / stop costs, "
            "min up / down times, start tiers and start counts are cut at "
            "the stage boundary.  Model the switching horizon as one "
            "stage, or use cycle = 'stage' for typical periods",
            lc.name,
            chrono_stages));
      }
    }
  }

  // Method gate for OTS.  OTS introduces per-line binary u_l decisions
  // that make Benders cuts unsound on SDDP / cascade subproblems
  // (cost-to-go nonconvexity — see issue body §"Why monolithic only,
  // not SDDP" + Zou-Ahmed-Sun 2019).  Reject upfront so the
  // misconfiguration surfaces at JSON load time rather than failing
  // mid-SDDP with an opaque error.  A future SDDiP-style relaxation
  // (Lagrangian cuts) would lift this restriction.
  const auto method = planning.options.method.value_or(
      DefaultRef<MethodType> {"planning", "method"});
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

/// Candidate lines under the plain KVL equality: with Kirchhoff active
/// and `model_options.candidate_line_kvl_disjunctive` UNSET (the default
/// `false` taken without choosing it; an explicit `false` is deliberate
/// and stays silent),
/// an UNBUILT candidate line (expandable, `expcap·expmod > 0` in some
/// stage, no installed `capacity` in some stage) keeps
/// `θ_b − θ_a = −φ` with zero flow: a zero-impedance angle tie between
/// its end buses that also blocks the flow of an existing circuit in
/// parallel with it.  One warning per run naming the first lines; no
/// behaviour change.  Only statically known values decide: a line whose
/// `capacity`, `expcap` or `expmod` comes from a file is not reported.
/// Switchable lines (`switchable`, LineCommitment) and DC links (no
/// reactance) are not candidates of the voltage law.
void check_candidate_line_kvl(ValidationResult& result,
                              const Planning& planning)
{
  const PlanningOptionsLP opts(planning.options);
  const auto& sys = planning.system;
  if (opts.use_single_bus() || !opts.use_kirchhoff()
      || planning.options.model_options.candidate_line_kvl_disjunctive
             .has_value()
      || sys.line_array.empty())
  {
    return;
  }

  // Statically known per-stage values (scalar, inline vector); empty
  // for an unset or file-backed field.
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
  const auto is_file = [](const OptTRealFieldSched& f)
  { return f.has_value() && std::holds_alternative<FileSched>(*f); };
  const auto at = [](const std::vector<double>& v, std::size_t t)
  { return v[std::min(t, v.size() - 1)]; };

  std::unordered_set<Uid> switched_uids;
  std::unordered_set<std::string_view> switched_names;
  for (const auto& lc : sys.line_commitment_array) {
    if (const auto* uid = std::get_if<Uid>(&lc.line)) {
      switched_uids.insert(*uid);
    } else {
      switched_names.insert(std::string_view {std::get<Name>(lc.line)});
    }
  }

  const auto n_stages =
      std::max<std::size_t>(planning.simulation.stage_array.size(), 1);
  constexpr std::size_t kMaxNamed = 5;
  std::size_t count = 0;
  std::string named;
  for (const auto& line : sys.line_array) {
    if (!line.reactance.has_value() || line.switchable.value_or(false)
        || switched_uids.contains(line.uid)
        || switched_names.contains(std::string_view {line.name})
        || is_file(line.capacity) || is_file(line.expcap)
        || is_file(line.expmod))
    {
      continue;
    }
    if (line.active.has_value()) {
      if (const auto* a = std::get_if<IntBool>(&*line.active);
          a != nullptr && *a == 0)
      {
        continue;
      }
    }
    const auto expcap = values(line.expcap);
    const auto expmod = values(line.expmod);
    const auto cap = values(line.capacity);
    if (expcap.empty() || expmod.empty()) {
      continue;
    }
    bool expandable = false;
    bool unbuilt = cap.empty();  // unset capacity: base 0 when expandable
    for (std::size_t t = 0; t < n_stages; ++t) {
      expandable = expandable || at(expcap, t) * at(expmod, t) > 0.0;
      unbuilt = unbuilt || at(cap, t) <= 0.0;
    }
    if (!expandable || !unbuilt) {
      continue;
    }
    if (count++ < kMaxNamed) {
      named += std::format("{}'{}'", named.empty() ? "" : ", ", line.name);
    }
  }
  if (count == 0) {
    return;
  }
  result.warnings.push_back(std::format(
      "model_options.candidate_line_kvl_disjunctive is unset (default "
      "false) with Kirchhoff on: {} candidate line(s) (expandable, no "
      "installed capacity in some "
      "stage) keep the plain KVL equality: {}{}.  An unbuilt candidate "
      "carries no flow yet still ties the angles of its end buses, which "
      "also blocks the flow of any existing circuit in parallel with it; "
      "set model_options.candidate_line_kvl_disjunctive = true for the "
      "disjunctive (big-M) KVL of candidate lines, or false to keep the "
      "plain equality on purpose (silences this warning)",
      count,
      named,
      count > kMaxNamed ? std::format(", ... ({} more)", count - kMaxNamed)
                        : std::string {}));
}

/// internal #1214: under SDDP / cascade water travel times apply only to
/// periodic stages (`Stage.periodic`, typical day / week; option
/// `model_options.periodic_water_travel`, default off), wrapped around the
/// period without state.  The links of non-periodic (load-duration)
/// stages stay instantaneous: a documented no-op, said by one INFO line
/// at the LP build.  Warn only when the option has no effect at all: no
/// block-sampled periodic stage, or the periodic wrap switched off.
void check_water_travel_method(ValidationResult& result,
                               const Planning& planning)
{
  const auto& sys = planning.system;
  const auto& mopts = planning.options.model_options;
  const auto method = planning.options.method.value_or(
      DefaultRef<MethodType> {"planning", "method"});
  if (method == MethodType::monolithic
      || !mopts.use_water_travel_time.value_or(
          PlanningOptionsLP::default_use_water_travel_time))
  {
    return;
  }
  if (mopts.periodic_water_travel.value_or(
          PlanningOptionsLP::default_periodic_water_travel)
      && std::ranges::any_of(planning.simulation.stage_array,
                             [](const Stage& st)
                             {
                               return st.is_periodic()
                                   && st.sampling.value_or("block") != "point";
                             }))
  {
    return;
  }
  std::size_t delayed = 0;
  std::string first;
  const auto count = [&](std::string owner, const WaterTravelFields& f)
  {
    if (f.travel_time.value_or(0.0) > 0.0 && delayed++ == 0) {
      first = std::move(owner);
    }
  };
  for (const auto& ww : sys.waterway_array) {
    count(std::format("Waterway '{}'", ww.name), ww.water_travel());
  }
  for (const auto& tur : sys.turbine_array) {
    count(std::format("Turbine '{}'", tur.name), tur.water_travel());
  }
  for (const auto& rsv : sys.reservoir_array) {
    count(std::format("Reservoir '{}' spill", rsv.name),
          rsv.spill_water_travel());
  }
  for (const auto& fr : sys.flow_right_array) {
    count(std::format("FlowRight '{}'", fr.name), fr.water_travel());
  }
  if (delayed > 0) {
    result.warnings.push_back(std::format(
        "use_water_travel_time is ignored under method = {}: the {} "
        "link(s) with travel_time > 0 (first: {}) are instantaneous; "
        "travel times apply to method = monolithic, and under SDDP / "
        "cascade to periodic stages (Stage.periodic / period_hours) with "
        "model_options.periodic_water_travel = true",
        enum_name(method),
        delayed,
        first));
  }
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
    reg.add("slack_modes",
            [](ValidationResult& r, const Planning& p)
            { check_slack_modes(r, p.system); });
    reg.add("line_dlr",
            [](ValidationResult& r, const Planning& p)
            { check_line_dlr(r, p); });
    reg.add("phase_shifters",
            [](ValidationResult& r, const Planning& p)
            { check_phase_shifters(r, p); });
    reg.add("reliability",
            [](ValidationResult& r, const Planning& p)
            { check_reliability(r, p); });
    reg.add("line_waypoints",
            [](ValidationResult& r, const Planning& p)
            { check_line_waypoints(r, p.system); });
    reg.add("line_ldf_phase_coupling",
            [](ValidationResult& r, const Planning& p)
            { check_line_ldf_phase_coupling(r, p); });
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
    reg.add("pricing_nodes",
            [](ValidationResult& r, const Planning& p)
            { check_pricing_nodes(r, p.system); });
    reg.add("hydrogen_demand_bounds",
            [](ValidationResult& r, const Planning& p)
            { check_hydrogen_demand_bounds(r, p.system); });
    reg.add("diesel_references",
            [](ValidationResult& r, const Planning& p)
            { check_diesel_references(r, p.system); });
    reg.add("fuel_oil_references",
            [](ValidationResult& r, const Planning& p)
            { check_fuel_oil_references(r, p.system); });
    reg.add("coal_references",
            [](ValidationResult& r, const Planning& p)
            { check_coal_references(r, p.system); });
    reg.add("thermal_fuel_references",
            [](ValidationResult& r, const Planning& p)
            { check_thermal_fuel_references(r, p.system); });
    reg.add("fuel_schedules",
            [](ValidationResult& r, const Planning& p)
            { check_fuel_schedules(r, p); });
    reg.add("carrier_links",
            [](ValidationResult& r, const Planning& p)
            { check_carrier_links(r, p); });
    reg.add("carrier_process",
            [](ValidationResult& r, const Planning& p)
            { check_carrier_process(r, p); });
    reg.add("operating_maps",
            [](ValidationResult& r, const Planning& p)
            { check_operating_maps(r, p); });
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
    reg.add("fuel_day_cap",
            [](ValidationResult& r, const Planning& p)
            {
              check_day_cap(r, "Fuel", p.system.fuel_array);
              check_day_cap(r, "FuelGroup", p.system.fuel_group_array);
            });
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
    reg.add("reserve_output_ranges",
            [](ValidationResult& r, const Planning& p)
            { check_reserve_output_ranges(r, p.system); });
    reg.add("reserve_provision_factors",
            [](ValidationResult& r, const Planning& p)
            { check_reserve_provision_factors(r, p.system); });
    reg.add("uc_nonchronological_data",
            [](ValidationResult& r, const Planning& p)
            { check_uc_nonchronological_data(r, p); });
    reg.add("operation_tables",
            [](ValidationResult& r, const Planning& p)
            { check_operation_tables(r, p); });
    reg.add("user_constraint_reserve_terms",
            [](ValidationResult& r, const Planning& p)
            { check_user_constraint_reserve_terms(r, p.system); });
    reg.add("storage_activation",
            [](ValidationResult& r, const Planning& p)
            { check_storage_activation(r, p); });
    reg.add("battery_exclusive_modes",
            [](ValidationResult& r, const Planning& p)
            { check_battery_exclusive_modes(r, p); });
    reg.add("battery_flow_mode",
            [](ValidationResult& r, const Planning& p)
            { check_battery_flow_mode(r, p); });
    reg.add("battery_mode_binary",
            [](ValidationResult& r, const Planning& p)
            { check_battery_mode_binary(r, p); });
    reg.add("lossless_battery_costs",
            [](ValidationResult& r, const Planning& p)
            { check_lossless_battery_costs(r, p); });
    reg.add("demand_emin_mode",
            [](ValidationResult& r, const Planning& p)
            { check_demand_emin_mode(r, p); });
    reg.add("commitment_targets",
            [](ValidationResult& r, const Planning& p)
            { check_commitment_targets(r, p); });
    reg.add("commitment_prohibited_zones",
            [](ValidationResult& r, const Planning& p)
            { check_commitment_prohibited_zones(r, p); });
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
    reg.add("fuel_groups",
            [](ValidationResult& r, const Planning& p)
            { check_fuel_groups(r, p.system); });
    reg.add("flowgates",
            [](ValidationResult& r, const Planning& p)
            { check_flowgates(r, p.system); });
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
    reg.add("candidate_line_kvl",
            [](ValidationResult& r, const Planning& p)
            { check_candidate_line_kvl(r, p); });
    reg.add("water_travel_method",
            [](ValidationResult& r, const Planning& p)
            { check_water_travel_method(r, p); });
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
