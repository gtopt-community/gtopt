// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_ac_support.cpp
 * @brief     Reactive and fault-level requirements of a ReserveZone and
 *            their provisions (generator, capacitor, condenser, battery)
 *
 * LP tier: rows / bounds / coefficients, opt-in (no field → no row),
 * JSON round trip, validation errors, shortage pricing and duals, the
 * fault-level SCR term (condenser vs grid-forming battery).
 * Calibration tier (`ac_check_calibrate`): the analytic 2-bus case
 * Q_c ≥ Q_L − V_min(1 − V_min)/X, the zone rule (reserve zones /
 * system-wide / explicit), a continuous bank at the SVC bus and the
 * re-optimized plan of a MIP.
 */

#include <cmath>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/api.h>
#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/ac_check.hpp>
#include <gtopt/array_index_traits.hpp>
#include <gtopt/arrow_types.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_reserve_provision.hpp>
#include <gtopt/json/json_reserve_zone.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// A built and solved planning, kept alive for inspection.
struct RacBuilt
{
  Planning planning;
  std::unique_ptr<PlanningOptionsLP> options;
  std::unique_ptr<SimulationLP> simulation;
  std::unique_ptr<SystemLP> system;
  std::optional<AcCheckStats> stats {};
  std::string error {};

  [[nodiscard]] LinearInterface& li() const
  {
    return system->linear_interface();
  }
  [[nodiscard]] const ScenarioLP& scenario() const
  {
    return simulation->scenarios().front();
  }
  [[nodiscard]] const StageLP& stage() const
  {
    return simulation->stages().front();
  }
  [[nodiscard]] const ReserveZoneLP& zone(std::string_view name) const
  {
    for (const auto& z : system->elements<ReserveZoneLP>()) {
      if (z.reserve_zone().name == name) {
        return z;
      }
    }
    throw std::runtime_error(std::format("no zone {}", name));
  }
  [[nodiscard]] const ReserveProvisionLP& prov(std::string_view name) const
  {
    for (const auto& p : system->elements<ReserveProvisionLP>()) {
      if (p.reserve_provision().name == name) {
        return p;
      }
    }
    throw std::runtime_error(std::format("no provision {}", name));
  }
  [[nodiscard]] double sol(std::optional<ColIndex> c) const
  {
    return c ? li().get_col_sol()[*c] : -1.0;
  }
};

/// Parse, expand (batteries, calibration zones), build, solve and (with
/// `ac_check`) run the AC check.
std::unique_ptr<RacBuilt> rac_build(const std::string& text,
                                    bool ac = false,
                                    const std::string& solver = {})
{
  auto b = std::make_unique<RacBuilt>();
  b->planning = gtopt::test_json::planning_from_json_strict(text);
  b->planning.options.output_directory =
      gtopt::test::unique_test_dir("reserve_ac").string();
  if (!solver.empty()) {
    b->planning.options.lp_matrix_options.solver_name = solver;
  }
  b->options = std::make_unique<PlanningOptionsLP>(b->planning.options);
  b->planning.system.expand_batteries();
  b->planning.system.expand_ac_reserve(*b->options);
  b->simulation =
      std::make_unique<SimulationLP>(b->planning.simulation, *b->options);
  b->system = std::make_unique<SystemLP>(b->planning.system, *b->simulation);
  auto&& lp = b->li();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  if (ac) {
    auto st = ac_check_refine(*b->system, SolverOptions {});
    if (st) {
      b->stats = *st;
    } else {
      b->error = st.error().message;
    }
  }
  return b;
}

/// One-bus LP case: g1 (qmax 50 MVAr), an expandable capacitor bank at
/// a bus with vmin 0.95 (κ = 0.9025), zone `rz` with `zone_extra`.
std::string rac_one_bus(const std::string& zone_extra,
                        const std::string& prov_extra = {},
                        const std::string& more = {},
                        double capcost = 1000.0)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "scale_objective": 1,
                       "demand_fail_cost": 1000}}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ac_reserve",
    "bus_array": [{{"uid": 1, "name": "b1", "vmin_pu": 0.95}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 200,
        "capacity": 200, "qmax": 50, "qmin": -30}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": 100}}],
    "capacitor_array": [
      {{"uid": 1, "name": "c1", "bus": 1, "capacity": 0, "expcap": 1,
        "expmod": 100, "capmax": 100, "annual_capcost": {}}}
    ],
    "reserve_zone_array": [{{"uid": 1, "name": "rz"{}}}],
    "reserve_provision_array": [
      {{"uid": 1, "name": "p_g1", "generator": "g1",
        "reserve_zones": ["rz"]{}}},
      {{"uid": 2, "name": "p_c1", "capacitor": "c1",
        "reserve_zones": ["rz"]}}{}
    ]
  }}
}})",
      capcost,
      zone_extra,
      prov_extra,
      more);
}

const auto rac_bu1 = make_uid<Block>(1);

}  // namespace

