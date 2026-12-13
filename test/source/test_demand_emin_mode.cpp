// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_demand_emin_mode.cpp
 * @brief     Demand minimum energy `emin`: the served-load floor
 *            (`emin_mode = "served"`, `emin_period`), the legacy `lman`
 *            path, and the option plumbing
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Known-truth single-bus cases: one generator at 10 $/MWh and one
 * flexible demand (`fcost: 0`) with an energy floor.  With
 * `scale_objective = 1`, no discounting and probability 1 the
 * objective is the generation cost plus the priced shortfall [$].
 */

#include <algorithm>
#include <array>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/demand.hpp>
#include <gtopt/demand_emin_mode.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

constexpr double gen_cost = 10.0;  // $/MWh

struct EminRun
{
  bool optimal {false};
  double obj {0.0};
};

/// One stage of @p nblocks blocks of 1 h; @p demand is the body of the
/// demand object after `"bus": 1`, @p model the extra model_options.
EminRun solve_emin(std::string_view demand,
                   std::string_view model = {},
                   int nblocks = 2)
{
  std::string blocks;
  for (int b = 0; b < nblocks; ++b) {
    blocks += std::format(
        R"({}{{"uid": {}, "duration": 1}})", b == 0 ? "" : ", ", b + 1);
  }
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "output_format": "csv",
    "model_options": {{
      "use_single_bus": true, "scale_objective": 1{}
    }}
  }},
  "simulation": {{
    "block_array": [{}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": {}}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "emin_mode",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [{{"uid": 1, "name": "g1", "bus": 1,
                         "pmax": 100, "gcost": {}, "capacity": 100}}],
    "demand_array": [{{"uid": 1, "name": "ev", "bus": 1, {}}}]
  }}
}})",
      model,
      blocks,
      nblocks,
      gen_cost,
      demand);
  PlanningLP plp(parse_planning_json(json));
  const auto res = plp.resolve();
  EminRun run;
  if (!res.has_value() || plp.systems().empty()
      || plp.systems().front().empty())
  {
    return run;
  }
  const auto& li = plp.systems().front().front().linear_interface();
  run.optimal = li.is_optimal();
  run.obj = run.optimal ? li.get_obj_value_raw() : 0.0;
  return run;
}

[[nodiscard]] bool has_message(const std::vector<std::string>& msgs,
                               std::string_view what)
{
  return std::ranges::any_of(
      msgs, [&](const std::string& m) { return m.contains(what); });
}

/// A planning with one demand carrying `emin` and the given mode fields.
[[nodiscard]] Planning emin_planning(OptName emin_mode,
                                     OptName emin_period,
                                     OptName global_mode)
{
  Planning p;
  p.options.model_options.demand_emin_mode = std::move(global_mode);
  p.system.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  p.system.demand_array = {
      {
          .uid = Uid {1},
          .name = "ev",
          .bus = Uid {1},
          .lmax = 10.0,
          .emin = 5.0,
          .emin_mode = std::move(emin_mode),
          .emin_period = std::move(emin_period),
      },
  };
  return p;
}

}  // namespace

TEST_CASE("Demand emin_period - a floor, shortfall at ecost per MWh")  // NOLINT
{
  SUBCASE("the floor does not cap a valued load")
  {
    // fcost 1000 serves the full lmax: 20 MWh ≥ the 5 MWh floor.  An
    // equality row would curtail 15 MWh at 1000 $/MWh.
    const auto r = solve_emin(
        R"("lmax": 10, "fcost": 1000, "emin": 5, "emin_period": "stage")");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(20.0 * gen_cost));
  }

  SUBCASE("stage window: 2 MWh served, 3 MWh short")
  {
    // lmax 1 MW over 2 h serves at most 2 MWh of the 5 MWh floor.
    const auto r = solve_emin(
        R"("lmax": 1, "fcost": 0, "emin": 5, "ecost": 300,
           "emin_period": "stage")");
    REQUIRE(r.optimal);
    // 2 MWh × 10 + 3 MWh × 300 — not × the 2 h stage duration.
    CHECK(r.obj == doctest::Approx((2.0 * gen_cost) + (3.0 * 300.0)));
  }

  SUBCASE("day window over a 48 h stage")
  {
    // 0.1 MW × 24 h = 2.4 MWh served of 5 MWh per day, two days.
    const auto r = solve_emin(
        R"("lmax": 0.1, "fcost": 0, "emin": 5, "ecost": 300,
           "emin_period": "day")",
        {},
        48);
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx((4.8 * gen_cost) + (5.2 * 300.0)));
  }
}

