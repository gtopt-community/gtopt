// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Naming-dialect coverage of the newer element classes (gas network,
// LNG terminal, hydrogen / ammonia / thermal carriers, carrier converter,
// allowance pool, line commitment, inertia, decision variables) and of
// newer fields on the classic elements (battery
// exclusive_charge_discharge, generator initial_generation, line overload
// band).  For every dialect of the shipped dictionary the planning must
// survive canonical -> dialect -> canonical unchanged, and the dialect
// form must parse to the same elements as the canonical form.

#include <algorithm>
#include <array>
#include <format>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/ampl_dispatch_registry.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/json_canonicalize.hpp>
#include <gtopt/names_registry.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>

using namespace gtopt;

namespace test_naming_dialects_new_elements_detail
{
namespace
{

// clang-format off
constexpr std::string_view kNewElementsPlanning = R"json({
  "options": {
    "model_options": {"demand_fail_cost": 1000},
    "gas_options": {"slp_iterations": 2, "linepack_cyclic": true}
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "new_elements",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 100,
       "gcost": 30, "capacity": 100, "initial_generation": 20}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b2", "lmax": 50}],
    "line_array": [
      {"uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2",
       "reactance": 0.1, "tmax_ab": 80, "tmax_ba": 80,
       "tmax_normal_ab": 60, "overload_penalty": 500}
    ],
    "battery_array": [
      {"uid": 1, "name": "bat1", "bus": "b1", "emin": 0, "emax": 10,
       "eini": 5, "efin": 5, "daily_cycle": true,
       "input_efficiency": 0.95, "output_efficiency": 0.95,
       "exclusive_charge_discharge": true}
    ],
    "gas_node_array": [
      {"uid": 1, "name": "n1", "pmin": 30, "pmax": 70},
      {"uid": 2, "name": "n2", "pmin": 30, "pmax": 70}
    ],
    "gas_supply_array": [
      {"uid": 1, "name": "field1", "gas_node": "n1", "fmax": 5, "cost": 2}
    ],
    "gas_demand_array": [
      {"uid": 1, "name": "gd1", "gas_node": "n2", "load": 1,
       "fail_cost": 100}
    ],
    "gas_pipe_array": [
      {"uid": 1, "name": "p1", "gas_node_a": "n1", "gas_node_b": "n2",
       "fmax": 6, "weymouth_mode": "linearized", "linepack": true,
       "linepack_coeff": 0.01}
    ],
    "gas_compressor_array": [
      {"uid": 1, "name": "c1", "gas_node_in": "n1", "gas_node_out": "n2",
       "fmax": 4, "max_ratio": 1.5}
    ],
    "gas_turbine_array": [
      {"uid": 1, "name": "gt1", "generator": "g1", "gas_node": "n2",
       "heat_rate": 0.2}
    ],
    "lng_terminal_array": [
      {"uid": 1, "name": "lng1", "emin": 0, "emax": 100, "eini": 50,
       "ecost": 0.1, "spillway_cost": 10, "annual_standing_loss": 0.01,
       "generators": [{"generator": "g1", "heat_rate": 0.18}]}
    ],
    "hydrogen_node_array": [{"uid": 1, "name": "h2"}],
    "hydrogen_storage_array": [
      {"uid": 1, "name": "h2s", "hydrogen_node": "h2", "emax": 20,
       "eini": 10, "daily_cycle": true}
    ],
    "hydrogen_demand_array": [
      {"uid": 1, "name": "h2d", "hydrogen_node": "h2", "lmax": 3}
    ],
    "ammonia_node_array": [{"uid": 1, "name": "nh3"}],
    "ammonia_storage_array": [
      {"uid": 1, "name": "nh3s", "emax": 20, "eini": 10}
    ],
    "thermal_node_array": [{"uid": 1, "name": "th"}],
    "thermal_storage_array": [
      {"uid": 1, "name": "ths", "emax": 20, "eini": 10,
       "daily_cycle": false}
    ],
    "carrier_converter_array": [
      {"uid": 1, "name": "elz", "from_carrier": "electric",
       "to_carrier": "hydrogen", "from_node": "b1", "to_node": "h2",
       "efficiency": 0.7, "capacity": 10}
    ],
    "allowance_pool_array": [
      {"uid": 1, "name": "ets", "emax": 1000, "eini": 100,
       "auction_price": 80, "auction_cap": 50, "delivery": 10}
    ],
    "line_commitment_array": [
      {"uid": 1, "name": "lc1", "line": "l1", "initial_status": 1,
       "startup_cost": 5, "min_up_time": 2, "min_down_time": 2,
       "starts_scope": "day"}
    ],
    "inertia_zone_array": [
      {"uid": 1, "name": "iz", "requirement": 1000, "cost": 50}
    ],
    "inertia_provision_array": [
      {"uid": 1, "name": "ip1", "generator": "g1", "inertia_zones": ["iz"],
       "inertia_constant": 4, "rated_power": 100}
    ],
    "decision_variable_array": [
      {"uid": 1, "name": "dv1", "lower_bound": 0, "upper_bound": 10,
       "cost": 1}
    ]
  }
})json";
// clang-format on