TEST_CASE(
    "ReserveZone reactive / fault-level fields: JSON round trip")  // NOLINT
{
  const std::string zj = R"({"uid": 1, "name": "rz", "urreq": 10,
    "reactive_req": 80, "reactive_absorb_req": 20, "reactive_cost": 500,
    "reactive_kind": "dynamic", "fault_level_req": 300,
    "fault_level_cost": 900, "scr_min": 3, "ibr_generators": ["pv"],
    "fault_level_base": 50, "buses": ["b1", 2], "pilot_bus": "b1",
    "auto_calibrate": true})";
  const auto z = daw::json::from_json<ReserveZone>(zj);
  CHECK(z.has_reactive_requirement());
  CHECK(z.has_fault_level_requirement());
  CHECK(z.reactive_kind.value_or("") == "dynamic");
  CHECK(z.ibr_generators.size() == 1);
  CHECK(z.buses.size() == 2);
  CHECK(z.auto_calibrate.value_or(false));
  const auto z2 = daw::json::from_json<ReserveZone>(daw::json::to_json(z));
  CHECK(z2.reactive_req == z.reactive_req);
  CHECK(z2.fault_level_base == z.fault_level_base);
  CHECK(z2.pilot_bus == z.pilot_bus);
  CHECK(z2.scr_min == z.scr_min);

  const std::string pj = R"({"uid": 1, "name": "p", "capacitor": "c1",
    "reserve_zones": ["rz"], "reactive_max": 40, "reactive_factor": 0.8,
    "reactive_cost": 1, "fault_level_max": 100, "fault_level_factor": 2,
    "xdpp": 0.25, "fault_level_cost": 3})";
  const auto p = daw::json::from_json<ReserveProvision>(pj);
  CHECK_FALSE(p.generator.has_value());
  CHECK(p.capacitor.has_value());
  CHECK(p.xdpp.value_or(0.0) == doctest::Approx(0.25));
  const auto p2 = daw::json::from_json<ReserveProvision>(daw::json::to_json(p));
  CHECK(p2.capacitor == p.capacitor);
  CHECK(p2.reactive_factor == p.reactive_factor);
  CHECK(p2.fault_level_max == p.fault_level_max);
  CHECK(p2.xdpp == p.xdpp);
  // an active-only provision keeps its generator spelling
  const auto pa = daw::json::from_json<ReserveProvision>(
      R"({"uid": 2, "name": "pa", "generator": "g1", "reserve_zones": [1]})");
  CHECK(pa.generator_id() == SingleId {Name {"g1"}});
}

