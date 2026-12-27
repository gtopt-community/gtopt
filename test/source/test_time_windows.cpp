// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_time_windows.cpp
 * @brief     Time windows of user constraints: `rolling(H)`, `week`,
 *            `month` and `mean{...}`
 *
 * Three tiers: the blocks and weights of every window, the grammar, and
 * small cases with an optimum computed by hand in the three kinds of
 * stage, over several stages of one LP and over two phases.
 */

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_stage.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/time_windows.hpp>
#include <gtopt/user_constraint_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace time_windows_test
{
namespace
{

using Hours = std::vector<double>;

/// Whether the horizon has all the hours of a window.
enum class Extent : bool
{
  cut,
  whole,
};

[[nodiscard]] WindowStage window_stage(int uid,
                                       StageKind kind,
                                       Hours hours,
                                       std::string_view date = "",
                                       std::optional<MonthType> month = {})
{
  return WindowStage {
      .uid = uid,
      .kind = kind,
      .start_date = parse_iso_date(date),
      .month = month,
      .hours = std::move(hours),
  };
}

/// Weights by position of the block, the stages one after another.
[[nodiscard]] Hours weights(const std::vector<WindowStage>& stages,
                            const BlockWindow& window)
{
  std::vector<std::size_t> first {
      0,
  };
  for (const auto& s : stages) {
    first.push_back(first.back() + s.hours.size());
  }
  Hours out(first.back(), 0.0);
  for (const auto& b : window.blocks) {
    out[first[b.stage] + b.block] += b.weight;
  }
  return out;
}

void check_weights(const std::vector<WindowStage>& stages,
                   const std::expected<BlockWindow, std::string>& window,
                   const Hours& expected,
                   Extent extent)
{
  REQUIRE(window.has_value());
  const auto got = weights(stages, *window);
  REQUIRE(got.size() == expected.size());
  for (std::size_t i = 0; i < got.size(); ++i) {
    CAPTURE(i);
    CHECK(got[i] == doctest::Approx(expected[i]));
  }
  CHECK(window->complete == (extent == Extent::whole));
}

void check_error(const std::expected<BlockWindow, std::string>& window,
                 std::string_view text)
{
  REQUIRE_FALSE(window.has_value());
  CAPTURE(window.error());
  CHECK(window.error().contains(text));
}

/// One stage of a solved case.
struct CaseStage
{
  Hours hours {};
  Stage stage {};
  int phase {0};
};

[[nodiscard]] CaseStage chronological(Hours hours, OptName date = {})
{
  Stage s;
  s.chronological = true;
  s.start_date = std::move(date);
  return {
      .hours = std::move(hours),
      .stage = std::move(s),
  };
}

[[nodiscard]] CaseStage load_blocks(Hours hours,
                                    std::optional<MonthType> month,
                                    int phase = 0)
{
  Stage s;
  s.month = month;
  return {
      .hours = std::move(hours),
      .stage = std::move(s),
      .phase = phase,
  };
}

/// 100 MW of demand, `g1` (100 MW, 1 USD/MWh) and `g2` (10 USD/MWh).
[[nodiscard]] Planning make_case(const std::vector<CaseStage>& stages,
                                 const std::vector<UserConstraint>& constraints)
{
  Planning planning;
  auto& sim = planning.simulation;
  int block = 0;
  for (const auto& [i, cs] : enumerate(stages)) {
    auto stage = cs.stage;
    stage.uid = Uid {static_cast<int>(i) + 1};
    stage.first_block = sim.block_array.size();
    stage.count_block = cs.hours.size();
    for (const double h : cs.hours) {
      sim.block_array.push_back({
          .uid = Uid {++block},
          .duration = h,
      });
    }
    sim.stage_array.push_back(std::move(stage));
    if (sim.phase_array.empty()
        || std::cmp_less_equal(sim.phase_array.size(), cs.phase))
    {
      sim.phase_array.push_back({
          .uid = Uid {cs.phase + 1},
          .first_stage = i,
          .count_stage = 0,
      });
    }
    ++sim.phase_array.back().count_stage;
  }
  sim.scenario_array = {
      {
          .uid = Uid {1},
      },
  };

  planning.options.annual_discount_rate = 0.0;
  auto& model = planning.options.model_options;
  model.use_single_bus = true;
  model.demand_fail_cost = 10'000.0;
  model.scale_objective = 1.0;

  auto& system = planning.system;
  system.name = "time_windows";
  system.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };
  system.demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 100.0,
      },
  };
  system.generator_array = {
      {
          .uid = Uid {1},
          .name = "g1",
          .bus = Uid {1},
          .gcost = 1.0,
          .capacity = 100.0,
      },
      {
          .uid = Uid {2},
          .name = "g2",
          .bus = Uid {1},
          .gcost = 10.0,
          .capacity = 500.0,
      },
  };
  system.user_constraint_array = constraints;
  return planning;
}

