// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_option_input_errors.cpp
 * @brief     Bad option names and values are input errors (exit code 2)
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression tests of the 1.4.0 exit-code review:
 * - an unknown enum name in the planning JSON or a `--set`
 *   (`output_compression: "bogus"`) ended as "Unexpected critical error",
 *   exit code 3;
 * - every `--set` failure exited 1, the code of a non-optimal solve, and
 *   did not tell an unknown key from an invalid value;
 * - `regulation_ponds` and the AC-OPF strings were read lazily (exit 3 at
 *   LP build, exit 1 after the solve).
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/validate_planning.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] std::string optinerr_case_json(std::string_view extra_options)
{
  return std::string {R"({
  "options": {
    "output_compression": "uncompressed")"}
  + std::string {extra_options} + R"(
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "optinerr",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
})";
}

[[nodiscard]] std::filesystem::path optinerr_write_case(
    std::string_view tag, std::string_view extra_options = {})
{
  const auto dir = gtopt::test::unique_test_dir(tag);
  std::ofstream ofs(dir / "case.json");
  ofs << optinerr_case_json(extra_options);
  ofs.close();
  return dir / "case";
}

/// gtopt_main on the case: must fail with exit code 2 and @p needles.
void optinerr_expect_exit2(const std::filesystem::path& stem,
                           std::vector<std::string> sets,
                           const std::vector<std::string_view>& needles)
{
  const auto out = gtopt::test::unique_test_path("optinerr_out");
  const auto result = gtopt_main(MainOptions {
      .planning_files = {stem.string()},
      .output_directory = out.string(),
      .set_options = std::move(sets),
  });
  REQUIRE_FALSE(result.has_value());
  INFO(result.error());
  CHECK(classify_error_exit_code(result.error()) == 2);
  for (const auto n : needles) {
    CHECK(result.error().contains(n));
  }
}

}  // namespace

TEST_CASE("apply_set_options_checked - unknown key vs invalid value")  // NOLINT
{
  SUBCASE("an unknown key names the nearest known key")
  {
    Planning p;
    const auto r =
        apply_set_options_checked(p, {"model_options.demand_fail_cots=1"});
    REQUIRE_FALSE(r.has_value());
    const auto& e = r.error();
    CHECK(e.starts_with("Invalid --set option"));
    CHECK(e.contains("unknown option 'model_options.demand_fail_cots'"));
    CHECK(e.contains("did you mean 'model_options.demand_fail_cost'"));
    CHECK(classify_error_exit_code(e) == 2);
  }

  SUBCASE("an unknown solver option key")
  {
    Planning p;
    const auto r = apply_set_options_checked(p, {"solver_options.thread=2"});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unknown option 'solver_options.thread'"));
    CHECK(r.error().contains("'solver_options.threads'"));
  }

  SUBCASE("a wrongly typed value of a known key")
  {
    Planning p;
    const auto r =
        apply_set_options_checked(p, {"model_options.demand_fail_cost=abc"});
    REQUIRE_FALSE(r.has_value());
    CHECK(
        r.error().starts_with("Invalid --set value 'abc' for option "
                              "'model_options.demand_fail_cost'"));
    CHECK_FALSE(r.error().contains("unknown option"));
    CHECK(classify_error_exit_code(r.error()) == 2);
  }

  SUBCASE("an unknown enum name lists the valid names")
  {
    Planning p;
    for (const auto* set :
         {"output_compression=bogus", "output_format=bogus", "method=bogus"})
    {
      const auto r = apply_set_options_checked(p, {set});
      REQUIRE_FALSE(r.has_value());
      INFO(r.error());
      CHECK(r.error().starts_with("Invalid --set value 'bogus'"));
      CHECK(r.error().contains("expected:"));
      CHECK(classify_error_exit_code(r.error()) == 2);
    }
  }

  SUBCASE("a bad solver enum value")
  {
    Planning p;
    const auto r =
        apply_set_options_checked(p, {"solver_options.crossover=bogus"});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("auto, primal, dual, none"));
    CHECK(classify_error_exit_code(r.error()) == 2);
  }

  SUBCASE("valid values still apply")
  {
    Planning p;
    CHECK(apply_set_options_checked(p,
                                    {
                                        "output_format=csv",
                                        "model_options.demand_fail_cost=0",
                                        "solver_options.threads=0",
                                    })
              .has_value());
  }
}