TEST_CASE(
    "ReserveZone reactive requirement: opt-in, rows and bounds")  // NOLINT
{
  SUBCASE("no reactive field: no AC row or column")
  {
    const auto a = rac_build(rac_one_bus(R"(, "urreq": 20, "urcost": 100)"));
    const auto b = rac_build(rac_one_bus(R"(, "urreq": 20, "urcost": 100)",
                                         R"(, "reactive_max": 40)"));
    CHECK(a->li().get_numrows() == b->li().get_numrows());
    CHECK(a->li().get_numcols() == b->li().get_numcols());
    CHECK_FALSE(a->zone("rz").has_ac_requirement(AcQuantity::reactive));
    CHECK_FALSE(
        a->prov("p_g1")
            .lookup_ac_col(
                AcQuantity::reactive, a->scenario(), a->stage(), rac_bu1)
            .has_value());
    CHECK(a->li().get_obj_value() == doctest::Approx(b->li().get_obj_value()));
  }

  SUBCASE("generator + capacitor meet 80 MVAr: the bank covers the rest")
  {
    const auto b = rac_build(
        rac_one_bus(R"(, "reactive_req": 80, "reactive_cost": 10000)"));
    const auto& z = b->zone("rz");
    const auto row = z.lookup_ac_row(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(row.has_value());
    if (!row) {
      return;
    }
    const auto qg = b->prov("p_g1").lookup_ac_col(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    const auto qc = b->prov("p_c1").lookup_ac_col(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(qg.has_value());
    if (!qg) {
      return;
    }
    REQUIRE(qc.has_value());
    if (!qc) {
      return;
    }
    CHECK(b->li().get_coeff(*row, *qg) == doctest::Approx(1.0));
    CHECK(b->li().get_col_upp()[*qg] == doctest::Approx(50.0));  // qmax
    // only its column bound limits it: the calibration counts it in full
    CHECK(b->prov("p_g1")
              .ac_fixed_capability(AcQuantity::reactive,
                                   b->scenario().uid(),
                                   b->stage().uid(),
                                   rac_bu1,
                                   {})  // no online-share row: S alone
              .value_or(-1.0)
          == doctest::Approx(50.0));
    CHECK(b->sol(qg) == doctest::Approx(50.0));
    CHECK(b->sol(qc) == doctest::Approx(30.0));
    // q_c ≤ vmin²·K: K = 30 / 0.9025
    const auto& cap = b->system->elements<CapacitorLP>().front();
    const auto kcol = cap.capacity_col_at(b->stage());
    REQUIRE(kcol.has_value());
    if (!kcol) {
      return;
    }
    CHECK(b->sol(kcol) == doctest::Approx(30.0 / 0.9025).epsilon(1e-6));
    CHECK(z.ac_requirement(AcQuantity::reactive,
                           b->scenario().uid(),
                           b->stage().uid(),
                           rac_bu1)
              .value_or(-1.0)
          == doctest::Approx(80.0));
    // no absorption / fault-level requirement: no such column
    CHECK_FALSE(
        b->prov("p_g1")
            .lookup_ac_col(
                AcQuantity::reactive_absorb, b->scenario(), b->stage(), rac_bu1)
            .has_value());
  }

  SUBCASE("hard requirement: the row RHS, no served column")
  {
    const auto b = rac_build(rac_one_bus(R"(, "reactive_req": 60)"));
    const auto row = b->zone("rz").lookup_ac_row(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(row.has_value());
    if (!row) {
      return;
    }
    CHECK(b->li().get_row_low()[*row] == doctest::Approx(60.0));
  }

  SUBCASE("absorption: generator |qmin|, no capacitor")
  {
    const auto b = rac_build(
        rac_one_bus(R"(, "reactive_absorb_req": 20, "reactive_cost": 1000)"));
    const auto qa = b->prov("p_g1").lookup_ac_col(
        AcQuantity::reactive_absorb, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(qa.has_value());
    if (!qa) {
      return;
    }
    CHECK(b->li().get_col_upp()[*qa] == doctest::Approx(30.0));
    CHECK_FALSE(
        b->prov("p_c1")
            .lookup_ac_col(
                AcQuantity::reactive_absorb, b->scenario(), b->stage(), rac_bu1)
            .has_value());
  }

  SUBCASE("dynamic zone: the capacitor bank does not count")
  {
    const auto b = rac_build(rac_one_bus(
        R"(, "reactive_req": 80, "reactive_cost": 7, "reactive_kind": "dynamic")"));
    CHECK_FALSE(
        b->prov("p_c1")
            .lookup_ac_col(
                AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1)
            .has_value());
    // 50 from g1, 30 short at 7 $/MVAr-h: the dual is the shortage cost
    const auto row = b->zone("rz").lookup_ac_row(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(row.has_value());
    if (!row) {
      return;
    }
    CHECK(std::abs(b->li().get_row_dual()[*row]) == doctest::Approx(7.0));
  }

  SUBCASE("shortage cheaper than the bank: nothing built, dual = cost")
  {
    // annuity 1e6 $/MVAr-yr ≫ 5 $/MVAr-h × 1 h
    const auto b = rac_build(rac_one_bus(
        R"(, "reactive_req": 80, "reactive_cost": 5)", {}, {}, 1e6));
    const auto& cap = b->system->elements<CapacitorLP>().front();
    CHECK(b->sol(cap.capacity_col_at(b->stage())) == doctest::Approx(0.0));
    const auto row = b->zone("rz").lookup_ac_row(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(row.has_value());
    if (!row) {
      return;
    }
    CHECK(std::abs(b->li().get_row_dual()[*row]) == doctest::Approx(5.0));
  }

  SUBCASE("reactive_factor 0 disables; factor scales the coefficient")
  {
    const auto b =
        rac_build(rac_one_bus(R"(, "reactive_req": 80, "reactive_cost": 10000)",
                              R"(, "reactive_factor": 0.5)"));
    const auto row = b->zone("rz").lookup_ac_row(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    const auto qg = b->prov("p_g1").lookup_ac_col(
        AcQuantity::reactive, b->scenario(), b->stage(), rac_bu1);
    REQUIRE((row && qg));
    if (!row || !qg) {
      return;
    }
    CHECK(b->li().get_coeff(*row, *qg) == doctest::Approx(0.5));
    const auto c =
        rac_build(rac_one_bus(R"(, "reactive_req": 80, "reactive_cost": 10000)",
                              R"(, "reactive_factor": 0)"));
    CHECK_FALSE(
        c->prov("p_g1")
            .lookup_ac_col(
                AcQuantity::reactive, c->scenario(), c->stage(), rac_bu1)
            .has_value());
  }
}

TEST_CASE("ReserveZone reactive requirement: validation errors")  // NOLINT
{
  CHECK_THROWS(
      rac_build(rac_one_bus(R"(, "reactive_req": 1, "reactive_kind": "x")")));
  CHECK_THROWS(
      rac_build(rac_one_bus(R"(, "reactive_req": 1)", R"(, "xdpp": 0)")));
  CHECK_THROWS(
      rac_build(rac_one_bus(R"(, "reactive_req": 1)",
                            {},
                            R"(, {"uid": 3, "name": "both", "generator": 1,
                                   "capacitor": 1, "reserve_zones": [1]})")));
  ModelOptions mo;
  mo.ac_check_calibrate = "always";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(mo), std::invalid_argument);
  mo.ac_check_calibrate = "both";
  mo.ac_check_calibrate_zones = "all";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(mo), std::invalid_argument);
  mo.ac_check_calibrate_zones = "system";
  mo.ac_check_calibrate_margin = -1.0;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(mo), std::invalid_argument);
  mo.ac_check_calibrate_margin = 2.0;
  const auto c = AcCheckConfig::from(mo);
  CHECK(c.calibrate_voltage);
  CHECK(c.calibrate_strength);
  CHECK(c.calibrate_margin == doctest::Approx(2.0));
  CHECK_FALSE(c.calibrate_slack_q);  // opt-in
  mo.ac_check_calibrate_slack_q = true;
  CHECK(AcCheckConfig::from(mo).calibrate_slack_q);
}

namespace
{
/// Three buses: b1 synchronous g1 (40 MVA online, x''d 0.2 → 200 MVA),
/// b2 a 100 MW IBR (pv), b3 condenser candidate `sc` (pmax 0, expandable
/// MVA) and a grid-forming battery `bess`.  SCR_min 3 at the zone:
/// 300 MVA needed, 100 short.
std::string rac_strength(const std::string& bess_cost,
                         const std::string& bess_active = "1")
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "scale_objective": 1,
                       "demand_fail_cost": 1000}}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "strength",
    "bus_array": [{{"uid": 1, "name": "b1"}}, {{"uid": 2, "name": "b2"}},
                  {{"uid": 3, "name": "b3"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 30, "capacity": 40,
        "smax": 40}},
      {{"uid": 2, "name": "pv", "bus": 2, "gcost": 0, "capacity": 100}},
      {{"uid": 3, "name": "sc", "bus": 3, "gcost": 0, "pmax": 0,
        "capacity": 0, "expcap": 1, "expmod": 200, "capmax": 200,
        "annual_capcost": 8760}}
    ],
    "battery_array": [
      {{"uid": 1, "name": "bess", "bus": 3, "input_efficiency": 1,
        "output_efficiency": 1, "emin": 0, "emax": 100, "capacity": 100,
        "pmax_charge": 100, "pmax_discharge": 100}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": 50}}],
    "reserve_zone_array": [
      {{"uid": 1, "name": "sz", "scr_min": 3, "ibr_generators": ["pv"],
        "fault_level_cost": 100000}}
    ],
    "reserve_provision_array": [
      {{"uid": 1, "name": "p_g1", "generator": "g1",
        "reserve_zones": ["sz"]}},
      {{"uid": 2, "name": "p_sc", "generator": "sc",
        "reserve_zones": ["sz"]}},
      {{"uid": 3, "name": "p_bess", "battery": "bess", "active": {},
        "reserve_zones": ["sz"], "fault_level_max": 100,
        "fault_level_cost": {}}}
    ]
  }}
}})",
      bess_active,
      bess_cost);
}
}  // namespace

