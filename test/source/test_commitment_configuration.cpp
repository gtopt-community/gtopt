// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_commitment_configuration.cpp
 * @brief     Configuration commitment: one status for several generators
 * @date      2026-12-20
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `Commitment.members` gives the fuel variants of one physical unit
 * (PLEXOS NEHUENCO_1_TG_DIE / _GNL_A, ...) ONE integer status y:
 *
 *   Σ_k u_{k,b} = y_b,   u_{k,b} ∈ [0, 1] continuous,
 *   pmin_k·u_{k,b} ≤ p_{k,b} ≤ pmax_k·u_{k,b},
 *   P_b = Σ_k p_{k,b}   (configuration output: ramps, commitment pmin)
 *
 * and the unit-level data (start / shutdown costs, min up / down, ...)
 * act on y.  Each case below has a fuel pair DIE (diesel, 100 $/MWh) /
 * GNL (LNG, 50 $/MWh) and an expensive peaker P (300 $/MWh, no
 * commitment) as the alternative.
 */

#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_commitment.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

struct CfgCase
{
  std::vector<double> demand {80.0};
  std::string die_gcost {"100"};
  std::string gnl_gcost {"50"};
  double die_pmax {100.0};
  double gnl_pmax {100.0};
  /// Extra fields of the GNL generator (leading comma).
  std::string gnl_extra {};
  /// Extra system members (e.g. a user_constraint_array), with a
  /// trailing comma.
  std::string extra {};
  /// JSON of the commitment_array entries (without brackets); last, so
  /// every designated initializer of a case ends with it.
  std::string commitments {};
};

[[nodiscard]] std::string cfg_json(const CfgCase& c)
{
  std::string blocks;
  std::string lmax;
  for (std::size_t i = 0; i < c.demand.size(); ++i) {
    blocks += std::format(
        R"({}{{"uid": {}, "duration": 1}})", i == 0 ? "" : ", ", i + 1);
    lmax += std::format("{}{}", i == 0 ? "" : ", ", c.demand[i]);
  }
  return std::format(R"({{
  "options": {{
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1.0e5,
                      "scale_objective": 1}}}},
  "simulation": {{"annual_discount_rate": 0.0, "block_array": [{}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": {},
                     "chronological": true}}],
    "scenario_array": [{{"uid": 1}}]}},
  "system": {{"name": "configuration_commitment",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1,
                      "lmax": [[{}]]}}],
    "generator_array": [
      {{"uid": 1, "name": "A_DIE", "bus": 1, "gcost": {}, "pmax": {},
        "capacity": {}}},
      {{"uid": 2, "name": "A_GNL", "bus": 1, "gcost": {}, "pmax": {},
        "capacity": {}{}}},
      {{"uid": 3, "name": "P", "bus": 1, "gcost": 300, "pmax": 500,
        "capacity": 500}}],
    {}
    "commitment_array": [{}]
  }}
}})",
                     blocks,
                     c.demand.size(),
                     lmax,
                     c.die_gcost,
                     c.die_pmax,
                     c.die_pmax,
                     c.gnl_gcost,
                     c.gnl_pmax,
                     c.gnl_pmax,
                     c.gnl_extra,
                     c.extra,
                     c.commitments);
}

/// The DIE / GNL configuration with unit-level @p unit_fields (a JSON
/// fragment with a trailing comma, or empty) and member pmins.
[[nodiscard]] std::string config_commitment(std::string_view unit_fields,
                                            double die_pmin = 40.0,
                                            double gnl_pmin = 60.0,
                                            std::string_view member_extra = "")
{
  return std::format(
      R"({{"uid": 10, "name": "A", {}
      "members": [
        {{"generator": "A_DIE", "pmin": {}{}}},
        {{"generator": "A_GNL", "pmin": {}{}}}]}})",
      unit_fields,
      die_pmin,
      member_extra.empty()
          ? std::string {}
          : std::format(", {}", member_extra.substr(0, member_extra.find('|'))),
      gnl_pmin,
      member_extra.empty()
          ? std::string {}
          : std::format(", {}",
                        member_extra.substr(member_extra.find('|') + 1)));
}