TEST_CASE("gtopt_main - bad option names and values exit 2")  // NOLINT
{
  SUBCASE("--set with an unknown key")
  {
    optinerr_expect_exit2(optinerr_write_case("optinerr_key"),
                          {"model_options.bogus_key=1"},
                          {"unknown option 'model_options.bogus_key'"});
  }
  SUBCASE("--set output_compression=bogus")
  {
    optinerr_expect_exit2(optinerr_write_case("optinerr_oc"),
                          {"output_compression=bogus"},
                          {"output_compression", "zstd"});
  }
  SUBCASE("planning JSON output_format: bogus")
  {
    optinerr_expect_exit2(
        optinerr_write_case("optinerr_of", R"(, "output_format": "bogus")"),
        {},
        {"output_format", "parquet, csv"});
  }
  SUBCASE("planning JSON method: bogus")
  {
    optinerr_expect_exit2(
        optinerr_write_case("optinerr_method", R"(, "method": "bogus")"),
        {},
        {"method", "monolithic, sddp, cascade"});
  }
  SUBCASE("lazily read strings are checked up front")
  {
    const auto stem = optinerr_write_case("optinerr_lazy");
    for (const auto* set : {"model_options.regulation_ponds=bogus",
                            "model_options.ac_opf_mode=bogus",
                            "model_options.ac_opf_solver=bogus",
                            "model_options.ac_opf_blocks=bogus",
                            "model_options.ac_opf_warm_start=bogus"})
    {
      INFO(set);
      optinerr_expect_exit2(stem, {set}, {"Invalid planning"});
    }
  }
}

TEST_CASE("validate_planning - lazily read model option strings")  // NOLINT
{
  const auto errors_of = [](auto set_field)
  {
    Planning p;
    set_field(p.options.model_options);
    return validate_planning(p).errors;
  };
  const auto has =
      [](const std::vector<std::string>& errs, std::string_view needle)
  {
    return std::ranges::any_of(
        errs, [needle](const std::string& e) { return e.contains(needle); });
  };
  CHECK(has(errors_of([](ModelOptions& m) { m.regulation_ponds = "bogus"; }),
            "regulation_ponds: unknown value 'bogus' (expected one of: off, "
            "cyclic)"));
  CHECK(has(errors_of([](ModelOptions& m) { m.ac_opf_mode = "bogus"; }),
            "ac_opf_mode: unknown value 'bogus'"));
  CHECK(has(errors_of([](ModelOptions& m) { m.ac_opf_solver = "bogus"; }),
            "slp, ipopt"));
  CHECK(has(errors_of([](ModelOptions& m) { m.ac_opf_blocks = "bogus"; }),
            "selected, all"));
  CHECK(has(errors_of([](ModelOptions& m) { m.ac_opf_warm_start = "x"; }),
            "neighbor_block"));
  // Valid values (any case for the AC-OPF strings, as their reader).
  const auto ok = errors_of(
      [](ModelOptions& m)
      {
        m.regulation_ponds = "cyclic";
        m.ac_opf_mode = "Validate";
        m.ac_opf_solver = "slp";
        m.ac_opf_blocks = "all";
        m.ac_opf_warm_start = "automatic";
      });
  CHECK_FALSE(has(ok, "regulation_ponds"));
  CHECK_FALSE(has(ok, "ac_opf_"));
}

TEST_CASE("gtopt_main - pre-solve validation errors exit 2")  // NOLINT
{
  const auto stem = optinerr_write_case("optinerr_presolve");
  const auto expect2 = [&stem](MainOptions opts, std::string_view needle)
  {
    opts.planning_files = {stem.string()};
    opts.output_directory =
        gtopt::test::unique_test_path("optinerr_presolve_out").string();
    const auto result = gtopt_main(opts);
    REQUIRE_FALSE(result.has_value());
    INFO(result.error());
    CHECK(classify_error_exit_code(result.error()) == 2);
    CHECK(result.error().contains(needle));
  };
  {
    MainOptions o;
    o.set_options = {"model_options.naming_dialect=bogus"};
    expect2(o, "unknown naming dialect 'bogus'");
  }
  {
    MainOptions o;
    o.log_flush_interval = -1.0;
    expect2(o, "--log-flush-interval");
  }
  {
    MainOptions o;
    o.merge_rule = "bogus";
    expect2(o, "--merge-rule");
  }
  {
    MainOptions o;
    o.set_options = {"integrity_options.security_checks=bogus"};
    expect2(o, "security_checks");
  }
  {
    MainOptions o;
    o.set_options = {"integrity_options.encrypt_outputs=true"};
    expect2(o, "encrypt_outputs");
  }
}

