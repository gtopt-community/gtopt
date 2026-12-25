// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_irrigation_maule_savings.cpp
 * @brief     Maule 2025 savings/return and DOH-Enel agreements — LP rows
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One small LP per mechanism of the Colbún–Pehuenche–JVRM 2025–2035
 * savings/return agreement and of the DOH–Enel upper-portion seasonal
 * agreement (design: docs/irrigation/analysis/
 * maule_savings_2025_design.md).  The rows are written exactly as
 * `scripts/gtopt_expand/templates/maule_savings.tampl` renders them;
 * only existing primitives (FlowRight, VolumeRight with saving_rate /
 * reset_month / reset_value / bound_rule, UserConstraint with scope and
 * penalty) are used.
 *
 * Fixture: monthly stages of one 100 h block (λ·dur = 0.36 hm³ per
 * m³/s).  Armerillo is a fixed inflow into a drain junction; COLBUN
 * and LMAULE are reservoirs; qa105 is rewarded, as in the Maule model.
 */

#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr Real kHours = 100.0;
constexpr Real kLam = 0.0036 * kHours;  // hm3 per m3/s over one stage

[[nodiscard]] Simulation make_months(const std::vector<MonthType>& months)
{
  Simulation sim;
  for (std::size_t i = 0; i < months.size(); ++i) {
    sim.block_array.push_back({
        .uid = Uid {static_cast<int>(i) + 1},
        .duration = kHours,
    });
    sim.stage_array.push_back({
        .uid = Uid {static_cast<int>(i) + 1},
        .first_block = i,
        .count_block = 1,
        .month = months[i],
    });
  }
  sim.scenario_array = {
      {
          .uid = Uid {1},
      },
  };
  return sim;
}

/// Mini Maule: Armerillo inflow (uid 1) into ARM (drain); COLBUN
/// (reservoir uid 1, inflow uid 2, turbine to a 100 $/MWh thermal
/// competitor, spill to a drain); LMAULE (reservoir uid 2, no flows);
/// INV (reservoir uid 3, inflow uid 3, turbine uid 2, spill to drain).
struct Fixture
{
  std::string arm_inflow {"100"};
  std::string colbun_inflow {"0"};
  Real colbun_eini {50.0};
  Real colbun_emax {100.0};
  Real colbun_turbine_fmax {0.0};
  Real lmaule_eini {500.0};
  std::string inv_inflow {"0"};
  Real inv_eini {0.0};
  Real inv_emax {10.0};
  Real inv_turbine_fmax {0.0};
  Real demand {0.0};
  std::string qa_uvalue {"10"};  ///< qa105 reward schedule
  std::string flow_rights;  ///< extra flow_right_array entries (leading ,)
  std::string volume_rights;  ///< volume_right_array entries
  std::vector<std::string> constraints;  ///< "expression" or full object
};

[[nodiscard]] std::string uc_array(const std::vector<std::string>& ucs)
{
  std::string out;
  int uid = 1;
  for (const auto& uc : ucs) {
    if (!out.empty()) {
      out += ',';
    }
    if (uc.starts_with('{')) {
      out +=
          std::format(R"({{"uid":{},"name":"uc{}",{})", uid, uid, uc.substr(1));
    } else {
      out += std::format(
          R"({{"uid":{},"name":"uc{}","expression":"{}"}})", uid, uid, uc);
    }
    ++uid;
  }
  return out;
}

[[nodiscard]] std::string system_json(const Fixture& f)
{
  return std::format(
      R"({{"name":"maule_savings",
 "bus_array":[{{"uid":1,"name":"b1"}}],
 "demand_array":[{{"uid":1,"name":"d1","bus":1,"lmax":{0},"capacity":{0}}}],
 "generator_array":[
   {{"uid":1,"name":"g_colbun","bus":1,"gcost":0,"capacity":1000}},
   {{"uid":2,"name":"g_inv","bus":1,"gcost":0,"capacity":1000}},
   {{"uid":3,"name":"thermal","bus":1,"gcost":100,"capacity":1000}}],
 "junction_array":[
   {{"uid":1,"name":"ARM","drain":true}},
   {{"uid":2,"name":"COL"}},
   {{"uid":3,"name":"DOWN","drain":true}},
   {{"uid":4,"name":"LM"}},
   {{"uid":5,"name":"INVJ"}}],
 "flow_array":[
   {{"uid":1,"name":"arm","junction":1,"discharge":{1}}},
   {{"uid":2,"name":"col_in","junction":2,"discharge":{2}}},
   {{"uid":3,"name":"inv_in","junction":5,"discharge":{3}}}],
 "waterway_array":[
   {{"uid":1,"name":"col_gen","junction_a":2,"junction_b":3,"fmin":0,"fmax":{4}}},
   {{"uid":2,"name":"inv_gen","junction_a":5,"junction_b":3,"fmin":0,"fmax":{5}}}],
 "reservoir_array":[
   {{"uid":1,"name":"COLBUN","junction":2,"capacity":{6},"emin":0,"emax":{6},
     "eini":{7},"spill_junction":3,"spillway_cost":0}},
   {{"uid":2,"name":"LMAULE","junction":4,"capacity":1500,"emin":0,
     "emax":1500,"eini":{8}}},
   {{"uid":3,"name":"INV","junction":5,"capacity":{9},"emin":0,"emax":{9},
     "eini":{10},"spill_junction":3,"spillway_cost":0}}],
 "turbine_array":[
   {{"uid":1,"name":"t_colbun","waterway":1,"generator":1,"production_factor":1}},
   {{"uid":2,"name":"t_inv","waterway":2,"generator":2,"production_factor":1}}],
 "flow_right_array":[
   {{"uid":1,"name":"maule_resolucion_105","purpose":"irrigation",
     "direction":-1,"target":0,"fmax":1000,"uvalue":{14}}}{11}],
 "volume_right_array":[{12}],
 "user_constraint_array":[{13}]}})",
      f.demand,
      f.arm_inflow,
      f.colbun_inflow,
      f.inv_inflow,
      f.colbun_turbine_fmax,
      f.inv_turbine_fmax,
      f.colbun_emax,
      f.colbun_eini,
      f.lmaule_eini,
      f.inv_emax,
      f.inv_eini,
      f.flow_rights,
      f.volume_rights,
      uc_array(f.constraints),
      f.qa_uvalue);
}

