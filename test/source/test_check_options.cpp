// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_check_options.cpp
 * @brief     `gtopt --check-options`: resolve, validate and echo options
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_cli.hpp>
#include <spdlog/spdlog.h>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr auto check_options_case_json = R"({
  "options": {
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {"demand_fail_cost": 1000}
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "check_options",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
})";

struct CheckRun
{
  int code {-1};
  std::string stdout_text;
};

/// Runs gtopt_cli_main with std::cout captured (`--check-options` prints
/// the options JSON on the process stdout).
CheckRun run_check(const std::vector<std::string>& args)
{
  const auto level = spdlog::get_level();
  std::ostringstream captured;
  auto* const saved = std::cout.rdbuf(captured.rdbuf());
  std::ostringstream out;
  std::ostringstream err;
  const int code = gtopt_cli_main(args, out, err, /*stdout_is_tty=*/true);
  std::cout.rdbuf(saved);
  spdlog::set_level(level);
  return CheckRun {
      .code = code,
      .stdout_text = captured.str(),
  };
}

}  // namespace

TEST_CASE("gtopt --check-options resolves and echoes the options")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("check_options");
  const auto json = dir / "case.json";
  std::ofstream(json) << check_options_case_json;
  const auto out_dir = dir / "out";

  SUBCASE("valid options: rc 0, merged options on stdout, no outputs")
  {
    const auto r = run_check({
        json.string(),
        "--check-options",
        "--quiet",
        "--output-directory",
        out_dir.string(),
        "--set",
        "sddp_options.max_iterations=7",
        "--use-single-bus",
    });
    CHECK(r.code == 0);
    // --set, the CLI flag and the planning JSON are all merged
    CHECK(r.stdout_text.contains(R"("max_iterations":7)"));
    CHECK(r.stdout_text.contains(R"("use_single_bus":true)"));
    CHECK(r.stdout_text.contains(R"("output_format":"csv")"));
    // nothing is built, solved or written
    CHECK_FALSE(std::filesystem::exists(out_dir / "gtopt_state.json"));
    CHECK_FALSE(std::filesystem::exists(out_dir / "solution.csv"));
  }

  SUBCASE("a .gtopt.conf value below the JSON is echoed")
  {
    const auto conf = dir / "fuzz.conf";
    std::ofstream(conf) << "[gtopt]\nsddp-max-iterations = 11\n";
    const auto r = run_check({
        json.string(),
        "--check-options",
        "--quiet",
        "--config",
        conf.string(),
        "--output-directory",
        out_dir.string(),
    });
    CHECK(r.code == 0);
    CHECK(r.stdout_text.contains(R"("max_iterations":11)"));
  }

  SUBCASE("a value the run refuses is refused by the check (exit 2)")
  {
    // integrity_options.security_checks is parsed after the options are
    // merged; --check-options must not echo a word the run rejects.
    const auto r = run_check({
        json.string(),
        "--check-options",
        "--quiet",
        "--output-directory",
        out_dir.string(),
        "--set",
        "integrity_options.security_checks=bogus",
    });
    CHECK(r.code == 2);
    CHECK(r.stdout_text.empty());
  }

  SUBCASE("the input tables are checked (exit 2), as a run does")
  {
    // The table is found next to the planning file, from any directory.
    std::string text {check_options_case_json};
    const auto put =
        [&text](const std::string& before, const std::string& after)
    {
      const auto pos = text.find(before);
      REQUIRE(pos != std::string::npos);
      text.replace(pos, before.size(), after);
    };
    put(R"("output_format": "csv",)",
        R"("output_format": "csv", "input_format": "csv",)"
        R"( "input_directory": "input",)");
    put(R"("gcost": 10.0,)", R"("gcost": 10.0, "pmin": "pmin",)");
    const auto tables = dir / "input" / "Generator";
    std::filesystem::create_directories(tables);
    std::ofstream(json, std::ios::trunc) << text;
    const auto check = [&](const char* pmin)
    {
      std::ofstream(tables / "pmin.csv", std::ios::trunc)
          << "stage,block,uid,value\n1,1,1," << pmin << '\n';
      return run_check({
          json.string(),
          "--check-options",
          "--quiet",
          "--output-directory",
          out_dir.string(),
      });
    };
    const auto bad = check("250");  // above the capacity of 200 MW
    CHECK(bad.code == 2);
    CHECK(bad.stdout_text.empty());
    const auto good = check("150");
    CHECK(good.code == 0);
    // The options are printed as given, not as resolved for the check.
    CHECK(good.stdout_text.contains(R"("input_directory":"input")"));
    CHECK_FALSE(std::filesystem::exists(out_dir / "gtopt_state.json"));
  }

  SUBCASE("an invalid planning is a non-zero exit, nothing on stdout")
  {
    const auto r = run_check({
        json.string(),
        "--check-options",
        "--quiet",
        "--set",
        "no_such_section.no_such_key=1",
    });
    CHECK(r.code != 0);
    CHECK(r.stdout_text.empty());
  }
}