struct CfgResult
{
  double obj {};
  std::vector<double> y;
  std::vector<double> v;
  std::vector<double> w;
  std::vector<double> u_die;
  std::vector<double> u_gnl;
  std::vector<double> p_die;
  std::vector<double> p_gnl;
  std::vector<double> p_peak;
  std::vector<double> aggregate;
  std::size_t n_commitments {};
  std::size_t n_integer {};
  std::size_t rows {};
  std::size_t cols {};
  /// false when the LP did not solve (every other field is empty).
  bool solved {};
};

[[nodiscard]] const CommitmentLP& cmt_named(const SystemLP& sys,
                                            std::string_view name)
{
  const auto& all = sys.elements<CommitmentLP>();
  const auto it = std::ranges::find_if(
      all, [&](const CommitmentLP& c) { return c.commitment().name == name; });
  REQUIRE(it != all.end());
  return *it;
}

[[nodiscard]] const GeneratorLP& gen_named(const SystemLP& sys,
                                           std::string_view name)
{
  const auto& all = sys.elements<GeneratorLP>();
  const auto it = std::ranges::find_if(
      all, [&](const GeneratorLP& g) { return g.generator().name == name; });
  REQUIRE(it != all.end());
  return *it;
}

[[nodiscard]] CfgResult cfg_solve(const CfgCase& c)
{
  PlanningLP plp(parse_planning_json(cfg_json(c)));
  if (!plp.resolve().has_value()) {
    return {};
  }
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  CfgResult r;
  r.solved = true;
  r.obj = li.get_obj_value();
  r.rows = li.flatten_row_count();
  r.cols = li.flatten_col_count();
  r.n_commitments = sys.elements<CommitmentLP>().size();
  const auto sol = li.get_col_sol();
  r.n_integer = li.declared_integer_cols().size();
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& cfg = cmt_named(sys, "A");
  const auto& die = cmt_named(sys, "A:A_DIE");
  const auto& gnl = cmt_named(sys, "A:A_GNL");
  const auto val = [&](std::optional<ColIndex> col)
  { return col ? sol[value_of(*col)] : 0.0; };
  const auto* vcols = cfg.find_startup_cols(scen, stage);
  const auto* wcols = cfg.find_shutdown_cols(scen, stage);
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    r.y.push_back(val(cfg.lookup_status_col(scen, stage, buid)));
    const auto at = [&](const BIndexHolder<ColIndex>* h)
    {
      if (h == nullptr) {
        return 0.0;
      }
      const auto it = h->find(buid);
      return it == h->end() ? 0.0 : sol[value_of(it->second)];
    };
    r.v.push_back(at(vcols));
    r.w.push_back(at(wcols));
    r.u_die.push_back(val(die.lookup_status_col(scen, stage, buid)));
    r.u_gnl.push_back(val(gnl.lookup_status_col(scen, stage, buid)));
    r.p_die.push_back(
        val(gen_named(sys, "A_DIE").lookup_generation_col(scen, stage, buid)));
    r.p_gnl.push_back(
        val(gen_named(sys, "A_GNL").lookup_generation_col(scen, stage, buid)));
    r.p_peak.push_back(
        val(gen_named(sys, "P").lookup_generation_col(scen, stage, buid)));
    r.aggregate.push_back(val(cfg.lookup_aggregate_col(scen, stage, buid)));
  }
  return r;
}

[[nodiscard]] double sum(const std::vector<double>& xs)
{
  double s = 0.0;
  for (const double x : xs) {
    s += x;
  }
  return s;
}

}  // namespace