class Solved
{
public:
  Solved(const Fixture& f, const std::vector<MonthType>& months)
      : m_sys_(gtopt::test_json::system_from_json(system_json(f)))
      , m_sim_(make_months(months))
      , m_opts_(make_options())
      , m_sim_lp_(m_sim_, m_opts_)
      , m_sys_lp_(m_sys_, m_sim_lp_)
  {
    auto&& lp = m_sys_lp_.linear_interface();
    const auto result = lp.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value_or(-1) == 0);
    const auto sol = lp.get_col_sol();
    m_sol_.assign(sol.begin(), sol.end());
  }

  /// Value of (class, uid, attr) at stage `stage` (1-based, 1 block).
  [[nodiscard]] Real get(std::string_view cls,
                         int uid,
                         std::string_view attr,
                         int stage) const
  {
    const auto& sc = m_sys_lp_.system_context();
    const auto col = sc.find_ampl_col(cls,
                                      Uid {uid},
                                      attr,
                                      make_uid<Scenario>(1),
                                      make_uid<Stage>(stage),
                                      make_uid<Block>(stage));
    REQUIRE(col.has_value());
    if (!col) {
      return 0.0;
    }
    // get_col_sol() is already in physical units.
    return m_sol_[*col];
  }

private:
  static PlanningOptionsLP make_options()
  {
    PlanningOptions popts;
    popts.model_options.demand_fail_cost = 1000.0;
    popts.model_options.scale_objective = 1.0;
    popts.model_options.use_single_bus = true;
    return PlanningOptionsLP(popts);
  }

  System m_sys_;
  Simulation m_sim_;
  PlanningOptionsLP m_opts_;
  SimulationLP m_sim_lp_;
  SystemLP m_sys_lp_;
  std::vector<double> m_sol_;
};

// Rights of the savings account (as maule_savings.tson renders them).
// uid 2 = deposit s, 3 = return r, 4 = spill deduction d, 5 = slack e.
[[nodiscard]] std::string savings_flow_rights(std::string_view dep_fmax,
                                              std::string_view ret_fmax,
                                              std::string_view dep_fmin = "0",
                                              std::string_view spill_fmax = "0",
                                              std::string_view ret_fmin = "0")
{
  return std::format(
      R"(,{{"uid":2,"name":"maule_ahorro_deposito","purpose":"irrigation",
   "direction":-1,"fmin":{},"fmax":{}}},
  {{"uid":3,"name":"maule_ahorro_devolucion","purpose":"irrigation",
   "direction":-1,"fmin":{},"fmax":{}}},
  {{"uid":4,"name":"maule_ahorro_descuento_vertimiento",
   "purpose":"irrigation","direction":-1,"fmax":{}}},
  {{"uid":5,"name":"maule_ahorro_vertimiento_no_descontado",
   "purpose":"irrigation","direction":-1,"target":0,"fmax":{},
   "uvalue":-10}})",
      dep_fmin,
      dep_fmax,
      ret_fmin,
      ret_fmax,
      spill_fmax,
      spill_fmax);
}

[[nodiscard]] std::string savings_account(std::string_view emax,
                                          std::string_view saving_rate,
                                          Real eini = 0.0,
                                          std::string_view extra = {})
{
  return std::format(
      R"({{"uid":1,"name":"maule_vol_ahorro","purpose":"irrigation",
   "eini":{},"emax":{},"fmax":5000,"saving_rate":{},
   "use_state_variable":true,"reset_month":"may","reset_value":0.0{}}})",
      eini,
      emax,
      saving_rate,
      extra);
}

constexpr std::string_view kStageSum = "sum{b in stage} dur[b] * ";

[[nodiscard]] std::string armerillo_row()
{
  // maule_armerillo_105 with the savings hooks (+ s left, + r right).
  return std::format(
      R"({{"expression":"{0}flow_right('maule_resolucion_105').flow + {0}flow_right('maule_ahorro_deposito').flow <= {0}flow('arm').flow + {0}flow_right('maule_ahorro_devolucion').flow","scope":"stage"}})",
      kStageSum);
}

