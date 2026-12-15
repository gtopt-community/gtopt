// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_seepage_mode_reservoirs.cpp
 * @brief     `model_options.seepage_mode_reservoirs`: the seepage mode
 *            scoped to a list of reservoirs
 *
 * `seepage_mode` applies to the reservoirs the list names (uid or name);
 * unset, an empty list or the entry `"all"` select every reservoir.  The
 * others keep the default `max_of_lines`.  Two identical reservoirs in one
 * case, each with the Colbún-like curve, show both formulations side by
 * side: `segment_at_start` writes one equality row, `max_of_lines` one
 * `>=` row per segment plus the chord cap.
 */

#include <algorithm>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

// Unique helper names: the test suite is a unity build.
namespace
{

std::vector<ReservoirSeepageSegment> seep_mr_curve()
{
  return {
      {.volume = 0.0, .slope = 0.0, .constant = 0.0},
      {.volume = 660.6, .slope = 0.004061368, .constant = -1.868229129},
      {.volume = 750.0, .slope = 0.011517246, .constant = -7.605085852},
      {.volume = 979.5, .slope = 0.011894884, .constant = -7.924137075},
  };
}

/// Two independent reservoirs "rsv_a" (uid 1) and "rsv_b" (uid 2), each
/// drained by a free hydro unit and a seepage waterway to its own drain.
System seep_mr_system()
{
  System sys {
      .name = "seepage_mode_reservoirs",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 8000.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {3},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 20000.0,
              },
          },
  };
  for (const Uid k : {Uid {1}, Uid {2}}) {
    const std::string tag = k == Uid {1} ? "a" : "b";
    const Uid j_rsv {(2 * k) - 1};
    const Uid j_drain {2 * k};
    const Uid w_turb {(2 * k) - 1};
    const Uid w_filt {2 * k};
    sys.generator_array.push_back({
        .uid = k,
        .name = "hydro_" + tag,
        .bus = Uid {1},
        .gcost = 0.0,
        .capacity = 10000.0,
    });
    sys.junction_array.push_back({.uid = j_rsv, .name = "j_rsv_" + tag});
    sys.junction_array.push_back({
        .uid = j_drain,
        .name = "j_drain_" + tag,
        .drain = true,
    });
    sys.waterway_array.push_back({
        .uid = w_turb,
        .name = "ww_turb_" + tag,
        .junction_a = j_rsv,
        .junction_b = j_drain,
        .fmin = 0.0,
        .fmax = 10000.0,
    });
    sys.waterway_array.push_back({
        .uid = w_filt,
        .name = "ww_filt_" + tag,
        .junction_a = j_rsv,
        .junction_b = j_drain,
        .fmin = 0.0,
        .fmax = 1000.0,
    });
    sys.reservoir_array.push_back({
        .uid = k,
        .name = "rsv_" + tag,
        .junction = j_rsv,
        .capacity = 2000.0,
        .emin = 381.6243,
        .emax = 1553.2459,
        .eini = 1059.0,
    });
    sys.reservoir_seepage_array.push_back({
        .uid = k,
        .name = "filt_" + tag,
        .waterway = w_filt,
        .reservoir = k,
        .segments = seep_mr_curve(),
    });
    sys.turbine_array.push_back({
        .uid = k,
        .name = "tur_" + tag,
        .waterway = w_turb,
        .generator = k,
        .production_factor = 1.0,
    });
  }
  return sys;
}

PlanningOptionsLP seep_mr_options(
    OptName mode, std::optional<std::vector<SingleId>> reservoirs)
{
  PlanningOptions po;
  po.model_options.scale_objective = OptReal {1.0};
  po.model_options.seepage_mode = std::move(mode);
  po.model_options.seepage_mode_reservoirs = std::move(reservoirs);
  return PlanningOptionsLP {std::move(po)};
}

struct SeepMrRows
{
  std::size_t equality_rows {0};
  std::size_t segment_rows {0};
};

