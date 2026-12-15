// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lp_build_id_refs.cpp
 * @brief     Element ids and bus references are built once, LP unchanged
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `CapacityObjectLP::id()` returns the stored `Id` (no name copy per
 * call) and `LineLP::bus_a_sid()` / `bus_b_sid()`, `GeneratorLP` and
 * `DemandLP::bus_sid()` return a stored `BusLPSId` (no `SingleId` copy
 * per call).  These tests pin:
 *
 *   * the accessors return references to stable storage, with the same
 *     (uid, name) / bus reference as the wrapped object;
 *   * the LP (fingerprints, flat hash, row / column names) is the same
 *     whether the buses are referenced by name or by uid, at names
 *     level none and all.
 */

#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include <doctest/doctest.h>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

static_assert(
    std::is_reference_v<decltype(std::declval<const LineLP&>().id())>);
static_assert(
    std::is_reference_v<decltype(std::declval<const GeneratorLP&>().id())>);
static_assert(
    std::is_reference_v<decltype(std::declval<const DemandLP&>().id())>);
static_assert(
    std::is_reference_v<decltype(std::declval<const LineLP&>().bus_a_sid())>);
static_assert(
    std::is_reference_v<decltype(std::declval<const LineLP&>().bus_b_sid())>);
static_assert(std::is_reference_v<
              decltype(std::declval<const GeneratorLP&>().bus_sid())>);
static_assert(
    std::is_reference_v<decltype(std::declval<const DemandLP&>().bus_sid())>);

namespace
{

// The same 3-bus meshed case twice: element bus references by name
// ("b1") or by uid (1).  Two blocks so the per-block build runs twice.
constexpr std::string_view by_name_json = R"({
  "options": {"model_options": {"use_single_bus": false,
                                "use_kirchhoff": true,
                                "demand_fail_cost": 1000}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 2}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "id_refs",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"},
                  {"uid": 3, "name": "bus_with_a_long_name_beyond_sso"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "b1", "pmax": 100, "gcost": 10,
       "capacity": 100},
      {"uid": 2, "name": "generator_with_a_long_name_beyond_sso",
       "bus": "b2", "pmax": 80, "gcost": 30, "capacity": 80}],
    "demand_array": [
      {"uid": 1, "name": "d3", "bus": "bus_with_a_long_name_beyond_sso",
       "lmax": 60},
      {"uid": 2, "name": "d2", "bus": "b2", "lmax": 20}],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
       "reactance": 0.1, "tmax_ab": 50, "tmax_ba": 50},
      {"uid": 2, "name": "line_with_a_long_name_beyond_sso", "bus_a": "b2",
       "bus_b": "bus_with_a_long_name_beyond_sso",
       "reactance": 0.2, "tmax_ab": 40, "tmax_ba": 40},
      {"uid": 3, "name": "l13", "bus_a": "b1",
       "bus_b": "bus_with_a_long_name_beyond_sso",
       "reactance": 0.3, "tmax_ab": 40, "tmax_ba": 40}]
  }
})";

constexpr std::string_view by_uid_json = R"({
  "options": {"model_options": {"use_single_bus": false,
                                "use_kirchhoff": true,
                                "demand_fail_cost": 1000}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 2}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "id_refs",
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"},
                  {"uid": 3, "name": "bus_with_a_long_name_beyond_sso"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "gcost": 10,
       "capacity": 100},
      {"uid": 2, "name": "generator_with_a_long_name_beyond_sso",
       "bus": 2, "pmax": 80, "gcost": 30, "capacity": 80}],
    "demand_array": [
      {"uid": 1, "name": "d3", "bus": 3, "lmax": 60},
      {"uid": 2, "name": "d2", "bus": 2, "lmax": 20}],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
       "reactance": 0.1, "tmax_ab": 50, "tmax_ba": 50},
      {"uid": 2, "name": "line_with_a_long_name_beyond_sso", "bus_a": 2,
       "bus_b": 3, "reactance": 0.2, "tmax_ab": 40, "tmax_ba": 40},
      {"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3,
       "reactance": 0.3, "tmax_ab": 40, "tmax_ba": 40}]
  }
})";

struct IdRefsBuild
{
  LpFingerprint fingerprint;
  std::set<std::string, std::less<>> col_names;
  std::set<std::string, std::less<>> row_names;
};