[[nodiscard]] std::vector<std::string> savings_rows(
    std::string_view saving_stages,
    std::string_view curve_rows,
    bool spill = false)
{
  std::vector<std::string> rows {
      armerillo_row(),
      std::format(
          "volume_right('maule_vol_ahorro').saving = 0.98 * "
          "flow_right('maule_ahorro_deposito').flow, for(stage in {{{}}})",
          saving_stages),
      std::string {"volume_right('maule_vol_ahorro').extraction = "
                   "flow_right('maule_ahorro_devolucion').flow + "
                   "flow_right('maule_ahorro_descuento_vertimiento').flow"},
  };
  if (!curve_rows.empty()) {
    rows.emplace_back(curve_rows);
  }
  if (spill) {
    rows.push_back(std::format(
        "flow_right('maule_ahorro_descuento_vertimiento').flow + "
        "flow_right('maule_ahorro_vertimiento_no_descontado').flow = "
        "reservoir('COLBUN').drain, for(stage in {{{}}})",
        saving_stages));
  }
  return rows;
}

using enum MonthType;

}  // namespace

TEST_CASE("Maule savings - deposit, return and May expiry")  // NOLINT
{
  // Sep, Oct save a forced 30 m3/s (fmin = fmax); Jan returns at most
  // pct·curve = 0.02·200 = 4 m3/s; May resets the balance to 0.
  //   deposit = 0.98·30·0.36 = 10.584 hm3 per saving stage
  //   balance after Oct = 21.168; Jan return 4 → 1.44 hm3 → 19.728 left
  //   May: no carry-over → balance 0.
  Fixture f;
  f.arm_inflow = "[[[100],[100],[20],[20]]]";
  f.flow_rights = savings_flow_rights(
      "[[30],[30],[0],[0]]", "[[0],[0],[4],[0]]", "[[30],[30],[0],[0]]");
  f.volume_rights = savings_account("250", "[[60],[140],[0],[0]]");
  f.constraints = savings_rows("1, 2", "");
  const Solved s(f, {september, october, january, may});

  constexpr Real dep = 0.98 * 30.0 * kLam;
  CHECK(s.get("volume_right", 1, "energy", 1) == doctest::Approx(dep));
  CHECK(s.get("volume_right", 1, "energy", 2) == doctest::Approx(2 * dep));
  // The return is capped by pct·curve, not by the balance.
  CHECK(s.get("flow_right", 3, "flow", 3) == doctest::Approx(4.0));
  CHECK(s.get("volume_right", 1, "energy", 3)
        == doctest::Approx((2 * dep) - (4.0 * kLam)));
  // qa105 rides on Armerillo + return in January ...
  CHECK(s.get("flow_right", 1, "flow", 3) == doctest::Approx(24.0));
  // ... and on Armerillo − saving in September.
  CHECK(s.get("flow_right", 1, "flow", 1) == doctest::Approx(70.0));
  // No carry-over after 30 April.
  CHECK(s.get("volume_right", 1, "eini", 4) == doctest::Approx(0.0));
  CHECK(s.get("volume_right", 1, "energy", 4) == doctest::Approx(0.0));
  CHECK(s.get("flow_right", 3, "flow", 4) == doctest::Approx(0.0));
}

TEST_CASE("Maule savings - return limited by the balance")  // NOLINT
{
  // One saving stage of 5 m3/s → 1.764 hm3; January return allowed up
  // to 20 m3/s (7.2 hm3) but only the balance is there: r = 1.764/0.36.
  Fixture f;
  f.arm_inflow = "[[[100],[20]]]";
  f.flow_rights = savings_flow_rights("[[5],[0]]", "[[0],[20]]", "[[5],[0]]");
  f.volume_rights = savings_account("250", "[[60],[0]]");
  f.constraints = savings_rows("1", "");
  const Solved s(f, {september, january});

  constexpr Real dep = 0.98 * 5.0 * kLam;
  CHECK(s.get("flow_right", 3, "flow", 2) == doctest::Approx(dep / kLam));
  CHECK(s.get("volume_right", 1, "energy", 2) == doctest::Approx(0.0));
  // Mass balance: Σ deposits − Σ withdrawals = final balance.
  CHECK((0.98 * s.get("flow_right", 2, "flow", 1) * kLam)
            - (s.get("flow_right", 3, "flow", 2) * kLam)
        == doctest::Approx(s.get("volume_right", 1, "energy", 2)));
}