[[nodiscard]] UserConstraint rule(std::string expression)
{
  return UserConstraint {
      .uid = Uid {1},
      .name = "rule",
      .expression = std::move(expression),
  };
}

struct Solved
{
  double cost {0.0};  ///< Of all the phases
  std::vector<int> row_blocks {};  ///< Blocks of the rows of the first rule
  std::vector<int> row_terms {};  ///< Columns of each of these rows
};

[[nodiscard]] Solved solve(Planning planning)
{
  PlanningLP planning_lp(std::move(planning));
  const auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  Solved out;
  for (const auto& phase_systems : planning_lp.systems()) {
    for (const auto& system : phase_systems) {
      const auto& li = system.linear_interface();
      out.cost += li.get_obj_value();
      const auto& rules = system.elements<UserConstraintLP>();
      if (rules.empty()) {
        continue;
      }
      for (const auto& [key, rows] : rules.front().rows_holder()) {
        for (const auto& [block, row] : rows) {
          out.row_blocks.push_back(static_cast<int>(value_of(block)));
          int terms = 0;
          for (Index c = 0; c < li.get_numcols(); ++c) {
            terms += li.get_coeff(row, ColIndex {c}) != 0.0 ? 1 : 0;
          }
          out.row_terms.push_back(terms);
        }
      }
    }
  }
  return out;
}

[[nodiscard]] Solved solve(const std::vector<CaseStage>& stages,
                           std::string expression)
{
  return solve(make_case(stages,
                         {
                             rule(std::move(expression)),
                         }));
}

/// Text of the error of the LP build ("" without an error).
[[nodiscard]] std::string build_error(const std::vector<CaseStage>& stages,
                                      std::string expression,
                                      const OptName& scope = {},
                                      OptBool daily_sum = {})
{
  auto constraint = rule(std::move(expression));
  constraint.scope = scope;
  constraint.daily_sum = daily_sum;
  try {
    const PlanningLP planning_lp(make_case(stages,
                                           {
                                               std::move(constraint),
                                           }));
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

[[nodiscard]] Hours six_hours()
{
  Hours hours(6, 1.0);
  return hours;
}

[[nodiscard]] Hours week_of_days()
{
  Hours hours(7, 24.0);
  return hours;
}

}  // namespace
}  // namespace time_windows_test

TEST_CASE("Time windows - ISO dates")  // NOLINT
{
  using namespace std::chrono;
  CHECK((parse_iso_date("2026-03-02") == sys_days {2026y / March / 2}));
  CHECK((parse_iso_date("2024-02-29") == sys_days {2024y / February / 29}));
  for (const std::string_view bad :
       {"", "2026-02-29", "2026-3-2", "2026/03/02", "02-03-2026", "2026-13-01"})
  {
    CAPTURE(bad);
    CHECK_FALSE(parse_iso_date(bad).has_value());
  }
}

TEST_CASE("Time windows - rolling over chronological blocks")  // NOLINT
{
  using namespace time_windows_test;
  using enum TimeAggWeight;
  const std::vector stages {
      window_stage(1, StageKind::Chronological, Hours(4, 5.0)),
  };

  SUBCASE("a count has the blocks that start less than H hours before")
  {
    // Starts at 0, 5 and 10 h are all within 12 h.
    check_weights(stages,
                  rolling_window(stages, 0, 2, 12, Count),
                  {1, 1, 1, 0},
                  Extent::whole);
    check_weights(stages,
                  rolling_window(stages, 0, 3, 12, Count),
                  {0, 1, 1, 1},
                  Extent::whole);
    // A start 10 h before is not less than 10 h before.
    check_weights(stages,
                  rolling_window(stages, 0, 3, 10, Count),
                  {0, 0, 1, 1},
                  Extent::whole);
    check_weights(stages,
                  rolling_window(stages, 0, 1, 12, Count),
                  {1, 1, 0, 0},
                  Extent::cut);
  }
  SUBCASE("an integral has the hours inside the window")
  {
    check_weights(stages,
                  rolling_window(stages, 0, 2, 12, Duration),
                  {2, 5, 5, 0},
                  Extent::whole);
    check_weights(stages,
                  rolling_window(stages, 0, 1, 12, Duration),
                  {5, 5, 0, 0},
                  Extent::cut);
    const auto window = rolling_window(stages, 0, 1, 12, Mean);
    REQUIRE(window.has_value());
    CHECK(window->hours == doctest::Approx(12.0));
  }
}