/// Every dialect tag of the shipped dictionary.
constexpr std::array<std::string_view, 8> kDialects {
    "gtopt",
    "gtopt-legacy",
    "plp",
    "sddp",
    "plexos",
    "pypsa",
    "pandapower",
    "ucjl",
};

// ── Reflection of the element JSON contracts ────────────────────────────
//
// The canonicaliser itself is class-blind (it rewrites keys of a raw JSON
// text), so the completeness check reads the field names straight from
// the daw::json contracts: every `json_array_null<"<class>_array", ...>`
// member of the System contract is an element class, and the member
// names of the element's own `json_member_list` are its JSON fields.

template<typename T>
struct VectorValue
{
  static constexpr bool value = false;
};

template<typename T, typename A>
struct VectorValue<std::vector<T, A>>
{
  static constexpr bool value = true;
  using type = T;
};

/// Class name -> JSON field / AMPL parameter names (contract order, then
/// the AMPL-only parameters).
using ClassFields =
    std::map<std::string, std::vector<std::string>, std::less<>>;

template<typename Member>
[[nodiscard]] constexpr std::string_view member_name() noexcept
{
  return {Member::name.data(), Member::name.size()};
}

template<typename... Members>
[[nodiscard]] std::vector<std::string> contract_member_names(
    const daw::json::json_member_list<Members...>* /*tag*/)
{
  return {std::string {member_name<Members>()}...};
}

template<typename T>
[[nodiscard]] std::vector<std::string> contract_fields()
{
  using List = daw::json::json_data_contract<T>::type;
  return contract_member_names(static_cast<const List*>(nullptr));
}

template<typename Member>
void add_element_class(ClassFields& out)
{
  using Parsed = Member::parse_to_t;
  if constexpr (VectorValue<Parsed>::value) {
    using Element = VectorValue<Parsed>::type;
    if constexpr (std::is_class_v<Element>
                  && !std::is_same_v<Element, std::string>)
    {
      constexpr std::string_view suffix {"_array"};
      const auto name = member_name<Member>();
      if (name.ends_with(suffix)) {
        out.emplace(std::string {name.substr(0, name.size() - suffix.size())},
                    contract_fields<Element>());
      }
    }
  }
}

template<typename... Members>
void add_element_classes(ClassFields& out,
                         const daw::json::json_member_list<Members...>* /*tag*/)
{
  (add_element_class<Members>(out), ...);
}

/// Every element class of the System contract with its JSON fields, plus
/// the AMPL parameters of `register_ampl_param_dispatchers` (user
/// constraints resolve their attribute names through the same registry,
/// `NamesRegistry::canonical_for(class, alias)`).
[[nodiscard]] ClassFields element_classes_and_ampl_params()
{
  ClassFields out;
  using SystemList = daw::json::json_data_contract<System>::type;
  add_element_classes(out, static_cast<const SystemList*>(nullptr));

  const Simulation simulation {
      .block_array = {{.uid = Uid {1}, .duration = 1}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
  const PlanningOptionsLP options;
  SimulationLP simulation_lp(simulation, options);
  register_ampl_param_dispatchers(simulation_lp);
  for (const auto& [key, fn] : simulation_lp.ampl_params()) {
    auto& fields = out[std::string {key.class_name}];
    if (!std::ranges::contains(fields, key.attribute)) {
      fields.emplace_back(key.attribute);
    }
  }
  return out;
}

/// Paste-ready `passthrough[]` row for the failure message.
[[nodiscard]] std::string passthrough_row(std::string_view dialect,
                                          std::string_view klass,
                                          const std::vector<std::string>& f)
{
  std::string fields;
  for (const auto& name : f) {
    fields += std::format("{}\"{}\"", fields.empty() ? "" : ", ", name);
  }
  return std::format(R"({{"dialect": "{}", "class": "{}", "fields": [{}]}})",
                     dialect,
                     klass,
                     fields);
}

}  // namespace
}  // namespace test_naming_dialects_new_elements_detail