TEST_CASE("Maule savings - season cap and Res. 105 curve")  // NOLINT
{
  // The season volume (emax = 3 hm3) caps the account: a forced
  // deposit above it is infeasible, one below it fits, and the deposit
  // row qa105 + s <= 60 (September curve) still holds.
  Fixture f;
  f.arm_inflow = "[[[100]]]";
  f.flow_rights = savings_flow_rights("[[60]]", "[[0]]", "[[10]]");
  f.volume_rights = savings_account("3.0", "[[60]]");
  f.constraints = savings_rows("1",
                               "flow_right('maule_resolucion_105').flow + "
                               "flow_right('maule_ahorro_deposito').flow <= "
                               "60, for(stage in {1})");
  // 10 m3/s · 0.98 · 0.36 = 3.528 hm3 > emax 3: infeasible unless the
  // spill deduction drains it; with no spill the LP must be infeasible.
  const auto sys = gtopt::test_json::system_from_json(system_json(f));
  const auto sim = make_months({september});
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  const PlanningOptionsLP opts(popts);
  SimulationLP sim_lp(sim, opts);
  SystemLP sys_lp(sys, sim_lp);
  const auto result = sys_lp.linear_interface().resolve();
  CHECK_FALSE((result.has_value() && result.value_or(-1) == 0));

  // Within the cap: s = 8 → 2.8224 hm3 ≤ 3, qa105 = 52 (curve 60 − 8).
  Fixture g = f;
  g.flow_rights = savings_flow_rights("[[60]]", "[[0]]", "[[8]]");
  const Solved s(g, {september});
  CHECK(s.get("volume_right", 1, "energy", 1)
        == doctest::Approx(0.98 * 8.0 * kLam));
  CHECK(s.get("flow_right", 1, "flow", 1) == doctest::Approx(52.0));
}

TEST_CASE(
    "Maule savings - Colbun spill deducted, slack only when empty")  // NOLINT
{
  // COLBUN full (eini = emax = 100), inflow 10 m3/s, no turbine: it
  // spills 10 m3/s.  Forced deposit 30 → 10.584 hm3 ≥ 3.6 hm3 spilled:
  // d = 10, e = 0.
  Fixture f;
  f.colbun_eini = 100.0;
  f.colbun_inflow = "10";
  f.arm_inflow = "[[[100]]]";
  f.flow_rights = savings_flow_rights("[[30]]", "[[0]]", "[[30]]", "[[1000]]");
  f.volume_rights = savings_account("250", "[[60]]");
  f.constraints = savings_rows("1", "", /*spill=*/true);
  const Solved s(f, {september});
  CHECK(s.get("reservoir", 1, "drain", 1) == doctest::Approx(10.0));
  CHECK(s.get("flow_right", 4, "flow", 1) == doctest::Approx(10.0));
  CHECK(s.get("flow_right", 5, "flow", 1) == doctest::Approx(0.0));
  CHECK(s.get("volume_right", 1, "energy", 1)
        == doctest::Approx(((0.98 * 30.0) - 10.0) * kLam));

  // Deposit 2 m3/s (0.7056 hm3) cannot absorb a 10 m3/s spill: the
  // deduction empties the account and the slack takes the rest.
  Fixture g = f;
  g.flow_rights = savings_flow_rights("[[2]]", "[[0]]", "[[2]]", "[[1000]]");
  const Solved t(g, {september});
  CHECK(t.get("volume_right", 1, "energy", 1) == doctest::Approx(0.0));
  CHECK(t.get("flow_right", 4, "flow", 1) == doctest::Approx(0.98 * 2.0));
  CHECK(t.get("flow_right", 5, "flow", 1)
        == doctest::Approx(10.0 - (0.98 * 2.0)));
}

TEST_CASE("Maule savings - Colbun keeps 50 hm3 of room")  // NOLINT
{
  // COLBUN 100 hm3, eini 90, inflow 50 m3/s (18 hm3), no outlet but the
  // spill.  Room row: V_colbun − V_ahorro <= 100 − 50 = 50 at the
  // block end.  No savings → Colbún must spill down to 50 hm3.
  Fixture f;
  f.colbun_eini = 90.0;
  f.colbun_inflow = "50";
  f.flow_rights = savings_flow_rights("[[60]]", "[[0]]");
  f.volume_rights = savings_account("250", "[[60]]");
  f.constraints = savings_rows("1", "");
  f.constraints.emplace_back(
      "reservoir('COLBUN').volume - volume_right('maule_vol_ahorro').energy"
      " <= 50, for(stage in {1})");
  const Solved s(f, {september});
  CHECK(s.get("reservoir", 1, "energy", 1) <= doctest::Approx(50.0));
  CHECK(s.get("reservoir", 1, "energy", 1)
            - s.get("volume_right", 1, "energy", 1)
        <= doctest::Approx(50.0));
}

