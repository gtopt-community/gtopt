// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Demand-side active-power reserve provisions (`ReserveProvision.demand`):
// up reserve bounded by served load (r_up <= load) and down reserve by
// demand headroom (r_dn + load <= lmax), co-optimised with generator
// reserves (Arroyo & Galiana 2005; Ribeiro et al. 2025).

#include <format>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "lp_names_helpers.hpp"

namespace
{

using namespace gtopt;

struct DemandReserveResult
{
  double obj {0.0};
  double g1 {0.0};
  double g2 {0.0};
  double load {0.0};
  double lambda {0.0};
  double r_g2_up {0.0};
  double r_g2_dn {0.0};
  double r_d_up {0.0};
  double r_d_dn {0.0};
  double up_req_dual {0.0};
  double dn_req_dual {0.0};
};

DemandReserveResult solve_case(const std::string& json)
{
  auto planning = parse_planning_json(json);
  PlanningLP planning_lp(std::move(planning),
                         test_support::names_on_flat_opts());
  auto status = planning_lp.resolve();
  REQUIRE(status.has_value());

  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();

  DemandReserveResult r;
  r.obj = li.get_obj_value();
  const auto& bus = sys.elements<BusLP>().front();
  r.lambda = dual[bus.balance_rows_at(scenario, stage).at(buid)];
  for (const auto& g : sys.elements<GeneratorLP>()) {
    const auto it = g.lookup_generation_cols(scenario, stage).find(buid);
    if (it == g.lookup_generation_cols(scenario, stage).end()) {
      continue;
    }
    if (g.object().name == "g1") {
      r.g1 = sol[it->second];
    } else if (g.object().name == "g2") {
      r.g2 = sol[it->second];
    }
  }
  const auto& dem = sys.elements<DemandLP>().front();
  r.load = sol[dem.load_cols_at(scenario, stage).at(buid)];
  for (const auto& rp : sys.elements<ReserveProvisionLP>()) {
    const auto up = rp.lookup_up_provision_col(scenario, stage, buid);
    const auto dn = rp.lookup_dn_provision_col(scenario, stage, buid);
    if (rp.object().name == "rp_g2") {
      r.r_g2_up = up ? sol[*up] : 0.0;
      r.r_g2_dn = dn ? sol[*dn] : 0.0;
    } else if (rp.object().name == "rp_d1") {
      r.r_d_up = up ? sol[*up] : 0.0;
      r.r_d_dn = dn ? sol[*dn] : 0.0;
    }
  }
  const auto& rz = sys.elements<ReserveZoneLP>().front();
  const auto& ur_rows =
      rz.urequirement_rows().at({scenario.uid(), stage.uid()});
  const auto& dr_rows =
      rz.drequirement_rows().at({scenario.uid(), stage.uid()});
  r.up_req_dual = dual[ur_rows.at(buid)];
  r.dn_req_dual = dual[dr_rows.at(buid)];
  return r;
}

}  // namespace

TEST_CASE("Demand reserve: served-load and lmax headroom bound up/down offers")
{
  const auto r = solve_case(R"({
  "options": {
    "model_options": {
      "use_single_bus": true,
      "demand_fail_cost": 100000.0,
      "scale_objective": 1.0
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "demand_reserve_headroom",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [
      {"uid": 1, "name": "d1", "bus": 1, "lmax": 100, "lmin": 0, "sink_price": 50}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "capacity": 100, "gcost": 20}
    ],
    "reserve_zone_array": [
      {"uid": 1, "name": "rz", "urreq": 30, "drreq": 20,
       "urcost": 5000, "drcost": 5000}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_d1", "demand": "d1", "reserve_zones": ["rz"],
       "urmax": 30, "drmax": 30, "ur_provision_factor": 1.0,
       "dr_provision_factor": 1.0, "urcost": 10, "drcost": 8}
    ]
  }
})");

  CHECK(r.g1 == doctest::Approx(80.0));
  CHECK(r.load == doctest::Approx(80.0));
  CHECK(r.r_d_up == doctest::Approx(30.0));
  CHECK(r.r_d_dn == doctest::Approx(20.0));
  CHECK(r.obj == doctest::Approx(-1940.0));
}