TEST_CASE("Time windows - rolling over several stages")  // NOLINT
{
  using namespace time_windows_test;
  using enum TimeAggWeight;
  std::vector stages {
      window_stage(1, StageKind::Chronological, {4, 4}),
      window_stage(2, StageKind::Chronological, {4, 4}),
  };

  SUBCASE("the previous stage of the phase")
  {
    check_weights(stages,
                  rolling_window(stages, 1, 0, 12, Count),
                  {1, 1, 1, 0},
                  Extent::whole);
    check_weights(stages,
                  rolling_window(stages, 1, 0, 10, Duration),
                  {2, 4, 4, 0},
                  Extent::whole);
  }
  SUBCASE("a stage in another phase is an error only when it is needed")
  {
    stages[1].phase = 1;
    check_error(rolling_window(stages, 1, 0, 12, Count), "another phase");
    check_weights(stages,
                  rolling_window(stages, 1, 1, 8, Duration),
                  {0, 0, 4, 4},
                  Extent::whole);
    check_weights(stages,
                  rolling_window(stages, 1, 1, 8, Count),
                  {0, 0, 1, 1},
                  Extent::whole);
  }
  SUBCASE("hours before the first ordered stage are not known")
  {
    stages[0].kind = StageKind::LoadBlocks;
    check_weights(stages,
                  rolling_window(stages, 1, 0, 12, Count),
                  {0, 0, 1, 0},
                  Extent::cut);
  }
  SUBCASE("dates that do not follow each other cut the window")
  {
    stages[0].start_date = parse_iso_date("2026-03-02");
    stages[1].start_date = parse_iso_date("2026-06-01");
    check_weights(stages,
                  rolling_window(stages, 1, 0, 12, Count),
                  {0, 0, 1, 0},
                  Extent::cut);
  }
}

TEST_CASE("Time windows - rolling in the other kinds of stage")  // NOLINT
{
  using namespace time_windows_test;
  using enum TimeAggWeight;
  std::vector stages {
      window_stage(1, StageKind::TypicalPeriod, Hours(4, 6.0)),
  };
  stages[0].repetitions = 30.0;

  SUBCASE("a typical day wraps to its end")
  {
    check_weights(stages,
                  rolling_window(stages, 0, 0, 12, Duration),
                  {6, 0, 0, 6},
                  Extent::whole);
    check_weights(stages,
                  rolling_window(stages, 0, 0, 12, Count),
                  {1, 0, 0, 1},
                  Extent::whole);
  }
  SUBCASE("a window longer than the period counts a block again")
  {
    check_weights(stages,
                  rolling_window(stages, 0, 0, 48, Count),
                  {2, 2, 2, 2},
                  Extent::whole);
    check_weights(stages,
                  rolling_window(stages, 0, 1, 30, Duration),
                  {6, 12, 6, 6},
                  Extent::whole);
  }
  SUBCASE("load blocks and point samples have no order or no hours")
  {
    stages[0].kind = StageKind::LoadBlocks;
    check_error(rolling_window(stages, 0, 0, 12, Count), "no order");
    stages[0].kind = StageKind::TypicalPeriod;
    stages[0].point_sampling = true;
    check_error(rolling_window(stages, 0, 0, 12, Count), "samples");
  }
}