TEST_CASE("Maule deficit caps - 1 Sep snapshot of Laguna del Maule")  // NOLINT
{
  // Snapshot VR provisioned in September by a step bound_rule on
  // LMAULE (0 below 800, 100 at/above); the October row
  //   qa105 <= 100 + (140 − 100)/100 · snapshot
  // caps qa105 at 100 (deficit caps) or 140 (Res. 105 curve).
  const auto run = [](Real lmaule)
  {
    Fixture f;
    f.arm_inflow = "500";
    f.lmaule_eini = lmaule;
    f.volume_rights =
        R"({"uid":1,"name":"maule_vol_lmaule_1sep","purpose":"irrigation",
   "eini":0,"emax":100,"fmax":0,"use_state_variable":true,
   "reset_month":"september","reset_at_start":true,"bound_rule":{"reservoir":"LMAULE",
   "segments":[{"volume":0,"slope":0,"constant":0},
               {"volume":800,"slope":0,"constant":100}]}})";
    f.constraints = {
        "flow_right('maule_resolucion_105').flow <= 100 + 0.4 * "
        "volume_right('maule_vol_lmaule_1sep').energy, for(stage in {2})",
        "flow_right('maule_resolucion_105').flow <= 140",
    };
    const Solved s(f, {september, october});
    return std::pair {s.get("volume_right", 1, "energy", 2),
                      s.get("flow_right", 1, "flow", 2)};
  };
  SUBCASE("799.9 hm3: caps active")
  {
    const auto [flag, qa] = run(799.9);
    CHECK(flag == doctest::Approx(0.0));
    CHECK(qa == doctest::Approx(100.0));
  }
  SUBCASE("800 hm3: Res. 105 curve")
  {
    const auto [flag, qa] = run(800.0);
    CHECK(flag == doctest::Approx(100.0));
    CHECK(qa == doctest::Approx(140.0));
  }
  SUBCASE("800.1 hm3: Res. 105 curve")
  {
    const auto [flag, qa] = run(800.1);
    CHECK(flag == doctest::Approx(100.0));
    CHECK(qa == doctest::Approx(140.0));
  }
}

TEST_CASE("Maule Volumen Pehuenche - 1.6 factor below 422.3 m")  // NOLINT
{
  // March return r forced at 10 m3/s; the Melado+CMNA share 0.2362 of
  // it is compensated from the Pehuenche account (eini 10 hm3).  With
  // COLBUN at/above V(422.3) = 60 hm3 the factor-1.0 column is open;
  // below, only the factor-1.6 column is.
  const auto run = [](Real colbun)
  {
    Fixture f;
    f.arm_inflow = "100";
    f.colbun_eini = colbun;
    f.flow_rights = std::string {savings_flow_rights("0", "10", "0", "0", "10")}
        + R"(,{"uid":6,"name":"maule_ahorro_peh_compensacion_cota_alta",
   "purpose":"irrigation","direction":-1,"fmax":2.362,
   "bound_rule":{"reservoir":"COLBUN","segments":[
     {"volume":0,"slope":0,"constant":0},
     {"volume":60,"slope":0,"constant":1000}]}},
  {"uid":7,"name":"maule_ahorro_peh_compensacion_cota_baja",
   "purpose":"irrigation","direction":-1,"fmax":2.362})";
    f.volume_rights = savings_account("250", "0", 50.0) + R"(,
  {"uid":2,"name":"maule_vol_ahorro_pehuenche","purpose":"irrigation",
   "eini":10,"emax":250,"fmax":5000,"saving_rate":0,
   "use_state_variable":true,"reset_month":"may","reset_value":0.0})";
    f.constraints = {
        armerillo_row(),
        "volume_right('maule_vol_ahorro').extraction = "
        "flow_right('maule_ahorro_devolucion').flow",
        "volume_right('maule_vol_ahorro_pehuenche').extraction = 1.0 * "
        "flow_right('maule_ahorro_peh_compensacion_cota_alta').flow + 1.6 * "
        "flow_right('maule_ahorro_peh_compensacion_cota_baja').flow",
        "flow_right('maule_ahorro_peh_compensacion_cota_alta').flow + "
        "flow_right('maule_ahorro_peh_compensacion_cota_baja').flow = "
        "0.2362 * flow_right('maule_ahorro_devolucion').flow",
    };
    const Solved s(f, {march});
    return s.get("volume_right", 2, "energy", 1);
  };
  constexpr Real comp = 0.2362 * 10.0 * kLam;  // 0.85032 hm3
  // Above the level the LP may still pick the 1.6 column (both are
  // open); the factor-1.0 column is the cheaper one for the account
  // only when the account is binding, so check the closed side.
  CHECK(run(30.0) == doctest::Approx(10.0 - (1.6 * comp)));
  CHECK(run(30.0) < 10.0 - comp);
  CHECK(run(80.0) >= doctest::Approx(10.0 - (1.6 * comp)));
}

TEST_CASE("Maule Volumen Pehuenche - balance stays non-negative")  // NOLINT
{
  // Pehuenche account eini 0.5 hm3 cannot cover 0.2362·10·0.36 =
  // 0.85 hm3 of compensation: the Laguna del Maule complement q_lm
  // carries the rest.
  Fixture f;
  f.arm_inflow = "100";
  f.flow_rights = std::string {savings_flow_rights("0", "10", "0", "0", "10")}
      + R"(,{"uid":6,"name":"maule_ahorro_peh_compensacion",
   "purpose":"irrigation","direction":-1,"fmax":2.362},
  {"uid":7,"name":"maule_ahorro_peh_complemento_lmaule",
   "purpose":"irrigation","direction":-1,"fmax":10})";
  f.volume_rights = savings_account("250", "0", 50.0) + R"(,
  {"uid":2,"name":"maule_vol_ahorro_pehuenche","purpose":"irrigation",
   "eini":0.5,"emax":250,"fmax":5000,"saving_rate":0,
   "use_state_variable":true,"reset_month":"may","reset_value":0.0})";
  f.constraints = {
      armerillo_row(),
      "volume_right('maule_vol_ahorro').extraction = "
      "flow_right('maule_ahorro_devolucion').flow",
      "volume_right('maule_vol_ahorro_pehuenche').extraction = 1.0 * "
      "flow_right('maule_ahorro_peh_compensacion').flow",
      "flow_right('maule_ahorro_peh_compensacion').flow + "
      "flow_right('maule_ahorro_peh_complemento_lmaule').flow = "
      "0.2362 * flow_right('maule_ahorro_devolucion').flow",
  };
  const Solved s(f, {january});
  CHECK(s.get("volume_right", 2, "energy", 1) >= -1e-9);
  CHECK(s.get("flow_right", 6, "flow", 1) <= doctest::Approx(0.5 / kLam));
  CHECK(s.get("flow_right", 6, "flow", 1) + s.get("flow_right", 7, "flow", 1)
        == doctest::Approx(2.362));
}