TEST_CASE("configuration commitment: JSON round trip and validation")
{
  const auto json = config_commitment(R"("startup_cost": 1000,)");
  const auto cm = daw::json::from_json<Commitment>(json);
  CHECK(cm.is_configuration());
  CHECK_FALSE(cm.targets_generator());
  REQUIRE(cm.members.size() == 2);
  CHECK(std::get<Name>(cm.members[0].generator) == "A_DIE");
  CHECK(std::get<Name>(cm.members[1].generator) == "A_GNL");
  const auto back = daw::json::from_json<Commitment>(daw::json::to_json(cm));
  REQUIRE(back.members.size() == 2);
  CHECK(std::get<Name>(back.members[1].generator) == "A_GNL");
  CHECK_FALSE(back.configuration.has_value());

  SUBCASE("generator and members together is rejected")
  {
    auto planning = parse_planning_json(cfg_json({
        .commitments = std::format(
            R"({{"uid": 10, "name": "A", "generator": "A_DIE",
                "members": [{{"generator": "A_GNL"}}]}})"),
    }));
    const auto res = validate_planning(planning);
    CHECK(std::ranges::any_of(
        res.errors,
        [](const std::string& e)
        { return e.contains("exactly one of generator, members"); }));
  }
  SUBCASE("a member gated by another commitment is rejected")
  {
    auto planning = parse_planning_json(cfg_json({
        .commitments = config_commitment("")
            + R"(, {"uid": 11, "name": "uc_die", "generator": "A_DIE"})",
    }));
    const auto res = validate_planning(planning);
    CHECK(std::ranges::any_of(res.errors,
                              [](const std::string& e)
                              { return e.contains("also gated by"); }));
  }
  SUBCASE("unknown member generator is rejected")
  {
    auto planning = parse_planning_json(cfg_json({
        .commitments = R"({"uid": 10, "name": "A",
            "members": [{"generator": "NOPE"}]})",
    }));
    const auto res = validate_planning(planning);
    CHECK(std::ranges::any_of(res.errors,
                              [](const std::string& e)
                              { return e.contains("not found"); }));
  }
}

TEST_CASE("expand_commitment_members inserts members before the configuration")
{
  const std::vector<Commitment> none {
      Commitment {.uid = 1, .name = "g", .generator = Name {"G"}},
  };
  CHECK(expand_commitment_members(none).empty());

  std::vector<Commitment> in {
      Commitment {.uid = 5, .name = "g", .generator = Name {"G"}},
      daw::json::from_json<Commitment>(
          config_commitment(R"("active": 1, "noload_cost": 3,)", 40.0, 60.0)),
  };
  in[1].members[1].name = "uc_gnl";
  const auto out = expand_commitment_members(in);
  REQUIRE(out.size() == 4);
  CHECK(out[0].name == "g");
  CHECK(out[1].name == "A:A_DIE");
  CHECK(out[1].uid == 11);  // after the largest input uid (10)
  CHECK(out[1].configuration.value_or(0) == 10);
  CHECK(out[1].relax.value_or(false));
  CHECK(out[1].noload_cost.has_value() == false);  // member value only
  CHECK(out[2].name == "uc_gnl");
  CHECK(out[2].uid == 12);
  CHECK(out[3].name == "A");
  CHECK_FALSE(out[3].configuration.has_value());
}

TEST_CASE("configuration commitment: one integer status, members continuous")
{
  const auto r = cfg_solve({
      .demand = {80.0, 80.0},
      .commitments = config_commitment(R"("startup_cost": 1000,)"),
  });
  REQUIRE(r.solved);
  // Two member status elements + the configuration.
  CHECK(r.n_commitments == 3);
  // Integers: y, v, w per block only (the member shares are continuous).
  CHECK(r.n_integer == 3 * 2);
  for (std::size_t b = 0; b < 2; ++b) {
    CAPTURE(b);
    CHECK(r.u_die[b] + r.u_gnl[b] == doctest::Approx(r.y[b]));
    CHECK(r.aggregate[b] == doctest::Approx(r.p_die[b] + r.p_gnl[b]));
  }
  // GNL carries the 80 MW: one start, 2 × 80 × 50.
  CHECK(r.y == std::vector<double> {1.0, 1.0});
  CHECK(r.u_gnl[0] == doctest::Approx(1.0));
  CHECK(r.obj == doctest::Approx(1000.0 + (2.0 * 80.0 * 50.0)));
}