/// Seepage rows per reservoir (index 0 = rsv_a, 1 = rsv_b).
std::vector<SeepMrRows> seep_mr_rows(const PlanningOptionsLP& options)
{
  const Simulation simulation {
      .block_array = {{.uid = Uid {1}, .duration = 720}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {0}}},
  };
  const auto system = seep_mr_system();
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(lp.is_optimal());
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  std::vector<SeepMrRows> out;
  for (const auto& seep : system_lp.elements<ReservoirSeepageLP>()) {
    SeepMrRows rows;
    rows.equality_rows = seep.seepage_rows_at(scenario, stage).size();
    for (const auto& [buid, segs] :
         seep.seepage_segment_rows_at_or_empty(scenario, stage))
    {
      rows.segment_rows += segs.size();
    }
    out.push_back(rows);
  }
  REQUIRE(out.size() == 2);
  return out;
}

void seep_mr_check_start(const SeepMrRows& rows)
{
  CHECK(rows.equality_rows == 1);
  CHECK(rows.segment_rows == 0);
}

/// A reservoir the list leaves out: the built-in default `convex_hull`
/// (the Colbún curve has jumps, so its hull has 4 rows, one less than
/// `max_of_lines`' 4 lines + chord cap).
void seep_mr_check_default(const SeepMrRows& rows)
{
  CHECK(rows.equality_rows == 0);
  CHECK(rows.segment_rows == 4);
}

constexpr auto seep_mr_start = SeepageMode::segment_at_start;
constexpr auto seep_mr_lines = SeepageMode::max_of_lines;

}  // namespace

TEST_CASE("effective_seepage_mode: list scoping")  // NOLINT
{
  using List = std::optional<std::vector<SingleId>>;
  const auto mode_of = [](const List& list, Uid uid, std::string_view name)
  {
    return effective_seepage_mode(
        seep_mr_start, list, uid, name, SeepageMode::convex_hull);
  };

  SUBCASE("unset: every reservoir")
  {
    CHECK(mode_of(std::nullopt, Uid {7}, "x") == seep_mr_start);
  }
  SUBCASE("empty list: every reservoir")
  {
    CHECK(mode_of(List {std::vector<SingleId> {}}, Uid {7}, "x")
          == seep_mr_start);
  }
  SUBCASE("\"all\": every reservoir")
  {
    const List all {std::vector<SingleId> {Name {"all"}}};
    CHECK(mode_of(all, Uid {7}, "x") == seep_mr_start);
    CHECK(mode_of(all, Uid {8}, "y") == seep_mr_start);
  }
  SUBCASE("explicit list by name and uid")
  {
    const List list {std::vector<SingleId> {Name {"laja"}, Uid {9}}};
    CHECK(mode_of(list, Uid {1}, "laja") == seep_mr_start);
    CHECK(mode_of(list, Uid {9}, "other") == seep_mr_start);
    CHECK(mode_of(list, Uid {2}, "colbun") == SeepageMode::convex_hull);
  }
  SUBCASE("the default mode is not changed by the list")
  {
    const List list {std::vector<SingleId> {Name {"laja"}}};
    CHECK(effective_seepage_mode(
              seep_mr_lines, list, Uid {1}, "laja", SeepageMode::convex_hull)
          == seep_mr_lines);
    CHECK(PlanningOptionsLP::default_seepage_mode.value()
          == SeepageMode::convex_hull);
  }
}