TEST_CASE(
    "Maule savings - Colbun 422.3 m target excludes the savings")  // NOLINT
{
  // September stage: demand 50 MW served by the COLBUN turbine (free)
  // or thermal (100 $/MWh).  COLBUN eini 90, V(422.3) = 40 hm3, forced
  // savings deposit 30 m3/s (10.584 hm3).  The soft end-of-stage row
  //   efin(COLBUN) − efin(ahorro) >= 40
  // keeps 40 + 10.584 hm3 in Colbún: the savings do not count.
  Fixture f;
  f.colbun_eini = 90.0;
  f.colbun_turbine_fmax = 1000.0;
  f.demand = 1000.0;
  f.arm_inflow = "100";
  f.flow_rights = savings_flow_rights("30", "0", "30");
  f.volume_rights = savings_account("250", "60");
  f.constraints = savings_rows("1", "");
  f.constraints.emplace_back(
      "{\"expression\":\"reservoir('COLBUN').efin - "
      "volume_right('maule_vol_ahorro').efin >= 40, for(stage in {1})\","
      "\"scope\":\"stage\",\"penalty\":1e7}");
  const Solved s(f, {september});
  const Real sav = 0.98 * 30.0 * kLam;
  CHECK(s.get("volume_right", 1, "energy", 1) == doctest::Approx(sav));
  CHECK(s.get("reservoir", 1, "energy", 1) == doctest::Approx(40.0 + sav));
}

TEST_CASE("DOH-Enel - ordinary generation volume ledger")  // NOLINT
{
  // Remaining-rights ledger of 2 hm3 charged by an electric extraction
  // right worth 10 per m3/s·h: two window stages of 100 h, at most
  // 2/0.36 m3/s·stage in total.
  Fixture f;
  f.flow_rights =
      R"(,{"uid":2,"name":"maule_gasto_normal_elec","purpose":"generation",
   "direction":-1,"target":0,"fmax":30,"uvalue":10})";
  f.volume_rights =
      R"({"uid":1,"name":"maule_doh_enel_gen_ordinaria","purpose":"generation",
   "eini":2,"emax":2,"fmax":1000,"forfeit":true,"use_state_variable":true,
   "reset_month":"april"})";
  f.constraints = {
      "volume_right('maule_doh_enel_gen_ordinaria').extraction = "
      "flow_right('maule_gasto_normal_elec').flow, for(stage in {1, 2})",
      // the reward on qa105 is irrelevant here
      "flow_right('maule_resolucion_105').flow <= 0",
  };
  const Solved s(f, {april, may, june});
  const Real used =
      (s.get("flow_right", 2, "flow", 1) + s.get("flow_right", 2, "flow", 2))
      * kLam;
  CHECK(used == doctest::Approx(2.0));
  // Outside the window the agreement does not bind: full 30 m3/s.
  CHECK(s.get("flow_right", 2, "flow", 3) == doctest::Approx(30.0));
}

TEST_CASE("DOH-Enel - mixed-use volume counts turbined water only")  // NOLINT
{
  // La Invernada full (10 hm3) with a 100 m3/s inflow: it spills.  The
  // mixed-use row asks 5 hm3 of TURBINED release; the turbine is capped
  // at 10 m3/s (3.6 hm3), so the soft row has a 1.4 hm3 slack even
  // though far more than 5 hm3 leaves through the spillway.
  Fixture f;
  f.inv_inflow = "100";
  f.inv_eini = 10.0;
  f.inv_turbine_fmax = 10.0;
  f.demand = 1000.0;  // a load for the turbined energy
  f.constraints = {
      "flow_right('maule_resolucion_105').flow <= 0",
      "{\"expression\":\"sum{b in stage} dur[b] * 0.0036 * "
      "waterway('inv_gen').flow >= 5, for(stage in {1})\","
      "\"scope\":\"stage\",\"penalty\":1e6}",
  };
  const Solved s(f, {february});
  CHECK(s.get("waterway", 2, "flow", 1) == doctest::Approx(10.0));
  CHECK(s.get("reservoir", 3, "drain", 1) > 50.0);
  // The spill does not count: the soft row is short by 5 - 3.6 hm3.
  CHECK(5.0 - (s.get("waterway", 2, "flow", 1) * kLam) == doctest::Approx(1.4));
}