TEST_CASE("configuration commitment: the fuel mix is continuous")
{
  // GNL limited to 60 MW, load 80: the cheapest mix is u_GNL = 1/2
  // (p_GNL = 30 ≤ 60·½) and u_DIE = ½ (p_DIE = 50 ≤ 100·½), cheaper than
  // DIE alone (8000) or GNL + peaker.
  const auto r = cfg_solve({
      .demand = {80.0},
      .gnl_pmax = 60.0,
      .commitments = config_commitment("", 0.0, 0.0),
  });
  REQUIRE(r.solved);
  CHECK(r.y[0] == doctest::Approx(1.0));
  CHECK(r.u_gnl[0] == doctest::Approx(0.5));
  CHECK(r.u_die[0] == doctest::Approx(0.5));
  CHECK(r.p_gnl[0] == doctest::Approx(30.0));
  CHECK(r.p_die[0] == doctest::Approx(50.0));
  CHECK(r.obj == doctest::Approx((30.0 * 50.0) + (50.0 * 100.0)));
}

TEST_CASE("configuration commitment: each member keeps its own pmin")
{
  // Load 30 MW.  DIE pmin 40, GNL pmin 60: every mix has a floor of at
  // least 40 MW, so the unit stays off and the peaker serves.
  const auto high = cfg_solve({
      .demand = {30.0},
      .commitments = config_commitment("", 40.0, 60.0),
  });
  REQUIRE(high.solved);
  CHECK(high.y[0] == doctest::Approx(0.0));
  CHECK(high.p_peak[0] == doctest::Approx(30.0));
  CHECK(high.obj == doctest::Approx(30.0 * 300.0));

  // GNL pmin 20: GNL alone carries the 30 MW.
  const auto low = cfg_solve({
      .demand = {30.0},
      .commitments = config_commitment("", 40.0, 20.0),
  });
  REQUIRE(low.solved);
  CHECK(low.y[0] == doctest::Approx(1.0));
  CHECK(low.u_gnl[0] == doctest::Approx(1.0));
  CHECK(low.p_gnl[0] == doctest::Approx(30.0));
  CHECK(low.obj == doctest::Approx(30.0 * 50.0));
}

TEST_CASE("configuration commitment: a fuel switch is no start")
{
  // GNL is dear in block 2 (150 > 100): the unit switches GNL → DIE →
  // GNL while staying on.  One start (block 1), no shutdown.
  const auto r = cfg_solve({
      .demand = {80.0, 80.0, 80.0},
      .gnl_gcost = "[[[50, 150, 50]]]",
      .commitments = config_commitment(R"("startup_cost": 1000,
          "shutdown_cost": 500,)"),
  });
  REQUIRE(r.solved);
  CHECK(r.y == std::vector<double> {1.0, 1.0, 1.0});
  CHECK(sum(r.v) == doctest::Approx(1.0));
  CHECK(sum(r.w) == doctest::Approx(0.0));
  CHECK(r.u_gnl[0] == doctest::Approx(1.0));
  CHECK(r.u_die[1] == doctest::Approx(1.0));
  CHECK(r.u_gnl[2] == doctest::Approx(1.0));
  CHECK(r.obj
        == doctest::Approx(1000.0 + (80.0 * 50.0) + (80.0 * 100.0)
                           + (80.0 * 50.0)));
}