TEST_CASE("Time windows - calendar weeks")  // NOLINT
{
  using namespace time_windows_test;
  using enum TimeAggWeight;
  constexpr auto week = TimeWindow::Week;

  SUBCASE("a chronological stage is cut on Monday at 00:00")
  {
    // 2026-03-04 is a Wednesday.
    const std::vector stages {
        window_stage(1, StageKind::Chronological, week_of_days(), "2026-03-04"),
    };
    check_weights(stages,
                  calendar_window(stages, 0, 0, week, Count),
                  {1, 1, 1, 1, 1, 0, 0},
                  Extent::cut);
    check_weights(stages,
                  calendar_window(stages, 0, 6, week, Duration),
                  {0, 0, 0, 0, 0, 24, 24},
                  Extent::cut);
  }
  SUBCASE("two stages of one phase share a week")
  {
    std::vector stages {
        window_stage(1, StageKind::Chronological, {24, 24}, "2026-03-02"),
        window_stage(2, StageKind::Chronological, Hours(5, 24.0), "2026-03-04"),
    };
    const Hours all(7, 1.0);
    check_weights(
        stages, calendar_window(stages, 0, 0, week, Count), all, Extent::whole);
    check_weights(
        stages, calendar_window(stages, 1, 4, week, Count), all, Extent::whole);
    stages[1].phase = 1;
    check_error(calendar_window(stages, 0, 0, week, Count), "another phase");
    check_error(calendar_window(stages, 1, 0, week, Count), "another phase");
  }
  SUBCASE("a typical period: the typical week of the stage")
  {
    std::vector stages {
        window_stage(1, StageKind::TypicalPeriod, {12, 12}),
    };
    stages[0].repetitions = 28.0;
    check_weights(stages,
                  calendar_window(stages, 0, 0, week, Duration),
                  {84, 84},
                  Extent::whole);
    check_weights(stages,
                  calendar_window(stages, 0, 0, week, Count),
                  {7, 7},
                  Extent::whole);
    CHECK(calendar_window(stages, 0, 0, week, Count).value().occurrences
          == doctest::Approx(4.0));
    stages[0].in_cycle_group = true;
    check_error(calendar_window(stages, 0, 0, week, Count), "cycle_group");
    stages[0].in_cycle_group = false;
    stages[0].repetitions = 5.0;
    check_error(calendar_window(stages, 0, 0, week, Count), "not defined");
  }
  SUBCASE("no date, no order")
  {
    const std::vector stages {
        window_stage(1, StageKind::Chronological, {24}),
        window_stage(2, StageKind::LoadBlocks, {100, 68}),
    };
    check_error(calendar_window(stages, 0, 0, week, Count), "start_date");
    check_error(calendar_window(stages, 1, 0, week, Duration), "no order");
  }
}

TEST_CASE("Time windows - calendar months")  // NOLINT
{
  using namespace time_windows_test;
  using enum TimeAggWeight;
  constexpr auto month = TimeWindow::Month;
  constexpr auto blocks = StageKind::LoadBlocks;

  SUBCASE("a dated stage is cut between two months")
  {
    const std::vector stages {
        window_stage(1, StageKind::Chronological, Hours(4, 24.0), "2026-03-30"),
    };
    check_weights(stages,
                  calendar_window(stages, 0, 0, month, Count),
                  {1, 1, 0, 0},
                  Extent::cut);
    check_weights(stages,
                  calendar_window(stages, 0, 3, month, Count),
                  {0, 0, 1, 1},
                  Extent::cut);
  }
  SUBCASE("stages of the same month, one LP or two")
  {
    std::vector stages {
        window_stage(1, blocks, {100, 260}, "", MonthType::april),
        window_stage(2, blocks, {360}, "", MonthType::april),
        window_stage(3, blocks, {744}, "", MonthType::may),
    };
    check_weights(stages,
                  calendar_window(stages, 1, 0, month, Duration),
                  {100, 260, 360, 0},
                  Extent::whole);
    check_error(calendar_window(stages, 0, 0, month, Count), "counts events");
    stages[2].phase = 1;
    check_weights(stages,
                  calendar_window(stages, 0, 0, month, Duration),
                  {100, 260, 360, 0},
                  Extent::whole);
    stages[1].phase = 1;
    check_error(calendar_window(stages, 0, 0, month, Duration),
                "another phase");
  }
  SUBCASE("a typical day repeats over the month")
  {
    std::vector stages {
        window_stage(
            1, StageKind::TypicalPeriod, {12, 12}, "", MonthType::april),
    };
    stages[0].repetitions = 30.0;
    check_weights(stages,
                  calendar_window(stages, 0, 0, month, Count),
                  {30, 30},
                  Extent::whole);
    check_weights(stages,
                  calendar_window(stages, 0, 0, month, Duration),
                  {360, 360},
                  Extent::whole);
  }
  SUBCASE("a part of a month at the edge of the horizon")
  {
    const std::vector stages {
        window_stage(1, blocks, {300}, "", MonthType::april),
    };
    check_weights(stages,
                  calendar_window(stages, 0, 0, month, Duration),
                  {300},
                  Extent::cut);
  }
  SUBCASE("no month, or two years of the same month")
  {
    const std::vector unknown {
        window_stage(1, blocks, {720}),
    };
    check_error(calendar_window(unknown, 0, 0, month, Duration), "Stage.month");
    const std::vector years {
        window_stage(1, blocks, {720}, "", MonthType::april),
        window_stage(2, blocks, {720}, "", MonthType::april),
    };
    check_error(calendar_window(years, 0, 0, month, Duration),
                "more than one month");
    const std::vector dated {
        window_stage(1, blocks, {720}, "2026-04-01", MonthType::april),
        window_stage(2, blocks, {720}, "2027-04-01", MonthType::april),
    };
    check_weights(dated,
                  calendar_window(dated, 0, 0, month, Duration),
                  {720, 0},
                  Extent::whole);
  }
}

