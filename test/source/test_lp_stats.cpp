/**
 * @file      test_lp_stats.hpp
 * @brief     Unit tests for ScenePhaseLPStats and log_lp_stats_summary
 * @date      2026-03-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_ranges.hpp>
#include <gtopt/lp_stats.hpp>

#include "log_capture.hpp"

using namespace gtopt;

TEST_CASE("ScenePhaseLPStats coeff_ratio")  // NOLINT
{
  SUBCASE("normal ratio")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 1000.0;
    stats.stats_min_abs = 0.01;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 10;

    CHECK(stats.coeff_ratio() == doctest::Approx(100000.0));
  }

  SUBCASE("equal min and max returns 1.0")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 5.0;
    stats.stats_min_abs = 5.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {0};
    stats.stats_nnz = 10;

    CHECK(stats.coeff_ratio() == doctest::Approx(1.0));
  }

  SUBCASE("zero min_abs returns 1.0")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 100.0;
    stats.stats_min_abs = 0.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 10;

    CHECK(stats.coeff_ratio() == doctest::Approx(1.0));
  }

  SUBCASE("negative min_col returns 1.0")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 100.0;
    stats.stats_min_abs = 1.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = std::nullopt;
    stats.stats_nnz = 10;

    CHECK(stats.coeff_ratio() == doctest::Approx(1.0));
  }

  SUBCASE("zero nnz returns 1.0")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 100.0;
    stats.stats_min_abs = 1.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 0;

    CHECK(stats.coeff_ratio() == doctest::Approx(1.0));
  }

  SUBCASE("max double min_abs returns 1.0")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 100.0;
    stats.stats_min_abs = std::numeric_limits<double>::max();
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 10;

    CHECK(stats.coeff_ratio() == doctest::Approx(1.0));
  }
}

TEST_CASE("ScenePhaseLPStats quality_label")  // NOLINT
{
  SUBCASE("excellent - ratio <= 1e3")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 100.0;
    stats.stats_min_abs = 1.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 10;

    CHECK(std::string_view(stats.quality_label()) == "excellent");
  }

  SUBCASE("good - ratio <= 1e5")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 10000.0;
    stats.stats_min_abs = 1.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 10;

    CHECK(std::string_view(stats.quality_label()) == "good");
  }

  SUBCASE("fair - ratio <= 1e7")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 1e6;
    stats.stats_min_abs = 1.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 10;

    CHECK(std::string_view(stats.quality_label()) == "fair");
  }

  SUBCASE("poor - ratio > 1e7")
  {
    ScenePhaseLPStats stats;
    stats.stats_max_abs = 1e9;
    stats.stats_min_abs = 1.0;
    stats.stats_max_col = ColIndex {0};
    stats.stats_min_col = ColIndex {1};
    stats.stats_nnz = 10;

    CHECK(std::string_view(stats.quality_label()) == "poor");
  }

  SUBCASE("default stats - ratio 1.0 is excellent")
  {
    const ScenePhaseLPStats stats;
    CHECK(std::string_view(stats.quality_label()) == "excellent");
  }
}

TEST_CASE("log_lp_stats_summary - empty entries")  // NOLINT
{
  // Should not crash with empty input
  const std::vector<ScenePhaseLPStats> empty;
  log_lp_stats_summary(empty);
}

TEST_CASE("log_lp_stats_summary - single entry")  // NOLINT
{
  std::vector<ScenePhaseLPStats> entries;
  entries.push_back({
      .scene_uid = 1,
      .phase_uid = 1,
      .num_vars = 100,
      .num_constraints = 50,
      .stats_nnz = 500,
      .stats_zeroed = 0,
      .stats_max_abs = 1000.0,
      .stats_min_abs = 1.0,
      .stats_max_col = ColIndex {10},
      .stats_min_col = ColIndex {20},
      .stats_max_col_name = "gen_p",
      .stats_min_col_name = "theta",
  });
  // Should log without error
  log_lp_stats_summary(entries);
}

TEST_CASE("log_lp_stats_summary - above threshold triggers detail")  // NOLINT
{
  std::vector<ScenePhaseLPStats> entries;
  entries.push_back({
      .scene_uid = 1,
      .phase_uid = 1,
      .num_vars = 100,
      .num_constraints = 50,
      .stats_nnz = 500,
      .stats_zeroed = 5,
      .stats_max_abs = 1e9,
      .stats_min_abs = 0.001,
      .stats_max_col = ColIndex {10},
      .stats_min_col = ColIndex {20},
      .stats_max_col_name = "gen_p",
      .stats_min_col_name = "theta",
  });
  // Should log detailed table (ratio > 1e7)
  log_lp_stats_summary(entries, 1e7);
}

TEST_CASE(  // NOLINT
    "log_lp_stats_summary - empty col names in detail logging")
{
  std::vector<ScenePhaseLPStats> entries;
  entries.push_back({
      .scene_uid = 1,
      .phase_uid = 1,
      .num_vars = 100,
      .num_constraints = 50,
      .stats_nnz = 500,
      .stats_zeroed = 0,
      .stats_max_abs = 1e10,
      .stats_min_abs = 0.0001,
      .stats_max_col = ColIndex {5},
      .stats_min_col = ColIndex {15},
      // empty names — exercises the branch without column names
  });
  // Ratio = 1e14 > 1e7 → triggers detailed output with empty col names
  log_lp_stats_summary(entries, 1e7);
}

TEST_CASE(  // NOLINT
    "log_lp_stats_summary - zeroed entries in summary line")
{
  std::vector<ScenePhaseLPStats> entries;
  entries.push_back({
      .scene_uid = 1,
      .phase_uid = 1,
      .num_vars = 50,
      .num_constraints = 25,
      .stats_nnz = 200,
      .stats_zeroed = 3,
      .stats_max_abs = 10.0,
      .stats_min_abs = 1.0,
      .stats_max_col = ColIndex {0},
      .stats_min_col = ColIndex {1},
      .stats_max_col_name = "x",
      .stats_min_col_name = "y",
  });
  // Ratio = 10 < 1e7 → summary line path, but with stats_zeroed > 0
  log_lp_stats_summary(entries, 1e7);
}

TEST_CASE(  // NOLINT
    "log_lp_stats_summary - multiple entries with global max update")
{
  std::vector<ScenePhaseLPStats> entries;
  entries.push_back({
      .scene_uid = 1,
      .phase_uid = 1,
      .num_vars = 50,
      .num_constraints = 25,
      .stats_nnz = 100,
      .stats_max_abs = 100.0,
      .stats_min_abs = 1.0,
      .stats_max_col = ColIndex {0},
      .stats_min_col = ColIndex {1},
      .stats_max_col_name = "a",
      .stats_min_col_name = "b",
  });
  entries.push_back({
      .scene_uid = 1,
      .phase_uid = 2,
      .num_vars = 50,
      .num_constraints = 25,
      .stats_nnz = 100,
      .stats_max_abs = 500.0,  // higher max
      .stats_min_abs = 0.5,  // lower min
      .stats_max_col = ColIndex {2},
      .stats_min_col = ColIndex {3},
      .stats_max_col_name = "c",
      .stats_min_col_name = "d",
  });
  // Global ratio = 500/0.5 = 1000 < 1e7 → summary line
  log_lp_stats_summary(entries, 1e7);
}

TEST_CASE(  // NOLINT
    "log_lp_stats_summary - detail with zeroed and multiple entries")
{
  std::vector<ScenePhaseLPStats> entries;
  entries.push_back({
      .scene_uid = 0,
      .phase_uid = 0,
      .num_vars = 50,
      .num_constraints = 25,
      .stats_nnz = 100,
      .stats_zeroed = 2,
      .stats_max_abs = 1e9,
      .stats_min_abs = 0.001,
      .stats_max_col = ColIndex {0},
      .stats_min_col = ColIndex {1},
      .stats_max_col_name = "x",
      .stats_min_col_name = "y",
  });
  entries.push_back({
      .scene_uid = 0,
      .phase_uid = 1,
      .num_vars = 50,
      .num_constraints = 25,
      .stats_nnz = 100,
      .stats_zeroed = 1,
      .stats_max_abs = 1e10,
      .stats_min_abs = 0.0001,
      .stats_max_col = ColIndex {2},
      .stats_min_col = ColIndex {3},
  });
  // Ratio > 1e7 → detail path, with global zeroed > 0
  log_lp_stats_summary(entries, 1e7);
}

TEST_CASE("MagnitudeScan skips zeros, infinities and NaN")  // NOLINT
{
  MagnitudeScan scan;
  scan.add(0.0, 0);
  scan.add(1e30, 1);
  scan.add(-std::numeric_limits<double>::infinity(), 2);
  scan.add(std::numeric_limits<double>::quiet_NaN(), 3);
  CHECK(scan.empty());
  scan.add(-5.0, 4);
  scan.add(2.0, 5);
  scan.add(-2.0, 6);  // equal magnitude: the first one stays
  CHECK_FALSE(scan.empty());
  CHECK(scan.min() == doctest::Approx(2.0));
  CHECK(scan.min_position() == 5);
  CHECK(scan.max() == doctest::Approx(5.0));
  CHECK(scan.max_position() == 4);
}

TEST_CASE("LinearProblem flatten: ranges of the scaled LP with names")
{
  LinearProblem lp("ranges");
  const auto col = [&lp](std::string_view cls,
                         std::string_view var,
                         int uid,
                         double low,
                         double upp,
                         double cost)
  {
    return lp.add_col(SparseCol {
        .lowb = low,
        .uppb = upp,
        .cost = cost,
        .class_name = cls,
        .variable_name = var,
        .variable_uid = Uid {uid},
    });
  };
  const auto g1 = col("Generator", "generation", 1, 0.0, 250.0, 40.0);
  const auto g2 = col("Generator", "generation", 2, 0.0, 1e30, 90000.0);
  // Fixed: the cost does not count, the bound does.
  const auto fx = col("FlowRight", "flow", 7, 1.32e-15, 1.32e-15, 5e8);
  SparseRow balance {
      .class_name = "Bus",
      .constraint_name = "balance",
      .variable_uid = Uid {3},
  };
  balance[g1] = 1.0;
  balance[g2] = 0.25;
  (void)lp.add_row(std::move(balance.equal(120.0)));  // NOLINT
  SparseRow cap {
      .class_name = "Reservoir",
      .constraint_name = "volume",
      .variable_uid = Uid {4},
  };
  cap[g2] = 0.0036;
  cap[fx] = 8.0;
  (void)lp.add_row(std::move(cap.less_equal(0.5)));  // NOLINT

  LpMatrixOptions opts;
  opts.compute_stats = true;
  opts.equilibration_method = LpEquilibrationMethod::none;
  opts.scale_objective = 1000.0;

  SUBCASE("values and names")
  {
    const auto flat = lp.flatten(opts);
    CHECK(format_lp_ranges(flat.stats_ranges)
          == "matrix 3.6e-03 (Generator[2].generation in Reservoir[4].volume) "
             "to 8.0e+00 (FlowRight[7].flow in Reservoir[4].volume); "
             "cost 4.0e-02 (Generator[1].generation) "
             "to 9.0e+01 (Generator[2].generation); "
             "rhs 5.0e-01 (Reservoir[4].volume) to 1.2e+02 (Bus[3].balance); "
             "bounds 1.3e-15 (FlowRight[7].flow) "
             "to 2.5e+02 (Generator[1].generation)");
  }

  SUBCASE("no statistics: no ranges")
  {
    opts.compute_stats = false;
    CHECK(lp.flatten(opts).stats_ranges.empty());
  }
}

TEST_CASE("log_lp_stats_summary prints one line of ranges")  // NOLINT
{
  const auto entry = [](int phase, double cost_max)
  {
    return ScenePhaseLPStats {
        .scene_uid = 1,
        .phase_uid = phase,
        .stats_nnz = 10,
        .stats_max_abs = 10.0,
        .stats_min_abs = 1.0,
        .stats_max_col = ColIndex {0},
        .stats_min_col = ColIndex {1},
        .ranges =
            {
                .cost =
                    {
                        .min =
                            {
                                .value = 0.1,
                                .where = "Line[1].lossp",
                            },
                        .max =
                            {
                                .value = cost_max,
                                .where = "Demand[2].fail",
                            },
                    },
            },
    };
  };

  SUBCASE("one LP")
  {
    const test::LogCapture logs;
    log_lp_stats_summary({entry(1, 5.0)});
    CHECK(
        logs.contains("LP ranges (scaled, as solved): cost 1.0e-01 "
                      "(Line[1].lossp) to 5.0e+00 (Demand[2].fail)"));
    CHECK_FALSE(logs.contains("matrix 0"));
  }

  SUBCASE("several LPs: the extremes name their cell")
  {
    const test::LogCapture logs;
    log_lp_stats_summary({entry(1, 5.0), entry(2, 7.0)});
    CHECK(
        logs.contains("cost 1.0e-01 (Line[1].lossp s1 p1) to 7.0e+00 "
                      "(Demand[2].fail s1 p2)"));
  }

  SUBCASE("no ranges: no line")
  {
    auto e = entry(1, 5.0);
    e.ranges = {};
    const test::LogCapture logs;
    log_lp_stats_summary({e});
    CHECK_FALSE(logs.contains("LP ranges"));
  }
}
