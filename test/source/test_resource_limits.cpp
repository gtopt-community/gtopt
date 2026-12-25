// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_resource_limits.cpp
 * @brief     Opt-in resource limits: simulation size, LP size,
 *            input file size
 * @date      2026-11-28
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

void write_bytes(const std::filesystem::path& p, std::size_t n)
{
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out << std::string(n, 'x');
}

}  // namespace

TEST_CASE("ResourceLimits: unset or non-positive means unlimited")  // NOLINT
{
  const ResourceLimits none {};
  CHECK(ResourceLimits::within(none.max_lp_rows, 1'000'000'000));
  CHECK(ResourceLimits::within(OptInt {0}, 5));
  CHECK(ResourceLimits::within(OptInt {-1}, 5));
  CHECK(ResourceLimits::within(OptInt {5}, 5));
  CHECK_FALSE(ResourceLimits::within(OptInt {5}, 6));

  CHECK_FALSE(none.effective_max_input_file_size().has_value());
  CHECK_FALSE(ResourceLimits {.max_input_file_size = 0.0}
                  .effective_max_input_file_size()
                  .has_value());
  CHECK_FALSE(ResourceLimits {.max_input_file_size = 1e30}
                  .effective_max_input_file_size()
                  .has_value());
  CHECK(ResourceLimits {.max_input_file_size = 1e3}
            .effective_max_input_file_size()
            .value_or(0)
        == 1000);

  // Nothing set: no check ever fires.
  CHECK_FALSE(check_simulation_limits(none, 10'000, 10'000, 1'000'000));
  CHECK_FALSE(check_lp_limits(none, "lp", 1'000'000, 1'000'000, 1'000'000));
}

TEST_CASE("ResourceLimits: merge takes the values set in the other")  // NOLINT
{
  ResourceLimits a {
      .max_scenarios = 3,
      .max_blocks = 10,
  };
  a.merge(ResourceLimits {
      .max_blocks = 20,
      .max_lp_rows = 7,
  });
  CHECK(a.max_scenarios.value_or(0) == 3);  // unset in other: kept
  CHECK(a.max_blocks.value_or(0) == 20);
  CHECK(a.max_lp_rows.value_or(0) == 7);
}

TEST_CASE("ResourceLimits: simulation and LP checks name the option")  // NOLINT
{
  const ResourceLimits lim {
      .max_scenarios = 2,
      .max_stages = 3,
      .max_blocks = 4,
      .max_lp_rows = 10,
      .max_lp_cols = 20,
      .max_lp_nonzeros = 30,
  };
  CHECK_FALSE(check_simulation_limits(lim, 2, 3, 4));
  CHECK(check_simulation_limits(lim, 3, 1, 1)
            .value_or("")
            .contains("max_scenarios"));
  CHECK(check_simulation_limits(lim, 1, 4, 1)
            .value_or("")
            .contains("max_stages"));
  const auto blocks = check_simulation_limits(lim, 1, 1, 5).value_or("");
  CHECK(blocks.contains("blocks = 5"));
  CHECK(blocks.contains("max_blocks"));

  CHECK_FALSE(check_lp_limits(lim, "lp", 10, 20, 30));
  const auto rows = check_lp_limits(lim, "cell_1_1", 11, 1, 1).value_or("");
  CHECK(rows.contains("cell_1_1"));
  CHECK(rows.contains("max_lp_rows"));
  CHECK(check_lp_limits(lim, "lp", 1, 21, 1)
            .value_or("")
            .contains("max_lp_cols"));
  CHECK(check_lp_limits(lim, "lp", 1, 1, 31)
            .value_or("")
            .contains("max_lp_nonzeros"));
}

TEST_CASE("ResourceLimits: input file size checks")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("resource_limits");
  const auto small = dir / "small.json";
  const auto big = dir / "big.json";
  write_bytes(small, 10);
  write_bytes(big, 100);

  CHECK_FALSE(check_input_file_size(big, std::nullopt));
  CHECK_FALSE(check_input_file_size(small, 50));
  CHECK_FALSE(check_input_file_size(dir / "missing.json", 50));
  const auto err = check_input_file_size(big, 50).value_or("");
  CHECK(err.contains("big.json"));
  CHECK(err.contains("100 bytes"));
  CHECK(err.contains("max_input_file_size"));

  SUBCASE("planning files: limit only from --set")
  {
    const std::vector<std::string> files {small.string(),
                                          (dir / "big").string()};
    CHECK_FALSE(check_planning_file_sizes(files, {}));
    CHECK_FALSE(check_planning_file_sizes(
        files, {"resource_limits.max_input_file_size=1000"}));
    // `big` (no extension) resolves to big.json.
    CHECK(check_planning_file_sizes(files,
                                    {"resource_limits.max_input_file_size=50"})
              .value_or("")
              .contains("big.json"));
    CHECK_FALSE(check_planning_file_sizes(
        files, {"resource_limits.max_input_file_size=null"}));
    CHECK_FALSE(check_planning_file_sizes(
        files, {"resource_limits.max_input_file_size=abc"}));
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("ResourceLimits: JSON options round trip")  // NOLINT
{
  constexpr std::string_view json = R"({
      "resource_limits": {
        "max_scenarios": 4,
        "max_blocks": 100,
        "max_lp_nonzeros": 5000,
        "max_input_file_size": 1e9
      }
  })";
  const auto options = daw::json::from_json<PlanningOptions>(json);
  const auto& rl = options.resource_limits;
  CHECK(rl.max_scenarios.value_or(0) == 4);
  CHECK(rl.max_blocks.value_or(0) == 100);
  CHECK(rl.max_lp_nonzeros.value_or(0) == 5000);
  CHECK_FALSE(rl.max_stages.has_value());
  CHECK(rl.effective_max_input_file_size().value_or(0) == 1'000'000'000);

  const auto out = daw::json::to_json(options);
  CHECK(out.contains("\"max_lp_nonzeros\""));
  const auto back = daw::json::from_json<PlanningOptions>(out);
  CHECK(back.resource_limits.max_blocks.value_or(0) == 100);
}

TEST_CASE("ResourceLimits: validate_planning and LP build enforce")  // NOLINT
{
  SUBCASE("no limits: the case validates and builds")
  {
    auto planning = make_single_phase_planning();
    CHECK(validate_planning(planning).ok());
    CHECK_NOTHROW(PlanningLP {std::move(planning)});
  }

  SUBCASE("max_blocks below the simulation is a validation error")
  {
    auto planning = make_single_phase_planning();
    planning.options.resource_limits.max_blocks = 0;  // 0 = unlimited
    CHECK(validate_planning(planning).ok());
    planning.simulation.block_array.push_back(Block {
        .uid = Uid {2},
        .duration = 1.0,
    });
    planning.simulation.stage_array.front().count_block = 2;
    planning.options.resource_limits.max_blocks = 1;
    const auto r = validate_planning(planning);
    CHECK_FALSE(r.ok());
    CHECK(std::ranges::any_of(r.errors,
                              [](const std::string& e)
                              { return e.contains("max_blocks"); }));
  }

  SUBCASE("max_lp_rows below the LP size aborts the build")
  {
    auto planning = make_single_phase_planning();
    planning.options.resource_limits.max_lp_rows = 1'000'000;
    CHECK_NOTHROW(PlanningLP {planning});
    planning.options.resource_limits.max_lp_rows = 0;  // unlimited
    CHECK_NOTHROW(PlanningLP {planning});
    planning.options.resource_limits.max_lp_cols = 1;
    CHECK_THROWS_AS(PlanningLP {planning}, ResourceLimitError);
  }
}

TEST_CASE("ResourceLimits: a compressed PAMPL table is capped")  // NOLINT
{
  // 20,000 identical rows: 80 kB of text in a .zst of a few hundred bytes.
  const auto dir = gtopt::test::unique_test_dir("pampl_table_cap");
  {
    std::ofstream csv(dir / "plain.csv");
    csv << "k,v\n";
    for (int i = 0; i < 20'000; ++i) {
      csv << "1,2\n";
    }
  }
  REQUIRE(fio::compress_file_atomic(
              dir / "plain.csv", dir / "t.csv.zst", fio::FileCodec::zstd)
              .has_value());
  const auto parse = [&](std::optional<std::uint64_t> cap)
  {
    return PamplParser::parse(R"(table t IN ")"
                                  + (dir / "t.csv.zst").generic_string()
                                  + R"(": [k], v;)",
                              Uid {1},
                              {},
                              "<pampl>",
                              nullptr,
                              cap);
  };
  // Over the cap: an error that names the file, never a partial table.
  std::string what;
  try {
    std::ignore = parse(std::uint64_t {10'000});
  } catch (const PamplParseError& e) {
    what = e.what();
  }
  CHECK(what.contains("t.csv.zst"));
  CHECK(what.contains("max_input_file_size"));

  // The option reaches the reader through the planning options too.
  std::ofstream(dir / "uc.pampl") << R"(table t IN "t.csv.zst": [k], v;)";
  Planning planning;
  planning.options.input_directory = dir.string();
  planning.options.resource_limits.max_input_file_size = 10'000.0;
  planning.system.user_constraint_file = "uc.pampl";
  const auto loaded = load_user_constraints(planning);
  REQUIRE_FALSE(loaded.has_value());
  CHECK(loaded.error().contains("max_input_file_size"));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}
