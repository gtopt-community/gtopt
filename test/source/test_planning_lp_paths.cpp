// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_planning_lp_paths.cpp
 * @brief     PlanningLP build modes (serial / full / direct parallel give
 *            the same cells), the opt-in LP memory breakdown log, and the
 *            monolithic infeasible-cell path (error LP dump, error
 *            context, detailed solver logs).
 * @date      2026-12-01 (ported 2026-12-10)
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>

#include "config_test_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// Single-bus, single-block planning; @p pmin > demand makes it infeasible
/// (the generator must inject more than the bus can absorb).
auto plpp_balance_planning(double pmin) -> Planning
{
  Simulation simulation = {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
  };
  System system = {
      .name = "balance",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .capacity = 50.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .pmin = pmin,
                  .gcost = 10.0,
                  .capacity = 200.0,
              },
          },
  };
  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.output_compression = CompressionCodec::uncompressed;
  options.method = MethodType::monolithic;
  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

auto plpp_count_prefixed(const fs::path& dir, std::string_view prefix) -> int
{
  if (!fs::exists(dir)) {
    return 0;
  }
  int n = 0;
  for (const auto& e : fs::directory_iterator(dir)) {
    n += e.path().filename().string().starts_with(prefix) ? 1 : 0;
  }
  return n;
}

}  // namespace

TEST_CASE("PlanningLP build modes produce identical cells")  // NOLINT
{
  auto shape_of = [](BuildMode mode)
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    planning.options.build_mode = mode;
    const PlanningLP plp(std::move(planning));
    std::vector<std::pair<int, int>> shape;
    for (const auto& phase_systems : plp.systems()) {
      for (const auto& sys : phase_systems) {
        shape.emplace_back(
            static_cast<int>(sys.linear_interface().get_numrows()),
            static_cast<int>(sys.linear_interface().get_numcols()));
      }
    }
    return shape;
  };

  const auto serial = shape_of(BuildMode::serial);
  REQUIRE(serial.size() == 6);  // 2 scenes × 3 phases
  CHECK(shape_of(BuildMode::direct_parallel) == serial);
  CHECK(shape_of(BuildMode::full_parallel) == serial);
  CHECK(shape_of(BuildMode::scene_parallel) == serial);
}

TEST_CASE("PlanningLP::log_lp_memory_breakdown is opt-in")  // NOLINT
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  const PlanningLP plp(std::move(planning));

  SUBCASE("silent without GTOPT_LOG_LP_MEMORY")
  {
    const gtopt::test::config::ScopedEnv env {"GTOPT_LOG_LP_MEMORY",
                                              std::nullopt};
    gtopt::test::LogCapture logs;
    plp.log_lp_memory_breakdown("quiet");
    CHECK_FALSE(logs.contains("LP-MEM"));
  }

  SUBCASE("one summary line over every cell when enabled")
  {
    const gtopt::test::config::ScopedEnv env {"GTOPT_LOG_LP_MEMORY",
                                              std::string {"1"}};
    gtopt::test::LogCapture logs;
    plp.log_lp_memory_breakdown("unit-probe");
    CHECK(logs.contains("LP-MEM [unit-probe]: cells=6"));
    CHECK(logs.contains("process RSS="));
  }
}

TEST_CASE("PlanningLP monolithic - infeasible cell reporting")  // NOLINT
{
  SUBCASE("feasible twin solves")
  {
    PlanningLP plp(plpp_balance_planning(0.0));
    auto r = plp.resolve(SolverOptions {});
    REQUIRE(r.has_value());
  }

  SUBCASE("lp_error dumps the infeasible LP and tags the error")
  {
    const auto dir = gtopt::test::unique_test_dir("plp_infeas_dump");
    auto planning = plpp_balance_planning(150.0);
    planning.options.lp_error = true;
    planning.options.log_directory = (dir / "logs").string();
    PlanningLP plp(std::move(planning));

    gtopt::test::LogCapture logs;
    auto r = plp.resolve(SolverOptions {});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("failed at scene") != std::string::npos);
    CHECK(plpp_count_prefixed(dir / "logs", "error") >= 1);
    CHECK(logs.contains("Infeasible LP written to"));

    std::error_code ec;
    fs::remove_all(dir, ec);
  }

  SUBCASE("an unwritable log directory only warns")
  {
    const auto dir = gtopt::test::unique_test_dir("plp_infeas_nodump");
    const auto blocker = dir / "blocker";
    {
      std::ofstream(blocker) << "x";
    }
    auto planning = plpp_balance_planning(150.0);
    planning.options.lp_error = true;
    planning.options.log_directory = (blocker / "logs").string();
    PlanningLP plp(std::move(planning));

    gtopt::test::LogCapture logs;
    auto r = plp.resolve(SolverOptions {});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().message.find("failed at scene") != std::string::npos);
    CHECK_FALSE(logs.contains("Infeasible LP written to"));
    CHECK(fs::is_regular_file(blocker));

    std::error_code ec;
    fs::remove_all(dir, ec);
  }

  SUBCASE("without lp_error nothing is dumped")
  {
    const auto dir = gtopt::test::unique_test_dir("plp_infeas_quiet");
    auto planning = plpp_balance_planning(150.0);
    planning.options.log_directory = (dir / "logs").string();
    PlanningLP plp(std::move(planning));
    auto r = plp.resolve(SolverOptions {});
    REQUIRE_FALSE(r.has_value());
    CHECK(plpp_count_prefixed(dir / "logs", "error") == 0);

    std::error_code ec;
    fs::remove_all(dir, ec);
  }
}

TEST_CASE("PlanningLP monolithic - detailed solver log per cell")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("plp_detailed_log");
  auto planning = plpp_balance_planning(0.0);
  planning.options.log_directory = (dir / "logs").string();
  PlanningLP plp(std::move(planning));

  SolverOptions opts;
  opts.log_mode = SolverLogMode::detailed;
  auto r = plp.resolve(opts);
  REQUIRE(r.has_value());

  // One `<solver>_sc0_ph0*` log for the single cell.
  int n = 0;
  if (fs::exists(dir / "logs")) {
    for (const auto& e : fs::directory_iterator(dir / "logs")) {
      n += e.path().filename().string().contains("_sc0_ph0") ? 1 : 0;
    }
  }
  CHECK(n >= 1);

  std::error_code ec;
  fs::remove_all(dir, ec);
}