TEST_CASE(
    "classify_error_exit_code - resource limit is an input error")  // NOLINT
{
  CHECK(classify_error_exit_code(
            "Error during LP creation or solving: Invalid case for the "
            "configured limits: rows = 9 exceeds the limit 1")
        == 2);
}

// `state_variable_lookup_mode` was documented and parsed but no code read it:
// the lookup of the previous phase's final volume is unconditional.  The
// option is gone, so a case that sets it is told so instead of being ignored.
TEST_CASE("sddp_options.state_variable_lookup_mode no longer exists")  // NOLINT
{
  optinerr_expect_exit2(
      optinerr_write_case(
          "optinerr_svlm",
          R"(, "sddp_options": {"state_variable_lookup_mode": "warm_start"})"),
      {},
      {
          "state_variable_lookup_mode",
      });
}

// The CLI flags kept the enum's own exception, which ended as "Unexpected
// critical error" (exit code 3); docs/usage.md promises 2 for a bad option.
TEST_CASE(
    "gtopt_main: an unknown enum name in a flag is exit code 2")  // NOLINT
{
  const auto stem = optinerr_write_case("optinerr_flag").string();
  const auto out = gtopt::test::unique_test_path("optinerr_flag_out").string();

  const auto check = [](const MainOptions& opts,
                        std::string_view value,
                        std::string_view valid_name)
  {
    const auto result = gtopt_main(opts);
    REQUIRE_FALSE(result.has_value());
    INFO(result.error());
    CHECK(result.error().starts_with("Invalid command-line flag: "));
    CHECK(result.error().contains(value));
    CHECK(result.error().contains(valid_name));
    CHECK(classify_error_exit_code(result.error()) == 2);
  };

  check(
      MainOptions {
          .planning_files = {stem},
          .output_directory = out,
          .memory_saving = "dup",
      },
      "'dup'",
      "compress");
  check(
      MainOptions {
          .planning_files = {stem},
          .output_directory = out,
          .sddp_aperture_chunk_mode = "COM1",
      },
      "'COM1'",
      "per_scene");
  check(
      MainOptions {
          .planning_files = {stem},
          .output_directory = out,
          .build_mode = "foo",
      },
      "'foo'",
      "full-parallel");
  check(
      MainOptions {
          .planning_files = {stem},
          .output_directory = out,
          .lp_scales = "bogus",
      },
      "'bogus'",
      "summary");
}

TEST_CASE(  // NOLINT
    "gtopt_main: an unknown enum name in .gtopt.conf is exit code 2")
{
  MainOptions conf;
  conf.build_mode = "foo";
  MainOptions opts;
  opts.planning_files = {optinerr_write_case("optinerr_conf").string()};
  opts.output_directory =
      gtopt::test::unique_test_path("optinerr_conf_out").string();
  split_config_defaults(opts, conf);

  const auto result = gtopt_main(opts);
  REQUIRE_FALSE(result.has_value());
  INFO(result.error());
  CHECK(result.error().starts_with("Invalid config file value: "));
  CHECK(classify_error_exit_code(result.error()) == 2);
}

TEST_CASE(  // NOLINT
    "classify_error_exit_code - a bad option value is an input error")
{
  CHECK(classify_error_exit_code(
            "invalid value 'zz' for option 'build-mode' (expected: serial)")
        == exit_code::input_error);
  CHECK(classify_error_exit_code("value '9999' out of range for option '--x'")
        == exit_code::input_error);
  // An unrelated message with the word "value" stays internal.
  CHECK(classify_error_exit_code("bad value in the factorization")
        == exit_code::internal_error);
}