TEST_CASE("ReserveZone fault level: SCR term, condenser vs BESS")  // NOLINT
{
  constexpr auto fl = AcQuantity::fault_level;
  SUBCASE("expensive BESS provision: the condenser is built")
  {
    const auto b = rac_build(rac_strength("1000"));
    const auto& z = b->zone("sz");
    // requirement = SCR·IBR = 3·100 (fixed IBR on the RHS)
    CHECK(z.ac_requirement(fl, b->scenario().uid(), b->stage().uid(), rac_bu1)
              .value_or(-1.0)
          == doctest::Approx(300.0));
    const auto row = z.lookup_ac_row(fl, b->scenario(), b->stage(), rac_bu1);
    const auto rg =
        b->prov("p_g1").lookup_ac_col(fl, b->scenario(), b->stage(), rac_bu1);
    REQUIRE((row && rg));
    if (!row || !rg) {
      return;
    }
    CHECK(b->li().get_coeff(*row, *rg) == doctest::Approx(5.0));  // 1/0.2
    CHECK(b->sol(rg) == doctest::Approx(40.0));
    // condenser: 100 MVA short / 5 = 20 MVA
    const auto& gens = b->system->elements<GeneratorLP>();
    const auto& sc = gens[2];
    REQUIRE(sc.generator().name == "sc");
    CHECK(b->sol(sc.capacity_col_at(b->stage()))
          == doctest::Approx(20.0).epsilon(1e-6));
    const auto rb =
        b->prov("p_bess").lookup_ac_col(fl, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(rb.has_value());
    if (!rb || !row) {
      return;
    }
    CHECK(b->li().get_coeff(*row, *rb) == doctest::Approx(1.5));
    CHECK(b->sol(rb) == doctest::Approx(0.0));
  }
  SUBCASE("cheap grid-forming BESS: chosen instead")
  {
    const auto b = rac_build(rac_strength("0.1"));
    const auto rb =
        b->prov("p_bess").lookup_ac_col(fl, b->scenario(), b->stage(), rac_bu1);
    REQUIRE(rb.has_value());
    if (!rb) {
      return;
    }
    CHECK(b->sol(rb) == doctest::Approx(100.0 / 1.5).epsilon(1e-6));
    const auto& sc = b->system->elements<GeneratorLP>()[2];
    CHECK(b->sol(sc.capacity_col_at(b->stage())) == doctest::Approx(0.0));
  }
  SUBCASE("inactive provision: no column")
  {
    const auto b = rac_build(rac_strength("0.1", "0"));
    CHECK_FALSE(b->prov("p_bess")
                    .lookup_ac_col(fl, b->scenario(), b->stage(), rac_bu1)
                    .has_value());
  }
}

TEST_CASE(  // NOLINT
    "ReserveZone fault level: an IBR without pmax adds no SCR term")
{
  // The column of `pv` is open: its bound is the infinity of the solver
  // (1e20, 1e30, inf), not a size.  Read as one, the requirement was 3e20.
  auto text = rac_strength("1000");
  const std::string cap = R"("gcost": 0, "capacity": 100})";
  REQUIRE(text.contains(cap));
  text.replace(text.find(cap), cap.size(), R"("gcost": 0})");
  for (const auto& solver : solver_test::infinity_solvers()) {
    CAPTURE(solver);
    const auto b = rac_build(text, /*ac=*/false, solver);
    CHECK(b->zone("sz")
              .ac_requirement(AcQuantity::fault_level,
                              b->scenario().uid(),
                              b->stage().uid(),
                              rac_bu1)
              .value_or(-1.0)
          == doctest::Approx(0.0));
  }
}

namespace
{
/// Analytic 2-bus case (p.u. on 100 MVA): b1 slack at 1.0, line j0.1,
/// purely reactive load Q_L = 60 MVAr at b2 (vmin 0.95), expandable
/// capacitor at b2.  Without support V2 = (1 + √(1 − 4·0.06))/2 =
/// 0.9359; the exact need at V_min is Q_c·V_min² = Q_L − V_min(1 −
/// V_min)/X = 60 − 47.5 = 12.5 MVAr.
std::string rac_two_bus(const std::string& opts, const std::string& zones)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "ac_check": "report"{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "two_bus",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2", "vmin_pu": 0.95}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 100,
        "vset": 1.0}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d2", "bus": 2, "lmax": 0, "qload": 60}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
        "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100}}
    ],
    "capacitor_array": [
      {{"uid": 1, "name": "c2", "bus": 2, "capacity": 0, "expcap": 1,
        "expmod": 100, "capmax": 100, "annual_capcost": 10}}
    ]{}
  }}
}})",
      opts,
      zones);
}
}  // namespace

