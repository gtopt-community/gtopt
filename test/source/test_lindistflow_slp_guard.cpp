// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_slp_guard.cpp
 * @brief     The LinDistFlow sequential LP never feeds a NaN to the solver
 *            and a failed re-solve fails the run
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/error.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/lindistflow_ac.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{
namespace ldf_slp_guard_test
{

/// A DC bus `hv` feeding the LinDistFlow buses `mv` and `n1`.  The load
/// has the power factor of the boundary band (0.95): the first LP is
/// feasible, but the AC reactive losses x·ℓ that the SLP books push the
/// boundary flow out of the band whatever load is curtailed, so the
/// re-solve is infeasible.
constexpr std::string_view band_case = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "ldf_voltage_max": 50, "ldf_boundary_q": "pf_band",
      "ldf_boundary_pf": 0.95, "ldf_ac_check": "slp",
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ldf_slp_guard",
    "bus_array": [
      {"uid": 1, "name": "hv", "voltage": 110, "reference_theta": 0,
        "reference_voltage": 1.0},
      {"uid": 2, "name": "mv", "voltage": 12},
      {"uid": 3, "name": "n1", "voltage": 12}
    ],
    "generator_array": [
      {"uid": 1, "name": "g", "bus": "hv", "gcost": 50, "pmax": 100}
    ],
    "demand_array": [
      {"uid": 1, "name": "d", "bus": "n1", "lmax": 6, "power_factor": 0.95}
    ],
    "line_array": [
      {"uid": 1, "name": "hd", "bus_a": "hv", "bus_b": "mv", "voltage": 12,
        "resistance": 0.02, "reactance": 0.5, "tmax_ab": 20, "tmax_ba": 20},
      {"uid": 2, "name": "l", "bus_a": "mv", "bus_b": "n1", "voltage": 12,
        "resistance": 0.4, "reactance": 0.4, "tmax_ab": 20, "tmax_ba": 20}
    ]
  }
})";

}  // namespace ldf_slp_guard_test
}  // namespace

TEST_CASE("LinDistFlow SLP guard: a non-finite term is an error")  // NOLINT
{
  using Limits = std::numeric_limits<double>;
  CHECK_FALSE(detail::non_finite_slp_term("row shift", 7, 0.0).has_value());
  CHECK_FALSE(detail::non_finite_slp_term("row shift", 7, -1e30).has_value());
  for (const double bad :
       {Limits::quiet_NaN(), Limits::infinity(), -Limits::infinity()})
  {
    const auto err = detail::non_finite_slp_term("row shift", 7, bad);
    REQUIRE(err.has_value());
    const auto e = err.value_or(Error {});
    CHECK(e.code == ErrorCode::SolverError);
    CHECK(e.message.contains("non-finite row shift 7"));
  }
}

TEST_CASE(  // NOLINT
    "LinDistFlow SLP guard: an infeasible re-solve gives a nonzero exit code")
{
  const auto dir = gtopt::test::unique_test_dir("ldf_slp_guard");
  const auto file = dir / "case.json";
  {
    std::ofstream out(file);
    out << ldf_slp_guard_test::band_case;
  }
  const auto run = [&](const std::string& mode)
  {
    return gtopt_main(MainOptions {
        .planning_files = {file.string()},
        .output_directory = (dir / mode).string(),
        .set_options = {"model_options.ldf_ac_check=" + mode},
    });
  };
  // the first LP is feasible: only the SLP re-solve fails
  const auto report = run("report");
  REQUIRE(report.has_value());
  CHECK(report.value_or(-1) == 0);
  // an error or a nonzero code, never 0
  CHECK(run("slp").value_or(1) != 0);

  gtopt::test::remove_test_path(dir);
}