TEST_CASE("Demand emin_mode - served and lman known truth")  // NOLINT
{
  // Flexible demand (fcost 0, lmax 10 MW over 2 h), floor 5 MWh, ecost
  // 300 $/MWh above the 10 $/MWh generator: both modes draw exactly
  // 5 MWh from the generator (served: the load itself; lman: the extra
  // load, the ordinary load stays at 0 since it is worth fcost = 0).
  // served: obj = 5 × 10.  lman: the same plus the reward −300 × 5.
  static constexpr double energy = 5.0;
  static constexpr double ecost = 300.0;
  const auto body = [](std::string_view mode)
  {
    return std::format(R"("lmax": 10, "fcost": 0, "emin": {}, "ecost": {}{})",
                       energy,
                       ecost,
                       mode);
  };

  const auto def = solve_emin(body(""));
  const auto served = solve_emin(body(R"(, "emin_mode": "served")"));
  const auto lman = solve_emin(body(R"(, "emin_mode": "lman")"));
  const auto lman_global =
      solve_emin(body(""), R"(, "demand_emin_mode": "lman")");
  const auto served_over_global = solve_emin(body(R"(, "emin_mode": "served")"),
                                             R"(, "demand_emin_mode": "lman")");
  REQUIRE(def.optimal);
  REQUIRE(served.optimal);
  REQUIRE(lman.optimal);
  REQUIRE(lman_global.optimal);
  REQUIRE(served_over_global.optimal);

  CHECK(served.obj == doctest::Approx(energy * gen_cost));
  CHECK(def.obj == doctest::Approx(served.obj));  // default = served
  CHECK(served_over_global.obj == doctest::Approx(served.obj));
  CHECK(lman.obj == doctest::Approx((energy * gen_cost) - (ecost * energy)));
  CHECK(lman_global.obj == doctest::Approx(lman.obj));
  // Same dispatch, objective constant shift of exactly ecost · E_min.
  CHECK(served.obj - lman.obj == doctest::Approx(ecost * energy));
}

TEST_CASE("Demand emin_mode served - hard and soft floor")  // NOLINT
{
  SUBCASE("hard (no ecost), reachable: the load serves the floor")
  {
    const auto r = solve_emin(R"("lmax": 10, "fcost": 0, "emin": 5)");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(5.0 * gen_cost));
  }

  SUBCASE("hard (no ecost), above lmax × hours: infeasible")
  {
    const auto r = solve_emin(R"("lmax": 10, "fcost": 0, "emin": 25)");
    CHECK_FALSE(r.optimal);
  }

  SUBCASE("soft (ecost): 20 MWh served, 5 MWh short at ecost")
  {
    const auto r =
        solve_emin(R"("lmax": 10, "fcost": 0, "emin": 25, "ecost": 300)");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx((20.0 * gen_cost) + (5.0 * 300.0)));
  }

  SUBCASE("soft, ecost below the generator cost: all short")
  {
    const auto r =
        solve_emin(R"("lmax": 10, "fcost": 0, "emin": 5, "ecost": 4)");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(5.0 * 4.0));
  }

  SUBCASE("the floor is on the served load, not extra load")
  {
    // fcost 1000 already serves the full lmax (20 MWh ≥ 5): the floor
    // adds nothing.  obj = 20 × 10 (the fail baseline is 0 when served).
    const auto with_floor =
        solve_emin(R"("lmax": 10, "fcost": 1000, "emin": 5)");
    const auto without = solve_emin(R"("lmax": 10, "fcost": 1000)");
    REQUIRE(with_floor.optimal);
    REQUIRE(without.optimal);
    CHECK(with_floor.obj == doctest::Approx(without.obj));
    CHECK(with_floor.obj == doctest::Approx(20.0 * gen_cost));
  }

  SUBCASE("lman draws the floor on top of the served load")
  {
    const auto r = solve_emin(
        R"("lmax": 10, "fcost": 1000, "emin": 5, "ecost": 300,
           "emin_mode": "lman")");
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx((25.0 * gen_cost) - (5.0 * 300.0)));
  }

  SUBCASE("day window, hard: 1 MWh per day over a 48 h stage")
  {
    const auto r = solve_emin(
        R"("lmax": 0.1, "fcost": 0, "emin": 1, "emin_period": "day")", {}, 48);
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(2.0 * gen_cost));
  }

  SUBCASE("day window, hard, above 24 h × lmax: infeasible")
  {
    const auto r = solve_emin(
        R"("lmax": 0.1, "fcost": 0, "emin": 3, "emin_period": "day")", {}, 48);
    CHECK_FALSE(r.optimal);
  }
}

