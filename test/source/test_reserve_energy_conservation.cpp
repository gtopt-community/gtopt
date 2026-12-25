// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reserve_energy_conservation.cpp
 * @brief     A reserve provision never creates or destroys energy in a
 *            storage (Battery, Reservoir, LngTerminal)
 *
 * Regression of the CEN PCP week (2026-12-18): a battery's DOWN
 * provision with `dr_energy_usage` added its expected deployment to the
 * state of charge with no bus term, and the battery discharged that
 * energy later: ~14 GWh a week created from nothing.  The invariants:
 *
 *  - structure: a reserve column with a coefficient in a storage balance
 *    row has one in a bus balance row too (the energy comes from or goes
 *    to the network);
 *  - solution: with one supplier and lossless storage, the energy the
 *    supplier produces equals the demand plus the storage's net gain.
 *
 * Hydro reserves are pure headroom on the turbine's generator: no reserve
 * column may enter a reservoir balance at all.  Helpers carry an `rec_`
 * prefix (unity builds).
 */
#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/battery_lp.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

/// Storage terms of the reserve columns found in a system LP.
struct RecTerms
{
  int storage_terms {0};  ///< (storage row, reserve col) pairs != 0
  int without_bus {0};  ///< of those, with no bus balance term
  int bus_terms {0};  ///< (bus row, reserve col) pairs != 0
};

/// Scan every storage of type @p StorageT: each reserve provision column
/// with a coefficient in one of its balance rows must also have one in
/// the (single) bus balance row of the same block.
template<typename StorageT>
[[nodiscard]] RecTerms rec_scan(SystemLP& sys)
{
  RecTerms out;
  const auto& li = sys.linear_interface();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& bus = sys.elements<BusLP>().front();
  for (const auto& stage : sys.phase().stages()) {
    const auto& brows = bus.balance_rows_at(scenario, stage);
    for (const auto& st : sys.elements<StorageT>()) {
      const auto* erows = st.find_energy_rows(scenario, stage);
      if (erows == nullptr) {
        continue;
      }
      for (const auto& block : stage.blocks()) {
        const auto buid = block.uid();
        const auto eit = erows->find(buid);
        const auto bit = brows.find(buid);
        if (eit == erows->end() || bit == brows.end()) {
          continue;
        }
        for (const auto& rp : sys.elements<ReserveProvisionLP>()) {
          for (const auto col :
               {rp.lookup_up_provision_col(scenario, stage, buid),
                rp.lookup_dn_provision_col(scenario, stage, buid)})
          {
            if (!col) {
              continue;
            }
            const bool in_bus = li.get_coeff(bit->second, *col) != 0.0;
            if (in_bus) {
              ++out.bus_terms;
            }
            if (li.get_coeff(eit->second, *col) == 0.0) {
              continue;
            }
            ++out.storage_terms;
            if (!in_bus) {
              ++out.without_bus;
            }
          }
        }
      }
    }
  }
  return out;
}

// ── Battery ─────────────────────────────────────────────────────────────

struct RecBess
{
  double eta {1.0};
  double usage_up {0.3};
  double usage_dn {0.5};
  double urreq {30.0};
  double drreq {30.0};
  double sustain {0.0};  ///< reserve_sustain_hours
  double efin {0.0};
};