TEST_CASE("Demand reserve: co-optimised with generator reserve offers")
{
  const auto r = solve_case(R"({
  "options": {
    "model_options": {
      "use_single_bus": true,
      "demand_fail_cost": 100000.0,
      "scale_objective": 1.0
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "demand_reserve_merit_order",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [
      {"uid": 1, "name": "d1", "bus": 1, "lmax": 100, "lmin": 0, "sink_price": 50}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "capacity": 100, "gcost": 20},
      {"uid": 2, "name": "g2", "bus": 1, "pmax": 60, "capacity": 60, "gcost": 40}
    ],
    "reserve_zone_array": [
      {"uid": 1, "name": "rz", "urreq": 30, "drreq": 20,
       "urcost": 5000, "drcost": 5000}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g2", "generator": "g2", "reserve_zones": ["rz"],
       "urmax": 20, "drmax": 20, "ur_provision_factor": 1.0,
       "dr_provision_factor": 1.0, "urcost": 5, "drcost": 4},
      {"uid": 2, "name": "rp_d1", "demand": "d1", "reserve_zones": ["rz"],
       "urmax": 15, "drmax": 15, "ur_provision_factor": 1.0,
       "dr_provision_factor": 1.0, "urcost": 10, "drcost": 8}
    ]
  }
})");

  CHECK(r.g1 == doctest::Approx(80.0));
  CHECK(r.g2 == doctest::Approx(20.0));
  CHECK(r.load == doctest::Approx(100.0));
  CHECK(r.r_g2_up == doctest::Approx(20.0));
  CHECK(r.r_d_up == doctest::Approx(10.0));
  CHECK(r.r_g2_dn == doctest::Approx(20.0));
  CHECK(r.r_d_dn == doctest::Approx(0.0));
  CHECK(r.obj == doctest::Approx(-2320.0));
  CHECK(r.up_req_dual == doctest::Approx(10.0));
}

TEST_CASE("Demand reserve: validation rejects bad or ambiguous sources")
{
  const auto base = [](const std::string& prov)
  {
    return std::string {R"({
  "options": {"model_options": {"use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "bad_demand_reserve",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 50}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 50, "gcost": 20}],
    "reserve_zone_array": [{"uid": 1, "name": "rz", "urreq": 10}],
    "reserve_provision_array": [)"}
    + prov + "]}}";
  };

  SUBCASE("dangling demand reference")
  {
    Planning p = parse_planning_json(base(
        R"({"uid": 1, "name": "rp", "demand": "nope", "reserve_zones": ["rz"], "urmax": 10})"));
    const auto v = validate_planning(p);
    CHECK_FALSE(v.ok());
  }
  SUBCASE("both generator and demand")
  {
    Planning p = parse_planning_json(base(
        R"({"uid": 1, "name": "rp", "generator": "g1", "demand": "d1", "reserve_zones": ["rz"], "urmax": 10})"));
    const auto v = validate_planning(p);
    CHECK_FALSE(v.ok());
  }
}

namespace
{

/// One-bus demand-reserve case: served load (all tranches, Option C
/// offset included), the demand's up / down provisions and the objective.
struct DemandReserveServed
{
  bool solved {false};
  double obj {0.0};
  double served {0.0};
  std::vector<double> tranches {};
  double r_up {0.0};
  double r_dn {0.0};
};

DemandReserveServed solve_served_case(const std::string& demand,
                                      const std::string& zone,
                                      const std::string& provision,
                                      double gen_pmax,
                                      bool option_c)
{
  auto planning = parse_planning_json(std::format(R"({{
  "options": {{
    "model_options": {{
      "use_single_bus": true, "scale_objective": 1.0,
      "demand_fail_cost": 1000.0, "demand_fail_rhs_shift": {}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "demand_reserve_served",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "pmax": {}, "gcost": 20}}
    ],
    "reserve_zone_array": [{}],
    "reserve_provision_array": [{}]
  }}
}})",
                                                  option_c ? "true" : "false",
                                                  demand,
                                                  gen_pmax,
                                                  zone,
                                                  provision));
  PlanningLP planning_lp(std::move(planning));
  DemandReserveServed r;
  if (!planning_lp.resolve().has_value()) {
    return r;
  }
  r.solved = true;
  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  r.obj = li.get_obj_value();
  const auto& dem = sys.elements<DemandLP>().front();
  // served = Σ tranche columns + Option C offset (public accessors that
  // predate `served_load_terms`, so the test also builds on old code).
  r.served = dem.load_col_offset(scenario, stage, buid);
  const auto segs = dem.load_segment_cols(scenario, stage, buid);
  std::vector<ColIndex> cols(segs.begin(), segs.end());
  if (cols.empty()) {
    cols.push_back(dem.load_cols_at(scenario, stage).at(buid));
  }
  for (const auto c : cols) {
    r.served += sol[c];
    r.tranches.push_back(sol[c]);
  }
  const auto& rp = sys.elements<ReserveProvisionLP>().front();
  const auto up = rp.lookup_up_provision_col(scenario, stage, buid);
  const auto dn = rp.lookup_dn_provision_col(scenario, stage, buid);
  r.r_up = up ? sol[*up] : 0.0;
  r.r_dn = dn ? sol[*dn] : 0.0;
  return r;
}

}  // namespace