TEST_CASE("Time windows - grammar")  // NOLINT
{
  const auto agg_of = [](std::string_view text)
  {
    const auto expr = ConstraintParser::parse(text);
    REQUIRE(expr.terms.size() == 1);
    REQUIRE(expr.terms.front().time_agg);
    return *expr.terms.front().time_agg;
  };

  SUBCASE("windows")
  {
    const auto rolling = agg_of(
        "sum{b in rolling(12)} (commitment('u1').startup "
        "+ commitment('u2').startup) <= 3");
    CHECK(rolling.window == TimeWindow::Rolling);
    CHECK(rolling.window_hours == doctest::Approx(12.0));
    CHECK(rolling.weight == TimeAggWeight::Count);
    CHECK(rolling.inner.size() == 2);
    CHECK(agg_of("sum{b in week} dur[b] * flow('q').flow <= 3").window
          == TimeWindow::Week);
    CHECK(agg_of("sum{b in month} dur[b] * flow('q').flow <= 3").weight
          == TimeAggWeight::Duration);
    CHECK(agg_of("mean{b in month} flow('q').flow >= 140").weight
          == TimeAggWeight::Mean);
    CHECK(agg_of("mean{b in stage} flow('q').flow >= 140").window
          == TimeWindow::Stage);
    CHECK(agg_of("sum{b in day} flow('q').flow >= 140").window
          == TimeWindow::Day);
  }
  SUBCASE("`mean`, `week` and `rolling` stay free as names of params")
  {
    const auto expr = ConstraintParser::parse(
        "mean * generator('g1').generation <= week + rolling");
    CHECK(expr.terms.size() == 3);
    CHECK_FALSE(ConstraintParser::is_reserved_name("mean"));
    CHECK_FALSE(ConstraintParser::is_reserved_name("week"));
    CHECK_FALSE(ConstraintParser::is_reserved_name("rolling"));
  }
  SUBCASE("errors")
  {
    for (const std::string_view bad :
         {
             "sum{b in year} line('l').flow <= 1",
             "sum{b in rolling} line('l').flow <= 1",
             "sum{b in rolling()} line('l').flow <= 1",
             "sum{b in rolling(0)} line('l').flow <= 1",
             "sum{b in rolling(-3)} line('l').flow <= 1",
             "sum{b in rolling(99999)} line('l').flow <= 1",
             "sum{b in rolling(12} line('l').flow <= 1",
             "mean{b in week} dur[b] * line('l').flow <= 1",
             "abs(sum{b in week} line('l').flow) <= 1",
             "max(sum{b in rolling(3)} line('l').flow, 2) <= 9",
             "if stage = 1 then (sum{b in week} line('l').flow) <= 1",
             "sum{b in week} sum{c in day} line('l').flow <= 1",
             "sum{b in stage} sum{c in week} line('l').flow <= 1",
             "sum{b in week} line(1).flow - sum{b in month} line(1).flow <= 1",
             "sum{b in week} line(1).flow <= sum{b in rolling(3)} line(1).flow",
         })
    {
      CAPTURE(bad);
      CHECK_THROWS_AS((void)ConstraintParser::parse(bad),
                      std::invalid_argument);
    }
  }
}