TEST_CASE("configuration commitment: min up / down act on the configuration")
{
  SUBCASE("min_up_time keeps a short run off")
  {
    // Load 80, 10, 10: the unit could run block 1 only (pmin 40 > 10
    // afterwards).  min_up_time = 3 forbids the one-block run, so the
    // peaker serves everything.
    const CfgCase base {
        .demand = {80.0, 10.0, 10.0},
        .commitments = config_commitment(R"("startup_cost": 1000,)"),
    };
    const auto free = cfg_solve(base);
    REQUIRE(free.solved);
    CHECK(free.y == std::vector<double> {1.0, 0.0, 0.0});

    auto limited = base;
    limited.commitments =
        config_commitment(R"("startup_cost": 1000, "min_up_time": 3,)");
    const auto r = cfg_solve(limited);
    REQUIRE(r.solved);
    CHECK(r.y == std::vector<double> {0.0, 0.0, 0.0});
    CHECK(r.obj == doctest::Approx(100.0 * 300.0));
  }
  SUBCASE("min_down_time: a symmetric profile has two optima")
  {
    // Load 80, 10, 80 with min_down_time = 2: {1, 0, 0} and {0, 0, 1}
    // both honour the down time and cost 80·50 + 10·300 + 80·300 =
    // 31000 $; only the re-start {1, 0, 1} (28000 $ without the limit)
    // is cut off.  Assert the optimum, not which of the two ties.
    const auto r = cfg_solve({
        .demand = {80.0, 10.0, 80.0},
        .commitments = config_commitment(
            R"("initial_status": 1, "initial_hours": 5, "min_down_time": 2,)"),
    });
    REQUIRE(r.solved);
    REQUIRE(r.y.size() == 3);
    CHECK(r.y[1] == doctest::Approx(0.0));
    CHECK(r.y[0] + r.y[2] == doctest::Approx(1.0));
    CHECK(r.obj
          == doctest::Approx((80.0 * 50.0) + (10.0 * 300.0) + (80.0 * 300.0)));
  }
  SUBCASE("min_down_time keeps the unit off after a stop")
  {
    // On at t = 0.  Load 80, 10, 60: the unit must be off in block 2
    // (pmin 40 > 10); min_down_time = 2 keeps it off in block 3 too.
    //
    // The block-3 load (60, not 80) makes the optimum unique: with a
    // symmetric 80 / 10 / 80 profile, stopping already in block 1
    // ({0, 0, 1}: off in blocks 1-2 = 2 h, then a start) honours the
    // down time too and costs exactly as much as {1, 0, 0} (no start
    // cost), so a MIP solver may return either.  Here {1, 0, 0} costs
    // 80·50 + 10·300 + 60·300 = 25000 $ and {0, 0, 1} costs
    // 80·300 + 10·300 + 60·50 = 30000 $.
    const CfgCase base {
        .demand = {80.0, 10.0, 60.0},
        .commitments =
            config_commitment(R"("initial_status": 1, "initial_hours": 5,)"),
    };
    const auto free = cfg_solve(base);
    REQUIRE(free.solved);
    CHECK(free.y == std::vector<double> {1.0, 0.0, 1.0});
    CHECK(free.obj
          == doctest::Approx((80.0 * 50.0) + (10.0 * 300.0) + (60.0 * 50.0)));

    auto limited = base;
    limited.commitments = config_commitment(
        R"("initial_status": 1, "initial_hours": 5, "min_down_time": 2,)");
    const auto r = cfg_solve(limited);
    REQUIRE(r.solved);
    CHECK(r.y == std::vector<double> {1.0, 0.0, 0.0});
    CHECK(r.p_peak[2] == doctest::Approx(60.0));
    CHECK(r.obj
          == doctest::Approx((80.0 * 50.0) + (10.0 * 300.0) + (60.0 * 300.0)));
  }
}