/// One stage of three 1 h blocks, demand 50 MW, `g1` (50 $/MWh) the only
/// supplier; the battery (state variable, no standing loss) is the only
/// reserve provider.
std::string rec_bess_json(const RecBess& c)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1.0e5,
      "scale_objective": 1.0
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                    {{"uid": 3, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 3}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "rec_bess",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "capacity": 50}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 50, "capacity": 300}}
    ],
    "battery_array": [
      {{"uid": 1, "name": "bess", "bus": 1,
        "input_efficiency": {}, "output_efficiency": {},
        "annual_standing_loss": 0.0, "emin": 0, "emax": 200,
        "capacity": 200, "eini": 100, "pmax_charge": 100,
        "pmax_discharge": 100, "reserve_sustain_hours": {}, "efin": {},
        "reserve_energy_usage_up": {}, "reserve_energy_usage_down": {},
        "use_state_variable": true, "daily_cycle": false}}
    ],
    "reserve_zone_array": [{{"uid": 1, "name": "rz",
      "urreq": {}, "drreq": {}, "urcost": 1.0e4, "drcost": 1.0e4}}],
    "reserve_provision_array": [
      {{"uid": 1, "name": "rp_bess", "generator": "bess_gen",
        "reserve_zones": [1], "urmax": 1000, "drmax": 1000,
        "ur_provision_factor": 1, "dr_provision_factor": 1,
        "urcost": 1, "drcost": 1}}
    ]
  }}
}})",
      c.eta,
      c.eta,
      c.sustain,
      c.efin,
      c.usage_up,
      c.usage_dn,
      c.urreq,
      c.drreq);
}

struct RecBessSol
{
  double g1 {0.0};  ///< MWh over the stage
  double pc {0.0};
  double pd {0.0};
  double r_up {0.0};
  double r_dn {0.0};
  double eini {100.0};
  double efin {0.0};
  RecTerms terms {};
};

RecBessSol rec_bess_solve(const RecBess& c)
{
  PlanningLP plp(parse_planning_json(rec_bess_json(c)));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();

  RecBessSol r;
  r.terms = rec_scan<BatteryLP>(sys);
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const double dt = block.duration();
    for (const auto& g : sys.elements<GeneratorLP>()) {
      if (g.object().name != "g1") {
        continue;
      }
      const auto& cols = g.lookup_generation_cols(scenario, stage);
      if (const auto it = cols.find(buid); it != cols.end()) {
        r.g1 += sol[it->second] * dt;
      }
    }
    const auto& bat = sys.elements<BatteryLP>().front();
    r.pc += sol[bat.finp_cols_at(scenario, stage).at(buid)] * dt;
    r.pd += sol[bat.fout_cols_at(scenario, stage).at(buid)] * dt;
    r.efin = sol[bat.energy_cols_at(scenario, stage).at(buid)];
    const auto& rp = sys.elements<ReserveProvisionLP>().front();
    if (const auto col = rp.lookup_up_provision_col(scenario, stage, buid)) {
      r.r_up += sol[*col] * dt;
    }
    if (const auto col = rp.lookup_dn_provision_col(scenario, stage, buid)) {
      r.r_dn += sol[*col] * dt;
    }
  }
  return r;
}

// ── Hydro ───────────────────────────────────────────────────────────────

/// Reservoir + turbine generator offering up and down reserve; a thermal
/// backup.  One stage, two 1 h blocks.
constexpr std::string_view rec_hydro_json = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": true,
      "scale_objective": 1.0,
      "demand_fail_cost": 1000.0
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 1.0}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "rec_hydro",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "junction_array": [{"uid": 1, "name": "j_top"}, {"uid": 2, "name": "j_mid"}],
    "waterway_array": [
      {"uid": 1, "name": "ww_turb", "junction_a": "j_top",
       "junction_b": "j_mid", "fmin": 0.0, "fmax": 50.0},
      {"uid": 2, "name": "ww_river", "junction_a": "j_mid", "fmin": 0.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv", "junction": "j_top", "capacity": 100.0,
       "emin": 0.0, "emax": 100.0, "eini": 50.0,
       "flow_conversion_rate": 1.0}
    ],
    "flow_array": [
      {"uid": 1, "name": "inflow", "direction": 1, "junction": "j_top",
       "discharge": 5.0}
    ],
    "generator_array": [
      {"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0, "capacity": 50.0},
      {"uid": 2, "name": "g_thermal", "bus": 1, "gcost": 30.0,
       "capacity": 100.0}
    ],
    "turbine_array": [
      {"uid": 1, "name": "t", "waterway": "ww_turb",
       "generator": "g_hydro", "production_factor": 1.0}
    ],
    "demand_array": [{"uid": 1, "name": "d", "bus": 1, "capacity": 30.0}],
    "reserve_zone_array": [{"uid": 1, "name": "rz",
      "urreq": 10, "drreq": 10, "urcost": 1.0e4, "drcost": 1.0e4}],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_hydro", "generator": "g_hydro",
       "reserve_zones": [1], "urmax": 50, "drmax": 50,
       "ur_provision_factor": 1, "dr_provision_factor": 1,
       "urcost": 1, "drcost": 1}
    ]
  }
})";