TEST_CASE("Time windows - Stage.start_date")  // NOLINT
{
  using namespace time_windows_test;
  const auto stage = daw::json::from_json<Stage>(
      R"({"uid": 1, "first_block": 0, "count_block": 1,
          "start_date": "2026-03-02"})",
      StrictParsePolicy);
  CHECK(stage.start_date.value_or("") == "2026-03-02");
  CHECK(daw::json::to_json(stage).contains("2026-03-02"));

  auto planning = make_case(
      {
          chronological({1}, "2026-02-30"),
      },
      {});
  const auto errors = validate_planning(planning).errors;
  CHECK(std::ranges::any_of(
      errors, [](const auto& e) { return e.contains("start_date"); }));
}

TEST_CASE("Time windows - rolling energy, solved")  // NOLINT
{
  using namespace time_windows_test;
  const std::string at_most_150 =
      "sum{b in rolling(3)} dur[b] * generator('g1').generation <= 150";

  SUBCASE("chronological: 300 of 600 MWh are cheap")
  {
    const auto r = solve(
        {
            chronological(six_hours()),
        },
        at_most_150);
    CHECK(r.cost == doctest::Approx(300.0 + 3000.0));
    CHECK(r.row_blocks == std::vector {1, 2, 3, 4, 5, 6});
    CHECK(r.row_terms == std::vector {1, 2, 3, 3, 3, 3});
  }
  SUBCASE("typical period: the window wraps")
  {
    // 100 + 50 + 0 + 100 MWh in four real hours, 200 MWh in a cycle.
    auto stage = chronological(Hours(4, 1.0));
    CHECK(solve(
              {
                  stage,
              },
              at_most_150)
              .cost
          == doctest::Approx(250.0 + 1500.0));
    stage.stage.periodic = true;
    const auto r = solve(
        {
            stage,
        },
        at_most_150);
    CHECK(r.cost == doctest::Approx(200.0 + 2000.0));
    CHECK(r.row_terms == std::vector {3, 3, 3, 3});
  }
  SUBCASE("load blocks: an error, and for(...) avoids it")
  {
    const std::vector stages {
        chronological(six_hours()),
        load_blocks({6}, {}),
    };
    CHECK(build_error(stages, at_most_150).contains("no order"));
    const auto r = solve(stages, at_most_150 + ", for(stage in chronological)");
    CHECK(r.cost == doctest::Approx(3300.0 + 600.0));
  }
  SUBCASE("two stages of one LP")
  {
    // 150 MWh in the six hours of the two stages.
    const std::string expr =
        "sum{b in rolling(6)} dur[b] * generator('g1').generation <= 150";
    std::vector stages {
        chronological(Hours(3, 1.0)),
        chronological(Hours(3, 1.0)),
    };
    const auto r = solve(stages, expr);
    CHECK(r.cost == doctest::Approx(150.0 + 4500.0));
    CHECK(r.row_terms == std::vector {1, 2, 3, 4, 5, 6});

    stages[1].phase = 1;
    CHECK(build_error(stages, expr).contains("another phase"));
    CHECK(build_error(stages, expr + ", for(stage = 1)").empty());
  }
  SUBCASE("a minimum needs the whole window")
  {
    const auto r = solve(
        {
            chronological(six_hours()),
        },
        "sum{b in rolling(3)} dur[b] * generator('g2').generation >= 150");
    CHECK(r.row_blocks == std::vector {3, 4, 5, 6});
    CHECK(r.cost == doctest::Approx(300.0 + 3000.0));
  }
  SUBCASE("the same limit as a mean")
  {
    const auto r = solve(
        {
            chronological(six_hours()),
        },
        "mean{b in rolling(3)} generator('g1').generation <= 50");
    CHECK(r.cost == doctest::Approx(300.0 + 3000.0));
    CHECK(r.row_blocks.size() == 6);
  }
}