TEST_CASE("AC calibration: analytic 2-bus reactive requirement")  // NOLINT
{
  const auto b = rac_build(
      rac_two_bus(R"(, "ac_check_calibrate": "voltage")", {}), /*ac=*/true);
  REQUIRE(b->error.empty());
  REQUIRE(b->stats.has_value());
  const auto st = b->stats.value_or(AcCheckStats {});
  CHECK(st.calibration_converged);
  CHECK(st.calibration_passes == 1);
  // no reserve zone in the case: one system-wide zone
  const auto& z = b->zone("ac_system");
  CHECK(
      z.ac_requirement(
           AcQuantity::reactive, b->scenario().uid(), b->stage().uid(), rac_bu1)
          .value_or(-1.0)
      == doctest::Approx(12.5).epsilon(1e-6));
  const auto& cap = b->system->elements<CapacitorLP>().front();
  CHECK(b->sol(cap.capacity_col_at(b->stage()))
        == doctest::Approx(12.5 / 0.9025).epsilon(1e-6));
  // the AC check of the re-solved plan holds V2 at V_min
  const auto& bus2 = b->system->elements<BusLP>()[1];
  CHECK(bus2.ac_voltage(b->scenario(), b->stage(), rac_bu1).value_or(-1.0)
        == doctest::Approx(0.95).epsilon(1e-6));
  CHECK(st.vmin == doctest::Approx(0.95).epsilon(1e-6));
}