TEST_CASE("configuration commitment: both variants at once is impossible")
{
  // Load 150 with two 100 MW variants: separately committed they would
  // share the load; as one unit the output stays ≤ 100 and the peaker
  // covers the rest.
  const auto r = cfg_solve({
      .demand = {150.0},
      .commitments = config_commitment("", 0.0, 0.0),
  });
  REQUIRE(r.solved);
  CHECK(r.u_die[0] + r.u_gnl[0] <= doctest::Approx(1.0));
  CHECK(r.aggregate[0] == doctest::Approx(100.0));
  CHECK(r.p_peak[0] == doctest::Approx(50.0));
  CHECK(r.obj == doctest::Approx((100.0 * 50.0) + (50.0 * 300.0)));

  // Forcing both member statuses on is infeasible (Σ u_k = y ≤ 1).
  const auto forced = cfg_solve({
      .demand = {150.0},
      .extra = R"("user_constraint_array": [
        {"uid": 1, "name": "both_on",
         "expression": "commitment('A:A_DIE').status + commitment('A:A_GNL').status >= 2"}],)",
      .commitments = config_commitment("", 0.0, 0.0),
  });
  CHECK_FALSE(forced.solved);
}

TEST_CASE("configuration commitment: fuel-weighted start (member mode)")
{
  // startup_cost_mode = member: the start pays the member cost of the
  // fuel it starts on (GNL 500), the configuration startup_cost (0 here)
  // on top; the later GNL → DIE → GNL switches pay nothing.
  const auto r = cfg_solve({
      .demand = {80.0, 80.0, 80.0},
      .gnl_gcost = "[[[50, 150, 50]]]",
      .commitments =
          config_commitment(R"("startup_cost_mode": "member",)",
                            40.0,
                            60.0,
                            R"("startup_cost": 2000|"startup_cost": 500)"),
  });
  REQUIRE(r.solved);
  CHECK(sum(r.v) == doctest::Approx(1.0));
  CHECK(r.u_gnl[0] == doctest::Approx(1.0));
  CHECK(r.obj
        == doctest::Approx(500.0 + (80.0 * 50.0) + (80.0 * 100.0)
                           + (80.0 * 50.0)));

  // Default mode: the member start costs are ignored (configuration
  // startup_cost unset = free start).
  const auto dflt = cfg_solve({
      .demand = {80.0, 80.0, 80.0},
      .gnl_gcost = "[[[50, 150, 50]]]",
      .commitments = config_commitment(
          "", 40.0, 60.0, R"("startup_cost": 2000|"startup_cost": 500)"),
  });
  REQUIRE(dflt.solved);
  CHECK(dflt.obj == doctest::Approx(r.obj - 500.0));
}

TEST_CASE("configuration commitment: member no-load cost and output")
{
  // Member no-load cost on u_k: DIE 10 $/h, GNL 2000 $/h makes GNL
  // (80·50 + 2000 = 6000) dearer than DIE (80·100 + 10 = 8010)?  No:
  // 6000 < 8010, so GNL still runs and pays its no-load.
  const auto r = cfg_solve({
      .demand = {80.0},
      .commitments = config_commitment(
          "", 40.0, 60.0, R"("noload_cost": 10|"noload_cost": 2000)"),
  });
  REQUIRE(r.solved);
  CHECK(r.u_gnl[0] == doctest::Approx(1.0));
  CHECK(r.obj == doctest::Approx((80.0 * 50.0) + 2000.0));
}