TEST_CASE("seepage_mode_reservoirs: two reservoirs, two modes")  // NOLINT
{
  SUBCASE("explicit list: only rsv_a uses segment_at_start")
  {
    const auto rows = seep_mr_rows(seep_mr_options(
        "segment_at_start", std::vector<SingleId> {Name {"rsv_a"}}));
    seep_mr_check_start(rows[0]);
    seep_mr_check_default(rows[1]);
  }
  SUBCASE("explicit list by uid: only rsv_b")
  {
    const auto rows = seep_mr_rows(
        seep_mr_options("segment_at_start", std::vector<SingleId> {Uid {2}}));
    seep_mr_check_default(rows[0]);
    seep_mr_check_start(rows[1]);
  }
  SUBCASE("\"all\": both reservoirs")
  {
    const auto rows = seep_mr_rows(seep_mr_options(
        "segment_at_start", std::vector<SingleId> {Name {"all"}}));
    seep_mr_check_start(rows[0]);
    seep_mr_check_start(rows[1]);
  }
  SUBCASE("empty list: both reservoirs")
  {
    const auto rows = seep_mr_rows(
        seep_mr_options("segment_at_start", std::vector<SingleId> {}));
    seep_mr_check_start(rows[0]);
    seep_mr_check_start(rows[1]);
  }
  SUBCASE("unset: both reservoirs (previous behaviour)")
  {
    const auto rows =
        seep_mr_rows(seep_mr_options("segment_at_start", std::nullopt));
    seep_mr_check_start(rows[0]);
    seep_mr_check_start(rows[1]);
  }
  SUBCASE("no mode: the list changes nothing")
  {
    const auto rows = seep_mr_rows(
        seep_mr_options({}, std::vector<SingleId> {Name {"rsv_a"}}));
    seep_mr_check_default(rows[0]);
    seep_mr_check_default(rows[1]);
  }
}

TEST_CASE("seepage_mode_reservoirs: JSON round trip and merge")  // NOLINT
{
  const auto opts = daw::json::from_json<ModelOptions>(
      R"({"seepage_mode": "segment_at_start",
          "seepage_mode_reservoirs": ["Lago Laja", 17, "all"]})");
  REQUIRE(opts.seepage_mode_reservoirs.has_value());
  const auto back =
      daw::json::from_json<ModelOptions>(daw::json::to_json(opts));
  CHECK(back.seepage_mode.value_or("") == "segment_at_start");
  CHECK(back.seepage_mode_reservoirs
        == std::optional<std::vector<SingleId>> {std::vector<SingleId> {
            Name {"Lago Laja"},
            Uid {17},
            Name {"all"},
        }});

  const auto empty =
      daw::json::from_json<ModelOptions>(R"({"seepage_mode_reservoirs": []})");
  CHECK(empty.seepage_mode_reservoirs.has_value());
  CHECK(empty.seepage_mode_reservoirs.value_or(std::vector<SingleId> {Uid {1}})
            .empty());

  const auto unset = daw::json::from_json<ModelOptions>(R"({})");
  CHECK_FALSE(unset.seepage_mode_reservoirs.has_value());
  CHECK(daw::json::to_json(unset).find("seepage_mode_reservoirs")
        == std::string::npos);

  ModelOptions base;
  ModelOptions over;
  over.seepage_mode_reservoirs = std::vector<SingleId> {Name {"rsv_a"}};
  CHECK(over.has_any());
  base.merge(over);
  CHECK(base.seepage_mode_reservoirs == over.seepage_mode_reservoirs);
}

TEST_CASE("seepage_mode_reservoirs: unknown entries are errors")  // NOLINT
{
  const auto errors_with = [](std::vector<SingleId> list)
  {
    Planning planning {.system = seep_mr_system()};
    planning.options.model_options.seepage_mode = OptName {"segment_at_start"};
    planning.options.model_options.seepage_mode_reservoirs = std::move(list);
    const auto result = validate_planning(planning);
    return std::ranges::count_if(
        result.errors,
        [](const auto& e)
        { return e.find("seepage_mode_reservoirs") != std::string::npos; });
  };
  CHECK(errors_with({Name {"rsv_a"}, Uid {2}, Name {"all"}}) == 0);
  CHECK(errors_with({}) == 0);
  CHECK(errors_with({Name {"rsv_x"}}) == 1);
  CHECK(errors_with({Uid {99}, Name {"nope"}}) == 2);
}