TEST_CASE(  // NOLINT
    "Maule savings - exogenous return taken in calendar order, costs inert")
{
  // Balance 5 hm3 (eini); the irrigators' schedule asks 10 m3/s in
  // Jan, Feb, Mar (3.6 hm3 each, 10.8 in total).  The return right is
  // soft-fixed (target = fmax = 10) with a shortfall cost that falls
  // with time (3, 2, 1 x 1e6 $/hm3 · 0.0036).  Whatever qa105 is
  // worth, the LP must return 3.6 in Jan, 1.4 in Feb and 0 in Mar.
  const auto run = [](Real qa_value)
  {
    Fixture f;
    f.arm_inflow = "[[[5],[50],[500]]]";  // Armerillo value differs by month
    f.flow_rights = std::format(
        R"(,{{"uid":2,"name":"maule_ahorro_deposito","purpose":"irrigation",
   "direction":-1,"fmax":0}},
  {{"uid":3,"name":"maule_ahorro_devolucion","purpose":"irrigation",
   "direction":-1,"target":10,"fmax":10,
   "fcost":[[10800],[7200],[3600]]}},
  {{"uid":4,"name":"maule_ahorro_descuento_vertimiento",
   "purpose":"irrigation","direction":-1,"fmax":0}})");
    f.volume_rights = savings_account("250", "0", 5.0);
    f.constraints = {
        armerillo_row(),
        "volume_right('maule_vol_ahorro').extraction = "
        "flow_right('maule_ahorro_devolucion').flow + "
        "flow_right('maule_ahorro_descuento_vertimiento').flow",
        std::format("flow_right('maule_resolucion_105').flow <= {}", 1000),
    };
    // qa105 reward per month: the value the LP would chase if it
    // could time the withdrawals.
    f.qa_uvalue =
        std::format("[[{}],[{}],[{}]]", qa_value, 2 * qa_value, 4 * qa_value);
    return system_json(f);
  };
  const auto solve = [](const std::string& json)
  {
    auto sys = gtopt::test_json::system_from_json(json);
    const auto sim = make_months({january, february, march});
    PlanningOptions popts;
    popts.model_options.scale_objective = 1.0;
    popts.model_options.use_single_bus = true;
    const PlanningOptionsLP opts(popts);
    SimulationLP sim_lp(sim, opts);
    SystemLP sys_lp(sys, sim_lp);
    auto&& lp = sys_lp.linear_interface();
    const auto result = lp.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value_or(-1) == 0);
    const auto& sc = sys_lp.system_context();
    std::vector<double> ret;
    for (int t = 1; t <= 3; ++t) {
      const auto col = sc.find_ampl_col("flow_right",
                                        Uid {3},
                                        "flow",
                                        make_uid<Scenario>(1),
                                        make_uid<Stage>(t),
                                        make_uid<Block>(t));
      REQUIRE(col.has_value());
      ret.push_back(col ? lp.get_col_sol()[*col] * kLam : 0.0);
    }
    return ret;
  };
  for (const Real value : {1.0, 100.0, 1000.0}) {
    CAPTURE(value);
    const auto ret = solve(run(value));
    CHECK(ret[0] == doctest::Approx(3.6));
    CHECK(ret[1] == doctest::Approx(1.4));
    CHECK(ret[2] == doctest::Approx(0.0));
  }
}

namespace
{

/// One January stage of four 25 h blocks (100 h, λ·dur = 0.36 hm3/m3s).
[[nodiscard]] Simulation make_january_blocks()
{
  Simulation sim;
  for (int b = 0; b < 4; ++b) {
    sim.block_array.push_back({
        .uid = Uid {b + 1},
        .duration = 25.0,
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 4,
          .month = MonthType::january,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {1},
      },
  };
  return sim;
}

struct ReleaseResult
{
  std::vector<double> flow;  ///< per block [m3/s]
  double colbun_efin {0.0};
  double obj {0.0};  ///< physical objective [$]
};

/// Physical savings release out of COLBUN (junction uid 2): a
/// stage_uniform FlowRight soft-fixed at `rate`, with a block-varying
/// demand and thermal cost the LP would like to shape it to.
[[nodiscard]] ReleaseResult solve_release(Real rate,
                                          Real colbun_eini,
                                          Real thermal_scale,
                                          std::string_view savings_extra = {})
{
  Fixture f;
  f.colbun_eini = colbun_eini;
  f.colbun_turbine_fmax = 1000.0;
  f.demand = 50.0;
  f.flow_rights = std::format(
      R"(,{{"uid":3,"name":"maule_ahorro_devolucion","purpose":"irrigation",
   "direction":-1,"junction_a":2,"flow_mode":"stage_uniform",
   "target":{0},"fmax":{0},"fcost":1e7}})",
      rate);
  f.volume_rights = savings_account("250", "0", 100.0, savings_extra);
  f.constraints = {
      "volume_right('maule_vol_ahorro').extraction = "
      "flow_right('maule_ahorro_devolucion').flow",
      "flow_right('maule_resolucion_105').flow <= 0",
  };
  auto json = system_json(f);
  // Block-varying thermal cost (×thermal_scale): the incentive to shape.
  const auto pos = json.find(R"("gcost":100)");
  REQUIRE(pos != std::string::npos);
  json.replace(pos,
               11,
               std::format(R"("gcost":[[{},{},{},{}]])",
                           1 * thermal_scale,
                           50 * thermal_scale,
                           5 * thermal_scale,
                           500 * thermal_scale));
  const auto sys = gtopt::test_json::system_from_json(json);
  const auto sim = make_january_blocks();
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  popts.model_options.demand_fail_cost = 1000.0;
  const PlanningOptionsLP opts(popts);
  SimulationLP sim_lp(sim, opts);
  SystemLP sys_lp(sys, sim_lp);
  auto&& lp = sys_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value_or(-1) == 0);
  const auto& sc = sys_lp.system_context();
  ReleaseResult out;
  out.obj = lp.get_obj_value();
  for (int b = 1; b <= 4; ++b) {
    const auto col = sc.find_ampl_col("flow_right",
                                      Uid {3},
                                      "flow",
                                      make_uid<Scenario>(1),
                                      make_uid<Stage>(1),
                                      make_uid<Block>(b));
    REQUIRE(col.has_value());
    out.flow.push_back(col ? lp.get_col_sol()[*col] : 0.0);
  }
  const auto efin = sc.find_ampl_col("reservoir",
                                     Uid {1},
                                     "efin",
                                     make_uid<Scenario>(1),
                                     make_uid<Stage>(1),
                                     make_uid<Block>(4));
  if (efin) {
    out.colbun_efin = lp.get_col_sol()[*efin];
  }
  return out;
}

}  // namespace