// ── LNG ─────────────────────────────────────────────────────────────────

/// Tank (eini 200 m³) feeding `gas` (heat rate 1 m³/MWh, VOM 1 $/MWh);
/// `backup` 1000 $/MWh.  Up requirement 80 MW, sustain 2 h, half of the
/// up reserve deployed (`reserve_gas_usage` 0.5).
constexpr std::string_view rec_lng_json = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": true,
      "demand_fail_cost": 1.0e5,
      "scale_objective": 1.0
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "rec_lng",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 100}],
    "generator_array": [
      {"uid": 1, "name": "gas", "bus": 1, "gcost": 1, "capacity": 500},
      {"uid": 2, "name": "backup", "bus": 1, "gcost": 1000, "capacity": 500}
    ],
    "lng_terminal_array": [{
      "uid": 1, "name": "tank", "emin": 0, "emax": 10000, "eini": 200,
      "annual_standing_loss": 0, "use_state_variable": true,
      "delivery": 0,
      "generators": [{"generator": 1, "heat_rate": 1.0}],
      "reserve_sustain_hours": 2.0, "reserve_gas_usage": 0.5
    }],
    "reserve_zone_array": [{"uid": 1, "name": "rz",
      "urreq": 80, "drreq": 0, "urcost": 1.0e4, "drcost": 1.0e4}],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_gas", "generator": "gas",
       "reserve_zones": [1], "urmax": 200, "drmax": 200,
       "ur_provision_factor": 1, "dr_provision_factor": 1}
    ]
  }
})";

}  // namespace

TEST_CASE("Reserve energy: a battery's deployment is paid by the bus")
// NOLINT
{
  SUBCASE("asymmetric usage (down > up), lossless battery")
  {
    const auto r = rec_bess_solve(RecBess {});
    CHECK(r.r_dn == doctest::Approx(90.0));  // 30 MW x 3 h
    CHECK(r.r_up == doctest::Approx(90.0));
    // Structure: every SoC term of a reserve column has a bus term.
    CHECK(r.terms.storage_terms > 0);
    CHECK(r.terms.without_bus == 0);
    // Solution: g1 is the only supplier, so it produces the demand plus
    // whatever the battery gained — nothing comes from the reserve.
    CHECK(r.g1 == doctest::Approx(150.0 + (r.efin - r.eini)));
    // Battery energy balance with the deployment (eta = 1).
    CHECK(r.efin - r.eini
          == doctest::Approx(r.pc - r.pd + (0.5 * r.r_dn) - (0.3 * r.r_up)));
  }
  SUBCASE("down usage only: the stored deployment is bought from the bus")
  {
    const auto r = rec_bess_solve(RecBess {
        .usage_up = 0.0,
        .urreq = 0.0,
    });
    CHECK(r.r_dn == doctest::Approx(90.0));
    CHECK(r.terms.without_bus == 0);
    CHECK(r.g1 == doctest::Approx(150.0 + (r.efin - r.eini)));
  }
  SUBCASE("lossy battery: the battery never ends with energy no bus gave")
  {
    const auto r = rec_bess_solve(RecBess {
        .eta = 0.9,
    });
    CHECK(r.terms.without_bus == 0);
    // Losses only destroy energy: supply >= demand + net storage gain.
    CHECK(r.g1 >= 150.0 + (r.efin - r.eini) - 1e-6);
  }
  SUBCASE("no usage: no storage term at all")
  {
    const auto r = rec_bess_solve(RecBess {
        .usage_up = 0.0,
        .usage_dn = 0.0,
    });
    CHECK(r.terms.storage_terms == 0);
    CHECK(r.g1 == doctest::Approx(150.0 + (r.efin - r.eini)));
  }
  // What plexos2gtopt writes by default (--bess-energy-usage off): the
  // reserve holds energy (reserve_sustain_hours) and moves none.
  SUBCASE("sustain hours without usage: up reserve keeps T/eta_d MWh per MW")
  {
    const auto r = rec_bess_solve(RecBess {
        .eta = 0.8,
        .usage_up = 0.0,
        .usage_dn = 0.0,
        .sustain = 2.0,
    });
    CHECK(r.terms.storage_terms == 0);
    CHECK(r.terms.bus_terms == 0);
    CHECK(r.r_up == doctest::Approx(90.0));
    CHECK(r.r_dn == doctest::Approx(90.0));
    // e >= (2 / 0.8) * 30 = 75: only 25 of the 100 free MWh are sold.
    CHECK(r.efin == doctest::Approx(75.0));
    CHECK(r.g1 == doctest::Approx(150.0 - (25.0 * 0.8)));
  }
  SUBCASE("sustain hours without usage: down reserve keeps T*eta_c MWh room")
  {
    const auto r = rec_bess_solve(RecBess {
        .eta = 0.8,
        .usage_up = 0.0,
        .usage_dn = 0.0,
        .urreq = 0.0,
        .sustain = 2.0,
        .efin = 190.0,
    });
    CHECK(r.terms.storage_terms == 0);
    CHECK(r.terms.bus_terms == 0);
    // Last block ends at 190 of 200 MWh: r_dn <= 10 / (2 * 0.8) = 6.25.
    CHECK(r.efin == doctest::Approx(190.0));
    CHECK(r.r_dn == doctest::Approx(30.0 + 30.0 + 6.25));
  }
}