TEST_CASE(
    "Demand reserve: Option C and fail_segments keep physical served-load "
    "bounds")
{
  SUBCASE("Option C: r_up <= served, r_dn <= lmax - served")
  {
    // lmax 100 fully served (fcost 1000 > gcost 20).  The provision has
    // a 30 MW floor (urmin): before the fix `r_up <= load - lmax = 0`
    // made it infeasible.  Down: the zone asks 50 MW at a 10 $/MW
    // shortage price (cheaper than curtailing, 980 $/MW), so with no
    // headroom (served = lmax) r_dn = 0 and the shortage is paid; the
    // old row `r_dn + (load - lmax) <= lmax` let r_dn reach 2·lmax − load.
    const auto r = solve_served_case(
        R"({"uid": 1, "name": "d1", "bus": 1, "lmax": 100})",
        R"({"uid": 1, "name": "rz", "urreq": 30, "urcost": 5000,
            "drreq": 50, "drcost": 10})",
        R"({"uid": 1, "name": "rp_d1", "demand": "d1", "reserve_zones": ["rz"],
            "urmax": 30, "urmin": 30, "drmax": 100, "urcost": 1, "drcost": 1})",
        200.0,
        true);
    REQUIRE(r.solved);
    CHECK(r.served == doctest::Approx(100.0));
    CHECK(r.r_up == doctest::Approx(30.0));
    CHECK(r.r_dn == doctest::Approx(0.0));
    // 100·20 (energy) + 30·1 (r_up) + 50·10 (down shortage)
    CHECK(r.obj == doctest::Approx(2530.0));
  }

  SUBCASE("fail_segments K = 3: the bounds use the sum of the tranches")
  {
    // g1 serves only 50 MW of lmax 100; the cheapest tranche (50 MW at
    // 100 $/MWh) is curtailed whole, so served_0 = 0, served = 30 + 20.
    // Up: r_up <= served = 50 (old: <= served_0 = 0).  Down: r_dn <=
    // lmax − served = 50 (old: <= lmax − served_0 = 100); the zone asks
    // 70, the 20 MW gap is a 50 $/MW shortage (curtailing more costs at
    // least 200 − 20 = 180 $/MW).
    const auto r = solve_served_case(
        R"({"uid": 1, "name": "d1", "bus": 1, "lmax": 100,
            "fail_segments": [{"fraction": 0.5, "cost": 100},
                              {"fraction": 0.3, "cost": 200},
                              {"cost": 300}]})",
        R"({"uid": 1, "name": "rz", "urreq": 40, "urcost": 5000,
            "drreq": 70, "drcost": 50})",
        R"({"uid": 1, "name": "rp_d1", "demand": "d1", "reserve_zones": ["rz"],
            "urmax": 100, "drmax": 100, "urcost": 1, "drcost": 1})",
        50.0,
        false);
    REQUIRE(r.solved);
    REQUIRE(r.tranches.size() == 3);
    CHECK(r.tranches[0] == doctest::Approx(0.0));
    CHECK(r.tranches[1] == doctest::Approx(30.0));
    CHECK(r.tranches[2] == doctest::Approx(20.0));
    CHECK(r.served == doctest::Approx(50.0));
    CHECK(r.r_up == doctest::Approx(40.0));
    CHECK(r.r_dn == doctest::Approx(50.0));
    // 50·20 + 50·100 (tranche 1 curtailed) + 40·1 + 50·1 + 20·50
    CHECK(r.obj == doctest::Approx(7090.0));
  }

  SUBCASE("fail_segments K = 3 under Option C")
  {
    const auto r = solve_served_case(
        R"({"uid": 1, "name": "d1", "bus": 1, "lmax": 100,
            "fail_segments": [{"fraction": 0.5, "cost": 100},
                              {"fraction": 0.3, "cost": 200},
                              {"cost": 300}]})",
        R"({"uid": 1, "name": "rz", "urreq": 40, "urcost": 5000,
            "drreq": 70, "drcost": 50})",
        R"({"uid": 1, "name": "rp_d1", "demand": "d1", "reserve_zones": ["rz"],
            "urmax": 100, "drmax": 100, "urcost": 1, "drcost": 1})",
        50.0,
        true);
    REQUIRE(r.solved);
    CHECK(r.served == doctest::Approx(50.0));
    CHECK(r.r_up == doctest::Approx(40.0));
    CHECK(r.r_dn == doctest::Approx(50.0));
    CHECK(r.obj == doctest::Approx(7090.0));
  }

  SUBCASE("forced demand offers no up reserve")
  {
    // A forced load cannot be curtailed: r_up <= served − lmax = 0, and
    // the 30 MW requirement is a 50 $/MW shortage (old: r_up = 30).
    const auto r = solve_served_case(
        R"({"uid": 1, "name": "d1", "bus": 1, "lmax": 100, "forced": true})",
        R"({"uid": 1, "name": "rz", "urreq": 30, "urcost": 50})",
        R"({"uid": 1, "name": "rp_d1", "demand": "d1", "reserve_zones": ["rz"],
            "urmax": 30, "urcost": 1})",
        200.0,
        false);
    REQUIRE(r.solved);
    CHECK(r.served == doctest::Approx(100.0));
    CHECK(r.r_up == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx(2000.0 + 1500.0));
  }

  SUBCASE("Option C keeps the lmin floor of a single-tranche demand")
  {
    // lmin 60: at most 40 MW can be curtailed (r_up <= served − 60).
    // The Option C K = 1 column keeps the floor (lowb lmin − lmax, it
    // was −lmax, which dropped lmin).
    const auto r = solve_served_case(
        R"({"uid": 1, "name": "d1", "bus": 1, "lmax": 100, "lmin": 60})",
        R"({"uid": 1, "name": "rz", "urreq": 50, "urcost": 5000})",
        R"({"uid": 1, "name": "rp_d1", "demand": "d1", "reserve_zones": ["rz"],
            "urmax": 100, "urcost": 1})",
        200.0,
        true);
    REQUIRE(r.solved);
    CHECK(r.served == doctest::Approx(100.0));
    CHECK(r.r_up == doctest::Approx(40.0));
  }
}