TEST_CASE(  // NOLINT
    "naming dialects — new element classes round-trip canonical -> dialect")
{
  using test_naming_dialects_new_elements_detail::kDialects;
  using test_naming_dialects_new_elements_detail::kNewElementsPlanning;

  const auto& registry = NamesRegistry::instance();
  const auto canonical = parse_planning_json(kNewElementsPlanning);
  const auto& sys = canonical.system;
  REQUIRE(sys.gas_pipe_array.size() == 1);
  REQUIRE(sys.lng_terminal_array.size() == 1);

  for (const auto dialect : kDialects) {
    CAPTURE(dialect);
    const auto dialect_form =
        decanonicalize_json_keys(kNewElementsPlanning, registry, dialect);

    // The key rewrite is lossless ...
    CHECK(canonicalize_json_keys(dialect_form, registry)
          == kNewElementsPlanning);

    // ... and the dialect form parses to the same elements.
    {
      const auto parsed = parse_planning_json(dialect_form);
      const auto& got = parsed.system;
      CHECK(daw::json::to_json(got.gas_node_array)
            == daw::json::to_json(sys.gas_node_array));
      CHECK(daw::json::to_json(got.gas_supply_array)
            == daw::json::to_json(sys.gas_supply_array));
      CHECK(daw::json::to_json(got.gas_demand_array)
            == daw::json::to_json(sys.gas_demand_array));
      CHECK(daw::json::to_json(got.gas_pipe_array)
            == daw::json::to_json(sys.gas_pipe_array));
      CHECK(daw::json::to_json(got.gas_compressor_array)
            == daw::json::to_json(sys.gas_compressor_array));
      CHECK(daw::json::to_json(got.gas_turbine_array)
            == daw::json::to_json(sys.gas_turbine_array));
      CHECK(daw::json::to_json(got.lng_terminal_array)
            == daw::json::to_json(sys.lng_terminal_array));
      CHECK(daw::json::to_json(got.hydrogen_storage_array)
            == daw::json::to_json(sys.hydrogen_storage_array));
      CHECK(daw::json::to_json(got.hydrogen_demand_array)
            == daw::json::to_json(sys.hydrogen_demand_array));
      CHECK(daw::json::to_json(got.ammonia_storage_array)
            == daw::json::to_json(sys.ammonia_storage_array));
      CHECK(daw::json::to_json(got.thermal_storage_array)
            == daw::json::to_json(sys.thermal_storage_array));
      CHECK(daw::json::to_json(got.carrier_converter_array)
            == daw::json::to_json(sys.carrier_converter_array));
      CHECK(daw::json::to_json(got.allowance_pool_array)
            == daw::json::to_json(sys.allowance_pool_array));
      CHECK(daw::json::to_json(got.line_commitment_array)
            == daw::json::to_json(sys.line_commitment_array));
      CHECK(daw::json::to_json(got.inertia_zone_array)
            == daw::json::to_json(sys.inertia_zone_array));
      CHECK(daw::json::to_json(got.inertia_provision_array)
            == daw::json::to_json(sys.inertia_provision_array));
      CHECK(daw::json::to_json(got.decision_variable_array)
            == daw::json::to_json(sys.decision_variable_array));
      CHECK(daw::json::to_json(got.battery_array)
            == daw::json::to_json(sys.battery_array));
      CHECK(daw::json::to_json(got.generator_array)
            == daw::json::to_json(sys.generator_array));
      CHECK(daw::json::to_json(got.line_array)
            == daw::json::to_json(sys.line_array));
    }
  }
}

TEST_CASE(  // NOLINT
    "naming dialects — aliases of the new element classes canonicalise")
{
  const auto& registry = NamesRegistry::instance();

  SUBCASE("PLP GNL terminal columns (plpcnfgnl.dat)")
  {
    CHECK(canonicalize_json_keys(
              R"({"VMax": 100, "Vini": 50, "CVer": 10, "CAlm": 0.1})", registry)
          == R"({"emax": 100, "eini": 50, "spillway_cost": 10, "ecost": 0.1})");
  }

  SUBCASE("PyPSA Store / Link attributes")
  {
    CHECK(canonicalize_json_keys(
              R"({"e_initial": 5, "e_cyclic": true, "bus0": "b1", )"
              R"("bus1": "h2", "p_nom": 10})",
              registry)
          == R"({"eini": 5, "daily_cycle": true, "from_node": "b1", )"
             R"("to_node": "h2", "capacity": 10})");
  }

  SUBCASE("PLEXOS gas properties")
  {
    CHECK(canonicalize_json_keys(
              R"({"Production Cost": 2, "Max Production": 5})", registry)
          == R"({"cost": 2, "fmax": 5})");
    CHECK(canonicalize_json_keys(R"({"Max Flow Day": 6})", registry)
          == R"({"fmax": 6})");
  }

  SUBCASE("a PLP-dialect LNG terminal parses into the canonical struct")
  {
    const auto planning = parse_planning_json(R"json({
      "system": {
        "name": "s",
        "lng_terminal_array": [
          {"uid": 1, "name": "lng1", "VMax": 100, "Vini": 50, "CVer": 10}
        ]
      }
    })json");
    REQUIRE(planning.system.lng_terminal_array.size() == 1);
    const auto& lng = planning.system.lng_terminal_array[0];
    CHECK(lng.emax.has_value());
    CHECK(lng.eini.has_value());
    CHECK(lng.spillway_cost.has_value());
  }
}