TEST_CASE(
    "Maule savings - physical release at a constant monthly rate")  // NOLINT
{
  // V_m = 1.8 hm3 in January (100 h) -> q_m = 5 m3/s in every block.
  constexpr Real vm = 1.8;
  constexpr Real qm = vm / kLam;
  const auto base = solve_release(qm, 50.0, 1.0);
  SUBCASE("same flow in every block, released volume = V_m")
  {
    double released = 0.0;
    for (const auto q : base.flow) {
      CHECK(q == doctest::Approx(qm));
      released += q * 25.0 * 0.0036;
    }
    CHECK(released == doctest::Approx(vm));
  }
  SUBCASE("cost perturbations do not reshape the release")
  {
    for (const Real scale : {0.01, 10.0, 100.0}) {
      CAPTURE(scale);
      const auto other = solve_release(qm, 50.0, scale);
      for (std::size_t b = 0; b < other.flow.size(); ++b) {
        CHECK(other.flow[b] == doctest::Approx(base.flow[b]));
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "Maule savings - ecost charged once per stage on the end balance")
{
  // The savings account (eini 100 hm3) releases V_m = 1.8 hm3 over four
  // 25 h blocks at 5 m3/s: balance 99.55, 99.1, 98.65, 98.2 hm3.  PLP
  // charges EconInvernCosto once per stage on the stage-final volume
  // (genpdmaule.f:529): ecost 100 $/hm3 x 98.2 hm3 = 9820 $.  The legacy
  // per_block mode charges every block: 100 x 395.5 = 39550 $.
  constexpr Real vm = 1.8;
  constexpr Real qm = vm / kLam;
  constexpr Real ecost = 100.0;
  const auto none = solve_release(qm, 50.0, 1.0);
  const auto stage = solve_release(qm, 50.0, 1.0, R"(,"ecost":100)");
  const auto block =
      solve_release(qm, 50.0, 1.0, R"(,"ecost":100,"ecost_mode":"per_block")");

  // The release is soft-fixed: ecost does not move it.
  for (std::size_t b = 0; b < none.flow.size(); ++b) {
    CHECK(stage.flow[b] == doctest::Approx(none.flow[b]));
    CHECK(block.flow[b] == doctest::Approx(none.flow[b]));
  }
  double balance = 100.0;
  double sum_balance = 0.0;
  for (const auto q : none.flow) {
    balance -= q * 25.0 * 0.0036;
    sum_balance += balance;
  }
  REQUIRE(balance == doctest::Approx(98.2));
  CHECK(stage.obj - none.obj == doctest::Approx(ecost * balance));
  CHECK(stage.obj - none.obj == doctest::Approx(9820.0));
  CHECK(block.obj - none.obj == doctest::Approx(ecost * sum_balance));
  CHECK(block.obj - none.obj == doctest::Approx(39550.0));
}

TEST_CASE("Maule savings - infeasible physical release is reported")  // NOLINT
{
  // COLBUN holds 1 hm3 (eini 1, no inflow): it cannot release the
  // 1.8 hm3 asked.  The LP stays optimal, releases what is there at one
  // constant rate, and the gap target - flow (FlowRight qeh vs target)
  // reports the shortfall.
  const auto res = solve_release(5.0, 1.0, 1.0);
  const double released = res.flow.front() * kLam;
  CHECK(released <= doctest::Approx(1.0));
  CHECK(5.0 - res.flow.front() > 1.0);  // visible shortfall
  for (const auto q : res.flow) {
    CHECK(q == doctest::Approx(res.flow.front()));
  }
}