TEST_CASE("AC calibration: zone rule")  // NOLINT
{
  // a reserve zone with g1 → its requirement is calibrated, the bank is
  // attached to it (its bus is not a provision bus: every zone)
  const std::string rz = R"(,
    "reserve_zone_array": [{"uid": 1, "name": "rz", "urreq": 0}],
    "reserve_provision_array": [
      {"uid": 1, "name": "p_g1", "generator": "g1", "reserve_zones": [1]}
    ])";
  SUBCASE("reserve zones present: the case's zones")
  {
    const auto b = rac_build(
        rac_two_bus(R"(, "ac_check_calibrate": "voltage")", rz), /*ac=*/true);
    REQUIRE(b->error.empty());
    CHECK(b->zone("rz").auto_calibrate());
    CHECK(b->zone("rz")
              .ac_requirement(AcQuantity::reactive,
                              b->scenario().uid(),
                              b->stage().uid(),
                              rac_bu1)
              .value_or(-1.0)
          == doctest::Approx(12.5).epsilon(1e-6));
    CHECK(b->system->elements<ReserveZoneLP>().size() == 1);
    CHECK_NOTHROW(std::ignore = b->prov("c2_acq"));
  }
  SUBCASE("forced system-wide zone")
  {
    const auto b = rac_build(rac_two_bus(R"(, "ac_check_calibrate": "voltage",
        "ac_check_calibrate_zones": "system")",
                                         rz),
                             /*ac=*/true);
    REQUIRE(b->error.empty());
    CHECK(b->system->elements<ReserveZoneLP>().size() == 2);
    CHECK_FALSE(b->zone("rz").has_ac_requirement(AcQuantity::reactive));
    CHECK(b->zone("ac_system")
              .ac_requirement(AcQuantity::reactive,
                              b->scenario().uid(),
                              b->stage().uid(),
                              rac_bu1)
              .value_or(-1.0)
          == doctest::Approx(12.5).epsilon(1e-6));
  }
  SUBCASE("explicit: nothing added, nothing calibrated")
  {
    const auto b = rac_build(rac_two_bus(R"(, "ac_check_calibrate": "voltage",
        "ac_check_calibrate_zones": "explicit")",
                                         rz),
                             /*ac=*/true);
    REQUIRE(b->error.empty());
    CHECK(b->system->elements<ReserveZoneLP>().size() == 1);
    CHECK_FALSE(b->zone("rz").has_ac_requirement(AcQuantity::reactive));
    REQUIRE(b->stats.has_value());
    const auto st = b->stats.value_or(AcCheckStats {});
    CHECK(st.calibration_converged);
    CHECK(st.calibration_raises == 0);
  }
  SUBCASE("an explicit reactive zone wins; calibration only raises")
  {
    const std::string ez = R"(,
      "reserve_zone_array": [{"uid": 1, "name": "vz", "reactive_req": 20,
        "reactive_cost": 1000, "auto_calibrate": true}],
      "reserve_provision_array": [
        {"uid": 1, "name": "p_c2", "capacitor": "c2", "reserve_zones": [1]}
      ])";
    const auto b = rac_build(
        rac_two_bus(R"(, "ac_check_calibrate": "voltage")", ez), /*ac=*/true);
    REQUIRE(b->error.empty());
    CHECK(b->system->elements<ReserveZoneLP>().size() == 1);
    // 20 ≥ 12.5 already: V2 > V_min, no raise
    REQUIRE(b->stats.has_value());
    const auto st = b->stats.value_or(AcCheckStats {});
    CHECK(st.calibration_raises == 0);
    CHECK(b->zone("vz")
              .ac_requirement(AcQuantity::reactive,
                              b->scenario().uid(),
                              b->stage().uid(),
                              rac_bu1)
              .value_or(-1.0)
          == doctest::Approx(20.0));
  }
  SUBCASE("ac_check off: no zone added, LP unchanged")
  {
    auto text = rac_two_bus(R"(, "ac_check_calibrate": "voltage")", {});
    const auto pos = text.find(R"("ac_check": "report")");
    text.replace(pos, 20, R"("ac_check": "off"   )");
    const auto b = rac_build(text);
    CHECK(b->system->elements<ReserveZoneLP>().empty());
  }
}

namespace
{
/// `rac_two_bus` with three equal blocks (each needs 12.5 MVAr).
std::string rac_two_bus_3blk(const std::string& opts)
{
  auto text = rac_two_bus(opts, {});
  const std::string blk = R"("block_array": [{"uid": 1, "duration": 1}])";
  const auto pb = text.find(blk);
  REQUIRE(pb != std::string::npos);
  text.replace(pb,
               blk.size(),
               R"("block_array": [{"uid": 1, "duration": 1},
      {"uid": 2, "duration": 1}, {"uid": 3, "duration": 1}])");
  const std::string cnt = R"("count_block": 1)";
  const auto pc = text.find(cnt);
  REQUIRE(pc != std::string::npos);
  text.replace(pc, cnt.size(), R"("count_block": 3)");
  return text;
}

/// Files of `dir` whose name starts with `prefix`.
int count_files(const std::filesystem::path& dir, std::string_view prefix)
{
  int n = 0;
  std::error_code ec;
  for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
    if (e.path().filename().string().starts_with(prefix)) {
      ++n;
    }
  }
  return n;
}
}  // namespace