TEST_CASE("configuration commitment: member start in PAMPL (fuel-specific)")
{
  // startup_cost_mode = member exposes the member start s_k = u_k·v as
  // commitment("<member>").startup.  Forbidding a start on GNL makes
  // the unit start on DIE and switch to GNL in the next block (a switch
  // is no start, so it is allowed).
  constexpr std::string_view unit =
      R"("startup_cost": 1000, "startup_cost_mode": "member",)";
  const auto free = cfg_solve({
      .demand = {80.0, 80.0},
      .commitments = config_commitment(unit),
  });
  REQUIRE(free.solved);
  CHECK(free.obj == doctest::Approx(1000.0 + (2.0 * 80.0 * 50.0)));

  const auto no_gnl_start = cfg_solve({
      .demand = {80.0, 80.0},
      .extra = R"("user_constraint_array": [
        {"uid": 1, "name": "no_gnl_start",
         "expression": "commitment('A:A_GNL').startup <= 0"}],)",
      .commitments = config_commitment(unit),
  });
  REQUIRE(no_gnl_start.solved);
  CHECK(sum(no_gnl_start.v) == doctest::Approx(1.0));
  CHECK(no_gnl_start.u_die[0] == doctest::Approx(1.0));
  CHECK(no_gnl_start.u_gnl[1] == doctest::Approx(1.0));
  CHECK(no_gnl_start.obj
        == doctest::Approx(1000.0 + (80.0 * 100.0) + (80.0 * 50.0)));

  // s_k ≤ u_k: a lower bound on the DIE start forces a real DIE share
  // (0.5), it cannot be met by an inflated s_k on a pure GNL start.
  const auto half_die = cfg_solve({
      .demand = {80.0},
      .extra = R"("user_constraint_array": [
        {"uid": 1, "name": "half_die_start",
         "expression": "commitment('A:A_DIE').startup >= 0.5"}],)",
      .commitments = config_commitment(unit),
  });
  REQUIRE(half_die.solved);
  CHECK(half_die.u_die[0] == doctest::Approx(0.5));
  // DIE band [20, 50], GNL band [30, 50]: p_die = 30, p_gnl = 50.
  CHECK(half_die.obj
        == doctest::Approx(1000.0 + (30.0 * 100.0) + (50.0 * 50.0)));
}

TEST_CASE("configuration commitment: an off member offers no online reserve")
{
  // Load 30 MW is below both member pmins (40 / 60), so the unit stays
  // off and the peaker serves.  Both members offer up reserve: off, they
  // provide none and the whole 10 MW is short.  With the headroom rows
  // left at `p + r <= pmax` they gave it for free (9000).
  const auto off = cfg_solve({
      .demand = {30.0},
      .extra = R"("reserve_zone_array": [
        {"uid": 1, "name": "rz", "urreq": 10, "urcost": 5000}],
      "reserve_provision_array": [
        {"uid": 1, "name": "rp_die", "generator": "A_DIE",
         "reserve_zones": ["rz"], "urmax": 50, "ur_provision_factor": 1},
        {"uid": 2, "name": "rp_gnl", "generator": "A_GNL",
         "reserve_zones": ["rz"], "urmax": 50, "ur_provision_factor": 1}],)",
      .commitments = config_commitment(""),
  });
  REQUIRE(off.solved);
  CHECK(off.y[0] == doctest::Approx(0.0));
  CHECK(off.p_peak[0] == doctest::Approx(30.0));
  CHECK(off.obj == doctest::Approx((30.0 * 300.0) + (10.0 * 5000.0)));
}

TEST_CASE("configuration commitment: members share one up headroom")
{
  // Load 80, 30 MW of up reserve.  One 100 MW unit: P + r <= 100, so the
  // peaker backs it down to 70 MW.  Ungated, the idle DIE variant added
  // a second 100 MW headroom (4000).
  const auto r = cfg_solve({
      .demand = {80.0},
      .extra = R"("reserve_zone_array": [
        {"uid": 1, "name": "rz", "urreq": 30, "urcost": 5000}],
      "reserve_provision_array": [
        {"uid": 1, "name": "rp_die", "generator": "A_DIE",
         "reserve_zones": ["rz"], "urmax": 50, "ur_provision_factor": 1},
        {"uid": 2, "name": "rp_gnl", "generator": "A_GNL",
         "reserve_zones": ["rz"], "urmax": 50, "ur_provision_factor": 1}],)",
      .commitments = config_commitment(""),
  });
  REQUIRE(r.solved);
  CHECK(r.y[0] == doctest::Approx(1.0));
  CHECK(r.p_gnl[0] + r.p_die[0] == doctest::Approx(70.0));
  CHECK(r.p_peak[0] == doctest::Approx(10.0));
  CHECK(r.obj == doctest::Approx((70.0 * 50.0) + (10.0 * 300.0)));
}