TEST_CASE(  // NOLINT
    "naming dialects — every dialect decides every element field and AMPL "
    "parameter")
{
  using test_naming_dialects_new_elements_detail::
      element_classes_and_ampl_params;
  using test_naming_dialects_new_elements_detail::kDialects;
  using test_naming_dialects_new_elements_detail::passthrough_row;

  const auto& registry = NamesRegistry::instance();
  const auto classes = element_classes_and_ampl_params();

  // The reflection must see the element set, newer classes included.
  for (const std::string_view klass :
       {"generator",         "lng_terminal",      "allowance_pool",
        "inertia_zone",      "inertia_provision", "reserve_zone",
        "reserve_provision", "reserve_market",    "volume_right",
        "flow_right",        "thermal_storage",   "hydrogen_demand",
        "ammonia_node",      "commodity_storage", "carrier_converter",
        "carrier_process",   "gas_node",          "gas_compressor",
        "gas_turbine",       "line_commitment",   "decision_variable",
        "emission_zone",     "emission_source",   "fuel"})
  {
    CAPTURE(klass);
    CHECK(classes.contains(klass));
  }
  REQUIRE(classes.size() >= 50);
  // ... with fields and AMPL-only parameters.
  CHECK(std::ranges::contains(classes.at("battery"),
                              std::string_view {"pmax_charge"}));
  CHECK(
      std::ranges::contains(classes.at("line"), std::string_view {"max_flow"}));

  // The dictionary's dialect set is the documented one.
  const auto dialects = registry.dialects();
  CHECK(dialects.size() == kDialects.size());
  for (const auto dialect : kDialects) {
    CAPTURE(dialect);
    CHECK(registry.has_dialect(dialect));
  }

  std::vector<std::string> missing;
  std::vector<std::string> contradictions;
  for (const auto dialect : dialects) {
    for (const auto& [klass, fields] : classes) {
      const auto pt = registry.passthrough().find(
          std::make_pair(std::string {dialect}, klass));
      const auto* declared =
          pt != registry.passthrough().end() ? &pt->second : nullptr;
      const bool wildcard = declared != nullptr
          && std::ranges::contains(*declared, NamesRegistry::kPassthroughAll);

      bool any_alias = false;
      std::vector<std::string> undecided;
      for (const auto& field : fields) {
        const bool aliased = registry.alias_for(field, dialect).has_value()
            || registry.has_class_alias(dialect, klass, field);
        any_alias = any_alias || aliased;
        const bool listed =
            declared != nullptr && std::ranges::contains(*declared, field);
        if (aliased && listed) {
          contradictions.push_back(
              std::format("{}: {}.{} is aliased and declared pass-through",
                          dialect,
                          klass,
                          field));
        }
        if (!aliased && !registry.is_passthrough(dialect, klass, field)) {
          undecided.push_back(field);
        }
      }
      if (wildcard && any_alias) {
        contradictions.push_back(std::format(
            "{}: class {} is declared [\"*\"] but the dialect aliases some "
            "of its fields — list the pass-through fields instead",
            dialect,
            klass));
      }
      if (!undecided.empty()) {
        // A class the dialect never names is suggested as a wildcard.
        missing.push_back(
            passthrough_row(dialect,
                            klass,
                            !any_alias && declared == nullptr
                                    && undecided.size() == fields.size()
                                ? std::vector<std::string> {std::string {
                                      NamesRegistry::kPassthroughAll}}
                                : undecided));
      }
    }
  }

  // Declarations must name a real class / field (no stale rows after a
  // rename or removal).
  std::vector<std::string> stale;
  for (const auto& [key, fields] : registry.passthrough()) {
    const auto& [dialect, klass] = key;
    const auto it = classes.find(klass);
    if (it == classes.end()) {
      stale.push_back(std::format("{}: unknown class {}", dialect, klass));
      continue;
    }
    for (const auto& field : fields) {
      if (field != NamesRegistry::kPassthroughAll
          && !std::ranges::contains(it->second, field))
      {
        stale.push_back(
            std::format("{}: unknown field {}.{}", dialect, klass, field));
      }
    }
  }

  for (const auto& row : missing) {
    FAIL_CHECK(
        "undecided dialect entries — add aliases or this "
        "passthrough[] row to share/gtopt/naming_dialects.json: "
        << row);
  }
  for (const auto& c : contradictions) {
    FAIL_CHECK("contradictory naming_dialects.json entry: " << c);
  }
  for (const auto& s : stale) {
    FAIL_CHECK("stale passthrough[] declaration: " << s);
  }
  CHECK(missing.empty());
  CHECK(contradictions.empty());
  CHECK(stale.empty());
}