TEST_CASE("Time windows - starts two hours apart, solved as a MIP")  // NOLINT
{
  using namespace time_windows_test;
  // 150 MW need both units of 100 MW (10 USD/MWh) from the first hour; the
  // rule leaves one start in any two hours, so 50 MW come from the backup
  // (100 USD/MWh) in hours 1 and 2.
  auto planning = make_case(
      {
          chronological(Hours(4, 1.0)),
      },
      {
          rule("sum{b in rolling(2)} (commitment('u1').startup "
               "+ commitment('u2').startup) <= 1"),
      });
  auto& system = planning.system;
  system.demand_array.front().capacity = 150.0;
  system.generator_array = {};
  for (const int uid : {1, 2}) {
    system.generator_array.push_back({
        .uid = Uid {uid},
        .name = uid == 1 ? "g1" : "g2",
        .bus = Uid {1},
        .gcost = 10.0,
        .capacity = 100.0,
    });
    system.commitment_array.push_back({
        .uid = Uid {uid},
        .name = uid == 1 ? "u1" : "u2",
        .generator = Uid {uid},
        .pmin = 40.0,
        .initial_status = 0.0,
    });
  }
  system.generator_array.push_back({
      .uid = Uid {3},
      .name = "backup",
      .bus = Uid {1},
      .gcost = 100.0,
      .capacity = 500.0,
  });
  auto free = planning;
  free.system.user_constraint_array.clear();
  CHECK(solve(std::move(free)).cost == doctest::Approx(6000.0));
  CHECK(solve(std::move(planning)).cost == doctest::Approx(15'000.0));
}

TEST_CASE("Time windows - weeks, solved")  // NOLINT
{
  using namespace time_windows_test;

  SUBCASE("a week from Wednesday has a part of two weeks")
  {
    const std::vector stages {
        chronological(week_of_days(), "2026-03-04"),
    };
    const auto limit = solve(
        stages, "sum{b in week} dur[b] * generator('g1').generation <= 3600");
    // One row per week, at its last block (Sunday, then Tuesday).
    CHECK(limit.row_blocks == std::vector {5, 7});
    CHECK(limit.row_terms == std::vector {5, 2});
    CHECK(limit.cost == doctest::Approx(7200.0 + 96'000.0));

    // A minimum over a part of a week is not written ...
    const auto minimum = solve(
        stages, "sum{b in week} dur[b] * generator('g2').generation >= 4800");
    CHECK(minimum.row_blocks.empty());
    CHECK(minimum.cost == doctest::Approx(16'800.0));

    // ... and the mean of the known hours is.
    const auto mean =
        solve(stages, "mean{b in week} generator('g2').generation >= 20");
    CHECK(mean.row_blocks == std::vector {5, 7});
    CHECK(mean.cost == doctest::Approx(33'600.0 + 13'440.0));
  }
  SUBCASE("a whole week")
  {
    const auto r = solve(
        {
            chronological(week_of_days(), "2026-03-02"),
        },
        "sum{b in week} dur[b] * generator('g2').generation >= 4800");
    CHECK(r.row_blocks == std::vector {7});
    CHECK(r.cost == doctest::Approx(48'000.0 + 12'000.0));
  }
  SUBCASE("a typical day: one typical week")
  {
    auto stage = chronological({336, 336});
    stage.stage.period_hours = 24.0;
    const auto r = solve(
        {
            stage,
        },
        "sum{b in week} dur[b] * generator('g1').generation <= 8400");
    CHECK(r.row_blocks == std::vector {2});
    CHECK(r.cost == doctest::Approx(33'600.0 + 336'000.0));
  }
  SUBCASE("errors")
  {
    const std::string expr = "sum{b in week} generator('g1').generation <= 1";
    CHECK(build_error(
              {
                  chronological(week_of_days()),
              },
              expr)
              .contains("start_date"));
    CHECK(build_error(
              {
                  load_blocks({168}, {}),
              },
              expr)
              .contains("no order"));
    CHECK(build_error(
              {
                  chronological(week_of_days(), "2026-03-02"),
              },
              expr + ", for(block in 1..3)")
              .contains("part of a `week`"));
  }
}

TEST_CASE("Time windows - months, solved")  // NOLINT
{
  using namespace time_windows_test;
  const std::string half =
      "sum{b in month} dur[b] * generator('g1').generation <= 36000";
  std::vector stages {
      load_blocks({360}, MonthType::april),
      load_blocks({360}, MonthType::april),
      load_blocks({200, 520}, MonthType::may),
  };

  SUBCASE("two stages of April and one of May")
  {
    const auto r = solve(stages, half);
    CHECK(r.row_blocks == std::vector {2, 4});
    CHECK(r.row_terms == std::vector {2, 2});
    CHECK(r.cost == doctest::Approx(72'000.0 + 720'000.0));
    const auto mean =
        solve(stages, "mean{b in month} generator('g1').generation <= 50");
    CHECK(mean.cost == doctest::Approx(r.cost));
  }
  SUBCASE("a phase that ends with a month has the same rows")
  {
    stages[2].phase = 1;
    const auto r = solve(stages, half);
    CHECK(r.row_blocks.size() == 2);
    CHECK(r.cost == doctest::Approx(72'000.0 + 720'000.0));
  }
  SUBCASE("a month in two phases is an error that names the state")
  {
    stages[1].phase = 1;
    stages[2].phase = 1;
    const auto error = build_error(stages, half);
    CHECK(error.contains("another phase"));
    CHECK(error.contains("block_state"));
  }
  SUBCASE("a clause cannot cut a month")
  {
    CHECK(build_error(stages, half + ", for(stage = 1)")
              .contains("part of a `month`"));
    CHECK(solve(stages, half + ", for(stage = 3)").row_blocks
          == std::vector {4});
  }
  SUBCASE("terms outside the window")
  {
    const std::string expr =
        "sum{b in month} dur[b] * generator('g1').generation"
        " - 9 * generator('g2').generation <= 0";
    CHECK(build_error(stages, expr).contains("changes from block to block"));
    // The same between the two stages of April, of one block each.
    stages.pop_back();
    CHECK(build_error(stages, expr).contains("changes from block to block"));
    CHECK(build_error(stages, half, "stage").contains("scope stage"));
    CHECK(build_error(stages, half, {}, true).contains("daily_sum"));
  }
  SUBCASE("a soft limit costs per MWh in both forms")
  {
    // 5 USD/MWh to use g1 over the limit, instead of 9 more in g2.
    for (const std::string_view expr :
         {
             "sum{b in month} dur[b] * generator('g1').generation <= 36000",
             "mean{b in month} generator('g1').generation <= 50",
         })
    {
      CAPTURE(expr);
      auto soft = rule(std::string {expr});
      soft.penalty = 5.0;
      const auto r = solve(make_case(
          {
              load_blocks({720}, MonthType::april),
          },
          {
              soft,
          }));
      CHECK(r.cost == doctest::Approx(72'000.0 + 180'000.0));
    }
  }
}

TEST_CASE("Time windows - a month in two phases with a state")  // NOLINT
{
  using namespace time_windows_test;
  // The total written by hand: `used` grows with the energy of g1 and goes
  // from phase to phase; the limit is at the last stage of the month.
  auto planning = make_case(
      {
          load_blocks({360}, MonthType::april, 0),
          load_blocks({360}, MonthType::april, 1),
      },
      {
          UserConstraint {
              .uid = Uid {1},
              .name = "used_balance",
              .expression = "decision_variable('used').value "
                            "- prev(decision_variable('used').value) "
                            "- generator('g1').generation * block.duration = 0",
          },
          UserConstraint {
              .uid = Uid {2},
              .name = "april",
              .expression = "decision_variable('used').value <= 36000",
          },
      });
  planning.system.decision_variable_array = {
      {
          .uid = Uid {1},
          .name = "used",
          .lower_bound = 0.0,
          .scope = "block",
          .link = true,
          .block_state = true,
          .initial_value = 0.0,
      },
  };
  CHECK(solve(std::move(planning)).cost
        == doctest::Approx(36'000.0 + 360'000.0));
}

TEST_CASE("Time windows - `stage` and `day` keep their rows")  // NOLINT
{
  using namespace time_windows_test;
  const std::vector two_days {
      chronological(Hours(8, 6.0)),
  };

  SUBCASE("day: one row per block with the blocks of its day")
  {
    const auto r = solve(
        two_days, "sum{b in day} dur[b] * generator('g1').generation <= 1200");
    CHECK(r.row_blocks == std::vector {1, 2, 3, 4, 5, 6, 7, 8});
    CHECK(r.row_terms == std::vector(8, 4));
    CHECK(r.cost == doctest::Approx(2400.0 + 24'000.0));
  }
  SUBCASE("stage: one row per stage, and its mean")
  {
    for (const std::string_view expr :
         {
             "sum{b in stage} dur[b] * generator('g1').generation <= 2400",
             "mean{b in stage} generator('g1').generation <= 50",
         })
    {
      CAPTURE(expr);
      auto constraint = rule(std::string {expr});
      constraint.scope = "stage";
      const auto r = solve(make_case(two_days,
                                     {
                                         constraint,
                                     }));
      CHECK(r.row_blocks == std::vector {1});
      CHECK(r.row_terms == std::vector {8});
      CHECK(r.cost == doctest::Approx(2400.0 + 24'000.0));
    }
  }
}