TEST_CASE("configuration commitment: down reserve stops at the pmin")
{
  constexpr std::string_view down_30 = R"("reserve_zone_array": [
        {"uid": 1, "name": "rz", "drreq": 30, "drcost": 5000}],
      "reserve_provision_array": [
        {"uid": 1, "name": "rp_die", "generator": "A_DIE",
         "reserve_zones": ["rz"], "drmax": 100, "dr_provision_factor": 1},
        {"uid": 2, "name": "rp_gnl", "generator": "A_GNL",
         "reserve_zones": ["rz"], "drmax": 100, "dr_provision_factor": 1}],)";

  SUBCASE("member pmin")
  {
    // 80 - 40·u_DIE - 60·u_GNL >= 30 needs u_DIE >= 1/2, so at most
    // 50 MW run on GNL.  Ungated: GNL alone, 4000.
    const auto r = cfg_solve({
        .demand = {80.0},
        .extra = std::string {down_30},
        .commitments = config_commitment("", 40.0, 60.0),
    });
    REQUIRE(r.solved);
    CHECK(r.u_die[0] == doctest::Approx(0.5));
    CHECK(r.p_gnl[0] == doctest::Approx(50.0));
    CHECK(r.obj == doctest::Approx((50.0 * 50.0) + (30.0 * 100.0)));
  }
  SUBCASE("configuration pmin")
  {
    // The unit cannot go below 60 MW on any fuel: 20 MW of the 30.
    const auto r = cfg_solve({
        .demand = {80.0},
        .extra = std::string {down_30},
        .commitments = config_commitment(R"("pmin": 60,)", 0.0, 0.0),
    });
    REQUIRE(r.solved);
    CHECK(r.obj == doctest::Approx((80.0 * 50.0) + (10.0 * 5000.0)));
  }
}

TEST_CASE("configuration commitment: cold reserve needs the whole unit off")
{
  // DIE offers cold (offline) reserve.  While the unit runs on GNL the
  // machine is not cold, even though u_DIE = 0: the 20 MW are worth
  // more than the peaker, so the unit stays off.  Gated by nothing, or
  // by u_DIE, the unit ran on GNL and still sold the cold reserve (4000).
  const auto r = cfg_solve({
      .demand = {80.0},
      .extra = R"("reserve_zone_array": [
        {"uid": 1, "name": "rz", "urreq": 20, "urcost": 5000}],
      "reserve_provision_array": [
        {"uid": 1, "name": "rp_die", "generator": "A_DIE",
         "reserve_zones": ["rz"], "urmax": 50, "ur_provision_factor": 1,
         "offline": true}],)",
      .commitments = config_commitment(""),
  });
  REQUIRE(r.solved);
  CHECK(r.y[0] == doctest::Approx(0.0));
  CHECK(r.p_peak[0] == doctest::Approx(80.0));
  CHECK(r.obj == doctest::Approx(80.0 * 300.0));
}

TEST_CASE("configuration commitment: heat-rate breakpoints follow the share")
{
  // GNL burns 1 fuel unit/MWh up to 50 MW and 4 above, at 50 $/unit: 50
  // then 200 $/MWh.  On a share u its first segment is 50·u MW: the best
  // mix is u_GNL = 0.4 (20 MW at 50 $, 60 MW of DIE at 100 $).  With the
  // breakpoint fixed at 50 MW half the time on GNL gave the whole cheap
  // segment (50 MW, total 5500).
  const auto r = cfg_solve({
      .demand = {80.0},
      .gnl_gcost = "0",
      .gnl_extra = R"(, "fuel": 1, "pmax_segments": [50, 100],
        "heat_rate_segments": [1, 4])",
      .extra = R"("fuel_array": [{"uid": 1, "name": "lng", "price": 50}],)",
      .commitments = config_commitment("", 0.0, 0.0),
  });
  REQUIRE(r.solved);
  CHECK(r.u_gnl[0] == doctest::Approx(0.4));
  CHECK(r.p_gnl[0] == doctest::Approx(20.0));
  CHECK(r.obj == doctest::Approx((20.0 * 50.0) + (60.0 * 100.0)));
}