[[nodiscard]] auto build_id_refs(std::string_view json, bool names)
    -> IdRefsBuild
{
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP sim(planning.simulation, options_lp);
  LpMatrixOptions bo;
  bo.compute_fingerprint = true;
  bo.fingerprint_level = 3;
  bo.col_with_names = names;
  bo.row_with_names = names;
  bo.col_with_name_map = names;
  bo.row_with_name_map = names;
  const SystemLP sys(planning.system, sim, bo);
  const auto& li = sys.linear_interface();

  IdRefsBuild r {
      .fingerprint = sys.fingerprint(),
      .col_names = {},
      .row_names = {},
  };
  for (const auto& [n, _idx] : li.col_name_map()) {
    r.col_names.emplace(n);
  }
  for (const auto& [n, _idx] : li.row_name_map()) {
    r.row_names.emplace(n);
  }
  return r;
}

void check_same_id_refs_lp(const IdRefsBuild& a, const IdRefsBuild& b)
{
  REQUIRE(a.fingerprint.structural_hash.size() == 64);
  REQUIRE_FALSE(a.fingerprint.flat_hash.empty());
  CHECK(a.fingerprint.structural_hash == b.fingerprint.structural_hash);
  CHECK(a.fingerprint.col_hash == b.fingerprint.col_hash);
  CHECK(a.fingerprint.row_hash == b.fingerprint.row_hash);
  CHECK(a.fingerprint.values_exact == b.fingerprint.values_exact);
  CHECK(a.fingerprint.values_rounded == b.fingerprint.values_rounded);
  CHECK(a.fingerprint.flat_hash == b.fingerprint.flat_hash);
  CHECK(a.fingerprint.flat_nnz == b.fingerprint.flat_nnz);
}

}  // namespace

TEST_CASE(  // NOLINT
    "LP build ids - same LP for buses referenced by name and by uid")
{
  const auto name_none = build_id_refs(by_name_json, /*names=*/false);
  const auto name_all = build_id_refs(by_name_json, /*names=*/true);
  const auto uid_none = build_id_refs(by_uid_json, /*names=*/false);
  const auto uid_all = build_id_refs(by_uid_json, /*names=*/true);

  check_same_id_refs_lp(name_none, name_all);
  check_same_id_refs_lp(uid_none, uid_all);
  check_same_id_refs_lp(name_none, uid_none);
  check_same_id_refs_lp(name_all, uid_all);

  // Names level all: identical row / column names (the write_lp text
  // carries exactly these labels).
  CHECK_FALSE(name_all.col_names.empty());
  CHECK_FALSE(name_all.row_names.empty());
  CHECK(name_all.col_names == uid_all.col_names);
  CHECK(name_all.row_names == uid_all.row_names);
  CHECK(name_none.col_names.empty());
  CHECK(uid_none.row_names.empty());
}

TEST_CASE(  // NOLINT
    "LP build ids - id() and bus references are stored, stable references")
{
  auto planning = gtopt::test_json::planning_from_json_strict(by_name_json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP sim(planning.simulation, options_lp);
  const SystemLP sys(planning.system, sim);

  const auto& lines = sys.elements<LineLP>();
  REQUIRE(lines.size() == 3);
  const auto& l2 = lines[1];
  CHECK(l2.id().first == Uid {2});
  CHECK(l2.id().second == "line_with_a_long_name_beyond_sso");
  CHECK(l2.id().second == l2.line().name);
  // Same storage on every call: no temporary pair per call.
  CHECK(&l2.id() == &l2.id());
  CHECK(&l2.id().second == &l2.id().second);
  CHECK(&l2.bus_a_sid() == &l2.bus_a_sid());
  CHECK(std::get<Name>(l2.bus_a_sid()) == "b2");
  CHECK(std::get<Name>(l2.bus_b_sid()) == "bus_with_a_long_name_beyond_sso");
  CHECK(static_cast<const SingleId&>(l2.bus_a_sid()) == l2.line().bus_a);
  CHECK(static_cast<const SingleId&>(l2.bus_b_sid()) == l2.line().bus_b);
  CHECK(sys.system_context().element<BusLP>(l2.bus_b_sid()).uid() == Uid {3});

  const auto& gens = sys.elements<GeneratorLP>();
  REQUIRE(gens.size() == 2);
  const auto& g2 = gens[1];
  CHECK(g2.id().first == Uid {2});
  CHECK(g2.id().second == "generator_with_a_long_name_beyond_sso");
  CHECK(&g2.bus_sid() == &g2.bus_sid());
  CHECK(std::get<Name>(g2.bus_sid()) == "b2");
  CHECK(sys.system_context().element<BusLP>(g2.bus_sid()).uid() == Uid {2});

  const auto& dems = sys.elements<DemandLP>();
  REQUIRE(dems.size() == 2);
  const auto& d1 = dems[0];
  CHECK(d1.id().first == Uid {1});
  CHECK(d1.id().second == "d3");
  CHECK(std::get<Name>(d1.bus_sid()) == "bus_with_a_long_name_beyond_sso");
  CHECK(sys.system_context().element<BusLP>(d1.bus_sid()).uid() == Uid {3});
}