TEST_CASE("AC calibration: the blocks the check solves")  // NOLINT
{
  const auto req = [](const RacBuilt& b, int blk)
  {
    return b.zone("ac_system")
        .ac_requirement(AcQuantity::reactive,
                        b.scenario().uid(),
                        b.stage().uid(),
                        make_uid<Block>(blk))
        .value_or(0.0);
  };
  SUBCASE("all: every block is sized")
  {
    const auto b = rac_build(rac_two_bus_3blk(R"(, "ac_check_calibrate":
        "voltage", "ac_check_blocks": "all")"),
                             /*ac=*/true);
    REQUIRE(b->error.empty());
    REQUIRE(b->stats.has_value());
    CHECK(b->stats.value_or(AcCheckStats {}).calibration_converged);
    for (const int blk : {1, 2, 3}) {
      CHECK(req(*b, blk) == doctest::Approx(12.5).epsilon(1e-6));
    }
  }
  SUBCASE("selected: only the representative blocks are sized")
  {
    const auto b = rac_build(rac_two_bus_3blk(R"(, "ac_check_calibrate":
        "voltage", "ac_check_blocks": "selected",
        "ac_check_block_selectors": "uids", "ac_check_block_uids": "2")"),
                             /*ac=*/true);
    REQUIRE(b->error.empty());
    REQUIRE(b->stats.has_value());
    CHECK(b->stats.value_or(AcCheckStats {}).calibration_converged);
    CHECK(req(*b, 1) == doctest::Approx(0.0));
    CHECK(req(*b, 2) == doctest::Approx(12.5).epsilon(1e-6));
    CHECK(req(*b, 3) == doctest::Approx(0.0));
  }
}

TEST_CASE("AC calibration: off by default")  // NOLINT
{
  SUBCASE("ac_check without ac_check_calibrate: no zone, no calibration")
  {
    const auto b = rac_build(rac_two_bus({}, {}), /*ac=*/true);
    REQUIRE(b->error.empty());
    REQUIRE(b->stats.has_value());
    const auto st = b->stats.value_or(AcCheckStats {});
    CHECK(st.calibration_passes == 0);
    CHECK(st.calibration_raises == 0);
    CHECK_FALSE(st.calibration_converged);
    CHECK(b->system->elements<ReserveZoneLP>().empty());
    CHECK(count_files(b->planning.options.output_directory.value_or(""),
                      "ac_check_calibration_")
          == 0);
    // no support: V2 stays at the analytic (1 + √0.76)/2
    CHECK(st.vmin
          == doctest::Approx((1.0 + std::sqrt(0.76)) / 2.0).epsilon(1e-4));
  }
  SUBCASE("ac_check_calibrate = off is the same")
  {
    const auto b = rac_build(
        rac_two_bus(R"(, "ac_check_calibrate": "off")", {}), /*ac=*/true);
    REQUIRE(b->error.empty());
    const auto st = b->stats.value_or(AcCheckStats {});
    CHECK(st.calibration_passes == 0);
    CHECK(b->system->elements<ReserveZoneLP>().empty());
  }
  SUBCASE("calibrating writes the calibration log")
  {
    const auto b = rac_build(
        rac_two_bus(R"(, "ac_check_calibrate": "voltage")", {}), /*ac=*/true);
    REQUIRE(b->error.empty());
    CHECK(count_files(b->planning.options.output_directory.value_or(""),
                      "ac_check_calibration_")
          == 1);
  }
  SUBCASE("the calibration log follows output_format, same values")
  {
    // The log carries text columns (zone, bus, quantity): the CSV is read
    // back with the general output reader, typed like the Parquet table
    // (the strict `csv_read_table` is for numeric model input only).
    const auto run = [](std::string_view format) -> std::filesystem::path
    {
      auto text = rac_two_bus(R"(, "ac_check_calibrate": "voltage")", {});
      const std::string anchor = R"("annual_discount_rate": 0.0,)";
      const auto at = text.find(anchor);
      REQUIRE(at != std::string::npos);
      text.insert(at + anchor.size(),
                  std::format(R"( "output_format": "{}",)"
                              R"( "output_compression": "zstd",)",
                              format));
      const auto b = rac_build(text, /*ac=*/true);
      REQUIRE(b->error.empty());
      const std::filesystem::path stem =
          std::filesystem::path(
              b->planning.options.output_directory.value_or(""))
          / std::format("ac_check_calibration_s{}_p{}",
                        b->system->scene().uid(),
                        b->system->phase().uid());
      return stem;
    };
    const auto pq_read = parquet_read_table(run("parquet"));
    REQUIRE(pq_read.has_value());
    const auto pq = pq_read.value_or(nullptr);
    REQUIRE(pq != nullptr);
    // The double columns are pinned: a deficit column of all zeros would
    // otherwise sniff as integer and the DoubleArray cast below would fail.
    const SchemaOverrides csv_types {
        {.name = "before", .type = ColumnType::float64},
        {.name = "after", .type = ColumnType::float64},
        {.name = "deficit", .type = ColumnType::float64}};
    const auto csv_read = read_csv_output_table(run("csv"), csv_types);
    REQUIRE(csv_read.has_value());
    const auto csv = csv_read.value_or(nullptr);
    REQUIRE(csv != nullptr);
    REQUIRE(pq->num_rows() > 0);
    REQUIRE(pq->num_rows() == csv->num_rows());
    CHECK(pq->schema()->field_names() == csv->schema()->field_names());
    const auto doubles = [](const ArrowTable& t, const std::string& name)
    {
      std::vector<double> out;
      const auto col = t->GetColumnByName(name);
      REQUIRE(col != nullptr);
      for (const auto& chunk : col->chunks()) {
        const auto arr = std::static_pointer_cast<arrow::DoubleArray>(chunk);
        for (int64_t i = 0; i < arr->length(); ++i) {
          out.push_back(arr->Value(i));
        }
      }
      return out;
    };
    const auto strings = [](const ArrowTable& t, const std::string& name)
    {
      std::vector<std::string> out;
      const auto col = t->GetColumnByName(name);
      REQUIRE(col != nullptr);
      for (const auto& chunk : col->chunks()) {
        const auto arr = std::static_pointer_cast<arrow::StringArray>(chunk);
        for (int64_t i = 0; i < arr->length(); ++i) {
          out.emplace_back(arr->GetView(i));
        }
      }
      return out;
    };
    for (const auto* const name : {"before", "after", "deficit"}) {
      CAPTURE(name);
      const auto a = doubles(pq, name);
      const auto b = doubles(csv, name);
      REQUIRE(a.size() == b.size());
      for (std::size_t i = 0; i < a.size(); ++i) {
        CHECK(a[i] == doctest::Approx(b[i]).epsilon(1e-12));
      }
    }
    CHECK(strings(pq, "bus") == strings(csv, "bus"));
    CHECK(strings(pq, "quantity") == strings(csv, "quantity"));
  }
}