TEST_CASE("Reserve energy: hydro reserves never touch the reservoir")
// NOLINT
{
  PlanningLP plp(parse_planning_json(rec_hydro_json));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  const auto terms = rec_scan<ReservoirLP>(sys);
  // Reserve is headroom on the turbine's generator only.
  CHECK(terms.storage_terms == 0);

  const auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  double supply = 0.0;
  for (const auto& block : stage.blocks()) {
    for (const auto& g : sys.elements<GeneratorLP>()) {
      const auto& cols = g.lookup_generation_cols(scenario, stage);
      if (const auto it = cols.find(block.uid()); it != cols.end()) {
        supply += sol[it->second] * block.duration();
      }
    }
  }
  // Generation serves the demand exactly: reserves add no energy.
  CHECK(supply == doctest::Approx(60.0));
}

TEST_CASE("Reserve energy: LNG deployment gas reaches the bus")  // NOLINT
{
  PlanningLP plp(parse_planning_json(rec_lng_json));
  REQUIRE(plp.resolve().has_value());
  auto& sys = plp.systems().front().front();
  const auto terms = rec_scan<LngTerminalLP>(sys);
  CHECK(terms.storage_terms > 0);
  CHECK(terms.without_bus == 0);

  const auto& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  double gas = 0.0;
  double backup = 0.0;
  for (const auto& g : sys.elements<GeneratorLP>()) {
    const auto& cols = g.lookup_generation_cols(scenario, stage);
    if (const auto it = cols.find(buid); it != cols.end()) {
      (g.object().name == "gas" ? gas : backup) = sol[it->second];
    }
  }
  double r_up = 0.0;
  if (const auto col =
          sys.elements<ReserveProvisionLP>().front().lookup_up_provision_col(
              scenario, stage, buid))
  {
    r_up = sol[*col];
  }
  const auto& tank = sys.elements<LngTerminalLP>().front();
  const double volume = sol[tank.energy_cols_at(scenario, stage).at(buid)];
  // Gas out of the tank (heat rate 1) == energy the gas unit delivers.
  CHECK(200.0 - volume == doctest::Approx(gas + (0.5 * r_up)));
  // The bus balance: generation + deployment == demand.
  CHECK(gas + backup + (0.5 * r_up) == doctest::Approx(100.0));
}