TEST_CASE("Demand emin_mode - rejected combinations")  // NOLINT
{
  CHECK_THROWS(
      solve_emin(R"("lmax": 10, "fcost": 0, "emin": 5, "emin_mode": "extra")"));
  CHECK_THROWS(solve_emin(
      R"("lmax": 10, "fcost": 0, "emin": 5, "emin_mode": "lman",
         "emin_period": "day")"));
}

TEST_CASE("Demand emin_mode - resolution order")  // NOLINT
{
  using M = DemandEminMode;
  using SV = std::optional<std::string_view>;
  CHECK(resolve_demand_emin_mode(SV {}, false, SV {}) == M::served);
  CHECK(resolve_demand_emin_mode(SV {}, false, SV {"lman"}) == M::lman);
  // emin_period implies served, over the global default.
  CHECK(resolve_demand_emin_mode(SV {}, true, SV {"lman"}) == M::served);
  // The element value wins.
  CHECK(resolve_demand_emin_mode(SV {"lman"}, false, SV {"served"}) == M::lman);
  CHECK(resolve_demand_emin_mode(SV {"served"}, false, SV {"lman"})
        == M::served);
  CHECK(resolve_demand_emin_mode(SV {"bogus"}, false, SV {}) == M::served);
  CHECK_FALSE(parse_demand_emin_mode("bogus").has_value());

  PlanningOptions po;
  CHECK(PlanningOptionsLP {po}.demand_emin_mode({}, false) == M::served);
  po.model_options.demand_emin_mode = "lman";
  CHECK(PlanningOptionsLP {po}.demand_emin_mode({}, false) == M::lman);
  CHECK(PlanningOptionsLP {po}.demand_emin_mode({}, true) == M::served);
  CHECK(PlanningOptionsLP {po}.demand_emin_mode(Name {"served"}, false)
        == M::served);
}

TEST_CASE("Demand emin_mode - JSON round trip and merge")  // NOLINT
{
  const auto m =
      daw::json::from_json<ModelOptions>(R"({"demand_emin_mode": "lman"})");
  CHECK(m.demand_emin_mode.value_or("") == "lman");
  CHECK(m.has_any());
  const auto m2 = daw::json::from_json<ModelOptions>(daw::json::to_json(m));
  CHECK(m2.demand_emin_mode.value_or("") == "lman");
  ModelOptions base;
  CHECK_FALSE(base.covers(m));
  base.merge(ModelOptions {m});
  CHECK(base.demand_emin_mode.value_or("") == "lman");
  CHECK(base.covers(m));

  const auto dem = daw::json::from_json<Demand>(
      R"({"uid": 1, "name": "d", "bus": 1, "emin": 5,
          "emin_mode": "served", "emin_period": "day"})");
  CHECK(dem.emin_mode.value_or("") == "served");
  CHECK(dem.emin_period.value_or("") == "day");
  const auto round = daw::json::from_json<Demand>(daw::json::to_json(dem));
  CHECK(round.emin_mode.value_or("") == "served");
  CHECK(round.emin_period.value_or("") == "day");
  const auto unset =
      daw::json::from_json<Demand>(R"({"uid": 1, "name": "d", "bus": 1})");
  CHECK_FALSE(unset.emin_mode.has_value());
}

TEST_CASE("Demand emin_mode - validate_planning")  // NOLINT
{
  SUBCASE("default: migration warning, no error")
  {
    auto p = emin_planning({}, {}, {});
    const auto r = validate_planning(p);
    CHECK_FALSE(has_message(r.errors, "emin"));
    CHECK(has_message(r.warnings, "emin acts on the served load"));
  }
  SUBCASE("explicit mode or period: no warning")
  {
    auto plannings = std::to_array({
        emin_planning(Name {"served"}, {}, {}),
        emin_planning(Name {"lman"}, {}, {}),
        emin_planning({}, Name {"stage"}, {}),
        emin_planning({}, {}, Name {"lman"}),
    });
    for (auto& p : plannings) {
      const auto r = validate_planning(p);
      CHECK_FALSE(has_message(r.errors, "emin"));
      CHECK_FALSE(has_message(r.warnings, "emin acts on the served load"));
    }
  }
  SUBCASE("bad names")
  {
    auto p = emin_planning(Name {"extra"}, {}, Name {"both"});
    const auto r = validate_planning(p);
    CHECK(has_message(r.errors, "demand_emin_mode 'both'"));
    CHECK(has_message(r.errors, "emin_mode 'extra'"));
  }
  SUBCASE("emin_period under lman")
  {
    auto p = emin_planning(Name {"lman"}, Name {"day"}, {});
    const auto r = validate_planning(p);
    CHECK(has_message(r.errors, "emin_period 'day' needs emin_mode"));
    // The global lman does not reach a demand with emin_period.
    auto pg = emin_planning({}, Name {"day"}, Name {"lman"});
    const auto g = validate_planning(pg);
    CHECK_FALSE(has_message(g.errors, "emin_period"));
  }
}
