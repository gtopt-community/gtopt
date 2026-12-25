// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_corrective_contingency_list.cpp
 * @brief     Corrective N-1 (`contingency_mode = "corrective"`): how the
 *            contingency list is built — `contingency_auto`, the
 *            per-contingency `rating` / `monitored`, islanding and the
 *            errors of a bad list
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fixture: the two-bus benchmark of Ribeiro et al. (2025) of
 * test_corrective_reserve.cpp (welfare $15,475 with the four N-1
 * contingencies out_g1, out_g2, out_g3, out_l12).  A list built by
 * `contingency_auto = all` is the same four outages, so it must give the
 * same optimum; `rating` / `monitored` overrides equal to the defaults
 * must too.
 */

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "log_capture.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace ctg_corr_list_test
{

/// The explicit N-1 list of the benchmark.
constexpr std::string_view ctg_list_explicit = R"([
      {"uid": 1, "name": "out_g1", "generators": ["g1"]},
      {"uid": 2, "name": "out_g2", "generators": ["g2"]},
      {"uid": 3, "name": "out_g3", "generators": ["g3"]},
      {"uid": 4, "name": "out_l12", "lines": ["l12"]}
    ])";

constexpr double ctg_list_welfare_obj = -15475.0;

[[nodiscard]] std::string ctg_list_json(std::string_view extra_opts,
                                        std::string_view ctg_array)
{
  return std::string {R"({
  "options": {
    "model_options": {
      "use_single_bus": false,
      "use_kirchhoff": true,
      "scale_objective": 1.0,
      "demand_fail_cost": 100000.0,
      "contingency_mode": "corrective",
      "contingency_rating": "normal")"}
  + std::string {extra_opts} + R"(
    }
  },
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ribeiro_two_bus_list",
    "bus_array": [
      {"uid": 1, "name": "b1", "reference_theta": 0},
      {"uid": 2, "name": "b2"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "pmax": 100, "capacity": 100, "gcost": 20},
      {"uid": 2, "name": "g2", "bus": 2, "pmax": 60, "capacity": 60, "gcost": 50},
      {"uid": 3, "name": "g3", "bus": 2, "pmax": 70, "capacity": 70, "gcost": 100}
    ],
    "demand_array": [
      {"uid": 1, "name": "d1", "bus": 1, "lmax": 90, "lmin": 0, "sink_price": 200},
      {"uid": 2, "name": "d2", "bus": 2, "lmax": 40, "lmin": 0, "sink_price": 150}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 1.0,
       "tmax_ab": 70, "tmax_ba": 70}
    ],
    "reserve_provision_array": [
      {"uid": 1, "name": "rp_g1", "generator": "g1", "urmax": 50, "drmax": 50,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 2, "drcost": 2},
      {"uid": 2, "name": "rp_g2", "generator": "g2", "urmax": 30, "drmax": 30,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 5, "drcost": 5},
      {"uid": 3, "name": "rp_g3", "generator": "g3", "urmax": 35, "drmax": 35,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 10, "drcost": 10},
      {"uid": 4, "name": "rp_d1", "demand": "d1", "urmax": 10, "drmax": 10,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 150, "drcost": 300},
      {"uid": 5, "name": "rp_d2", "demand": "d2", "urmax": 10, "drmax": 10,
       "ur_provision_factor": 1.0, "dr_provision_factor": 1.0, "urcost": 100, "drcost": 250}
    ],
    "contingency_array": )"
      + std::string {ctg_array} + R"(
  }
})";
}

struct CtgListRun
{
  bool ok {false};
  std::string error {};
  double obj {0.0};
  int contingencies {-1};
};

[[nodiscard]] std::optional<CsvStrings> ctg_list_read_table(
    const std::filesystem::path& dir, std::string_view prefix)
{
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (name.starts_with(prefix) && name.ends_with(".csv")) {
      auto t = read_csv_strings_file(e.path());
      if (t) {
        return std::move(*t);
      }
      return std::nullopt;
    }
  }
  return std::nullopt;
}

[[nodiscard]] CtgListRun ctg_list_solve(std::string_view tag,
                                        std::string_view extra_opts,
                                        std::string_view ctg_array)
{
  const auto dir = gtopt::test::unique_test_dir(tag);
  auto planning = parse_planning_json(ctg_list_json(extra_opts, ctg_array));
  planning.options.output_directory = dir.string();
  PlanningLP plp(std::move(planning));
  const auto st = plp.resolve();
  CtgListRun out;
  if (!st.has_value()) {
    out.error = st.error().message;
    std::filesystem::remove_all(dir);
    return out;
  }
  out.ok = true;
  out.obj = plp.systems().front().front().linear_interface().get_obj_value();
  if (const auto summary = ctg_list_read_table(dir, "contingency_summary_s")) {
    out.contingencies =
        static_cast<int>(std::stod(summary->at(0, "contingencies")));
  }
  std::filesystem::remove_all(dir);
  return out;
}

}  // namespace ctg_corr_list_test