TEST_CASE("AC calibration: a continuous bank counts first")  // NOLINT
{
  // b2 also holds an existing continuous bank (switched, no integer
  // steps, ac_check_shunt_dispatch = auto) of 5 MVAr: it gives 5·0.9025
  // = 4.5125 MVAr at V_min, the virtual SVC only the rest (7.9875), so
  // the requirement stays at the analytic 12.5 MVAr (the bank's fixed
  // capability + the SVC deficit), not 4.5125 + 12.5.
  auto text = rac_two_bus(R"(, "ac_check_calibrate": "voltage",
      "ac_check_blocks": "all", "ac_check_shunt_dispatch": "auto")",
                          {});
  const std::string c2 = R"("annual_capcost": 10})";
  const auto pc = text.find(c2);
  REQUIRE(pc != std::string::npos);
  text.replace(pc,
               c2.size(),
               R"("annual_capcost": 10},
      {"uid": 2, "name": "cf", "bus": 2, "capacity": 5, "switched": true,
       "integer_steps": false, "vmin_pu": 0.95, "vmax_pu": 1.05})");
  const auto b = rac_build(text, /*ac=*/true);
  REQUIRE(b->error.empty());
  REQUIRE(b->stats.has_value());
  const auto st = b->stats.value_or(AcCheckStats {});
  CHECK(st.calibration_converged);
  CHECK(b->zone("ac_system")
            .ac_requirement(AcQuantity::reactive,
                            b->scenario().uid(),
                            b->stage().uid(),
                            rac_bu1)
            .value_or(-1.0)
        == doctest::Approx(12.5).epsilon(1e-4));
  const auto& cap = b->system->elements<CapacitorLP>().front();
  REQUIRE(cap.capacitor().name == "c2");
  CHECK(b->sol(cap.capacity_col_at(b->stage()))
        == doctest::Approx((12.5 - (5.0 * 0.9025)) / 0.9025).epsilon(1e-4));
  CHECK(st.vmin == doctest::Approx(0.95).epsilon(1e-4));
}

TEST_CASE("AC calibration: a MIP re-optimizes its fixed plan")  // NOLINT
{
  // c2 in integer 5 MVAr modules.  The plan is first re-solved through
  // SystemLP::resolve, whose post-MIP polish fixes the integer columns
  // (0 modules); the calibration re-solve must release them: 12.5 MVAr
  // at V_min needs ⌈12.5/0.9025/5⌉ = 3 modules.
  auto text = rac_two_bus(R"(, "ac_check_calibrate": "voltage")", {});
  const std::string mod = R"("expcap": 1,
        "expmod": 100)";
  const auto pm = text.find(mod);
  REQUIRE(pm != std::string::npos);
  text.replace(pm, mod.size(), R"("expcap": 5, "expmod": 20,
        "integer_expmod": true)");
  const auto b = rac_build(text);
  auto first = b->system->resolve(SolverOptions {});
  REQUIRE(first.has_value());
  REQUIRE(first.value_or(-1) == 0);
  MESSAGE(
      std::format("plan fixed after the first solve: {}", b->li().mip_fixed()));
  const auto st = ac_check_refine(*b->system, SolverOptions {});
  REQUIRE(st.has_value());
  const auto stats = st.value_or(AcCheckStats {});
  CHECK(stats.calibration_converged);
  CHECK(stats.calibration_passes >= 1);
  const auto& cap = b->system->elements<CapacitorLP>().front();
  CHECK(b->sol(cap.capacity_col_at(b->stage()))
        == doctest::Approx(15.0).epsilon(1e-6));
  CHECK(stats.vmin >= 0.95 - 1e-4);
}