TEST_CASE(  // NOLINT
    "Corrective contingency list: contingency_auto builds the N-1 set")
{
  using namespace ctg_corr_list_test;
  constexpr std::string_view shed = R"(, "contingency_islanding": "shed")";

  SUBCASE("explicit list (reference)")
  {
    const auto r = ctg_list_solve("ctg_list_explicit", shed, ctg_list_explicit);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.contingencies == 4);
    CHECK(r.obj == doctest::Approx(ctg_list_welfare_obj));
  }

  SUBCASE("auto = all reproduces the explicit list")
  {
    const auto r = ctg_list_solve(
        "ctg_list_auto_all",
        R"(, "contingency_islanding": "shed", "contingency_auto": "all")",
        "[]");
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.contingencies == 4);
    CHECK(r.obj == doctest::Approx(ctg_list_welfare_obj));
  }

  SUBCASE("auto = lines adds the line outages only")
  {
    const auto r = ctg_list_solve(
        "ctg_list_auto_lines",
        R"(, "contingency_islanding": "shed", "contingency_auto": "lines")",
        "[]");
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.contingencies == 1);
  }

  SUBCASE("auto = generators adds the generator outages only")
  {
    const auto r = ctg_list_solve(
        "ctg_list_auto_gens",
        R"(, "contingency_islanding": "shed", "contingency_auto": "generators")",
        "[]");
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.contingencies == 3);
  }

  SUBCASE("auto skips outages the explicit list already holds")
  {
    const auto r = ctg_list_solve(
        "ctg_list_auto_mixed",
        R"(, "contingency_islanding": "shed", "contingency_auto": "all")",
        R"([
      {"uid": 1, "name": "out_g1", "generators": ["g1"]},
      {"uid": 4, "name": "out_l12", "lines": ["l12"]}
    ])");
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.contingencies == 4);  // out_g1, out_l12 + auto g2, g3
    CHECK(r.obj == doctest::Approx(ctg_list_welfare_obj));
  }
}

TEST_CASE(  // NOLINT
    "Corrective contingency list: per-contingency rating and monitored lines")
{
  using namespace ctg_corr_list_test;
  constexpr std::string_view shed = R"(, "contingency_islanding": "shed")";

  SUBCASE("rating = the model rating changes nothing")
  {
    const auto r = ctg_list_solve("ctg_list_rating", shed, R"([
      {"uid": 1, "name": "out_g1", "generators": ["g1"], "rating": "normal"},
      {"uid": 2, "name": "out_g2", "generators": ["g2"], "rating": "normal"},
      {"uid": 3, "name": "out_g3", "generators": ["g3"], "rating": "normal"},
      {"uid": 4, "name": "out_l12", "lines": ["l12"], "rating": "normal"}
    ])");
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.contingencies == 4);
    CHECK(r.obj == doctest::Approx(ctg_list_welfare_obj));
  }

  SUBCASE("monitored = every line (listed twice) changes nothing")
  {
    const auto r = ctg_list_solve("ctg_list_monitored", shed, R"([
      {"uid": 1, "name": "out_g1", "generators": ["g1"], "monitored": ["l12", "l12"]},
      {"uid": 2, "name": "out_g2", "generators": ["g2"], "monitored": ["l12"]},
      {"uid": 3, "name": "out_g3", "generators": ["g3"], "monitored": [1]},
      {"uid": 4, "name": "out_l12", "lines": ["l12"], "monitored": ["l12"]}
    ])");
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(r.contingencies == 4);
    CHECK(r.obj == doctest::Approx(ctg_list_welfare_obj));
  }
}

TEST_CASE("Corrective contingency list: islanding and bad entries")  // NOLINT
{
  using namespace ctg_corr_list_test;

  SUBCASE("islanding = skip leaves the splitting outage out, with a warning")
  {
    const gtopt::test::LogCapture logs;
    const auto r = ctg_list_solve("ctg_list_isl_skip",
                                  R"(, "contingency_islanding": "skip")",
                                  ctg_list_explicit);
    REQUIRE_MESSAGE(r.ok, r.error);
    CHECK(logs.contains("Contingency 'out_l12' splits an island in stage 1"));
    CHECK(logs.contains("contingency_islanding = skip"));
  }

  SUBCASE("islanding = error rejects the splitting outage")
  {
    const auto r = ctg_list_solve("ctg_list_isl_error",
                                  R"(, "contingency_islanding": "error")",
                                  ctg_list_explicit);
    REQUIRE_FALSE(r.ok);
    CHECK(r.error.contains("Contingency 'out_l12' splits an island"));
  }

  constexpr std::string_view shed = R"(, "contingency_islanding": "shed")";
  SUBCASE("unknown rating")
  {
    const auto r = ctg_list_solve("ctg_list_bad_rating", shed, R"([
      {"uid": 1, "name": "c_rating", "generators": ["g1"], "rating": "emergency"}
    ])");
    REQUIRE_FALSE(r.ok);
    CHECK(r.error.contains("Contingency 'c_rating': rating must be"));
  }

  SUBCASE("unknown line")
  {
    const auto r = ctg_list_solve("ctg_list_bad_line", shed, R"([
      {"uid": 1, "name": "c_line", "lines": ["nope"]}
    ])");
    REQUIRE_FALSE(r.ok);
    CHECK(r.error.contains("Contingency 'c_line': unknown line"));
  }

  SUBCASE("neither lines nor generators")
  {
    const auto r = ctg_list_solve("ctg_list_empty", shed, R"([
      {"uid": 1, "name": "c_empty"}
    ])");
    REQUIRE_FALSE(r.ok);
    CHECK(
        r.error.contains("Contingency 'c_empty': both 'lines' and "
                         "'generators' are empty"));
  }

  SUBCASE("unknown monitored line")
  {
    const auto r = ctg_list_solve("ctg_list_bad_monitored", shed, R"([
      {"uid": 1, "name": "c_mon", "generators": ["g1"], "monitored": ["nope"]}
    ])");
    REQUIRE_FALSE(r.ok);
    CHECK(r.error.contains("Contingency 'c_mon': unknown monitored line"));
  }
}
