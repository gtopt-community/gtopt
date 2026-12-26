// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_aperture_valued_count.cpp
 * @brief     The per-cell aperture line does not count a failed aperture
 *            valued by a substitute cut as feasible
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `solve_apertures_for_phase` printed `n_feasible = aperture_cuts.size()`
 * in its per-(iteration, scene, phase) INFO line and in the drop WARNING
 * ("N feasible remain").  A failed aperture kept at full probability by
 * a substitute cut (real-cost elastic cut, `aperture_failure_value`
 * elastic / stale) also sits in `aperture_cuts`, so a cell whose only
 * failure was valued read "5/5 feasible, 0 infeasible".  The line now
 * reports those apart: "F/N feasible, V valued, I infeasible, ...".
 * No decision reads the count (the expected cut uses the weights), so
 * this is a reporting fix.
 */

#include <cstddef>
#include <optional>
#include <regex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace sddp_valued_count_test
{
namespace
{

/// Aperture 5: an inflow (1000 per phase) no reservoir can absorb, so it
/// is infeasible for every incoming state (same construction as the
/// flood aperture of test_sddp_aperture_wettest.cpp), appended at the
/// driest end of every phase list.
void add_flood_aperture(Planning& planning)
{
  constexpr int num_phases = 10;
  planning.simulation.scenario_array.push_back(Scenario {
      .uid = Uid {5},
      .probability_factor = 0.2,
  });
  using Vec3D = std::vector<std::vector<std::vector<double>>>;
  for (auto& flow : planning.system.flow_array) {
    if (!flow.discharge.has_value()) {
      continue;
    }
    auto* vec3d = std::get_if<Vec3D>(&*flow.discharge);
    if (vec3d == nullptr) {
      continue;
    }
    vec3d->emplace_back(num_phases, std::vector<double> {1000.0});
  }
  planning.simulation.aperture_array.push_back(Aperture {
      .uid = Uid {5},
      .source_scenario = Uid {5},
      .probability_factor = 0.2,
  });
  for (auto& phase : planning.simulation.phase_array) {
    phase.apertures = {Uid {4}, Uid {1}, Uid {2}, Uid {3}, Uid {5}};
  }
}

struct CellLine
{
  int feasible {};
  int total {};
  int valued {};
  int infeasible {};
  int skipped {};
  int merged {};
};

[[nodiscard]] std::vector<CellLine> cell_lines(
    const gtopt::test::LogCapture& logs)
{
  static const std::regex re {
      R"((\d+)/(\d+) feasible, (\d+) valued, (\d+) infeasible, (\d+) )"
      R"(skipped, (\d+) merged)"};
  std::vector<CellLine> out;
  for (const auto& m : logs.messages()) {
    std::smatch sm;
    if (!std::regex_search(m, sm, re)) {
      continue;
    }
    out.push_back(CellLine {
        .feasible = std::stoi(sm[1].str()),
        .total = std::stoi(sm[2].str()),
        .valued = std::stoi(sm[3].str()),
        .infeasible = std::stoi(sm[4].str()),
        .skipped = std::stoi(sm[5].str()),
        .merged = std::stoi(sm[6].str()),
    });
  }
  return out;
}

}  // namespace
}  // namespace sddp_valued_count_test

TEST_CASE(  // NOLINT
    "SDDP aperture cell line - a failed aperture valued by its elastic cut "
    "is reported as valued, not feasible")
{
  namespace t = sddp_valued_count_test;
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  auto planning =
      make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/false);
  planning.options.lp_matrix_options.solver_name = solver;
  t::add_flood_aperture(planning);
  PlanningLP plp(std::move(planning));

  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 2;
  o.convergence_tol = 1e-4;
  o.enable_api = false;
  o.apertures = std::nullopt;
  o.aperture_infeasibility = ApertureInfeasibilityMode::drop;
  o.aperture_failure_value = ApertureFailureValue::elastic;

  const gtopt::test::LogCapture logs {std::size_t {1} << 18U};
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  const auto lines = t::cell_lines(logs);
  REQUIRE_FALSE(lines.empty());
  int valued_in_lines = 0;
  for (const auto& l : lines) {
    CAPTURE(l.feasible);
    CAPTURE(l.valued);
    CAPTURE(l.total);
    valued_in_lines += l.valued;
    // Every listed aperture is accounted for at most once.
    CHECK(l.feasible + l.valued + l.infeasible + l.skipped + l.merged
          <= l.total);
    // The flood aperture never solves: it is never counted feasible.
    CHECK(l.feasible + l.skipped + l.merged <= l.total - 1);
  }

  const auto summary = sddp.aperture_drop_tracker().summary();
  MESSAGE("valued_elastic=",
          summary.valued_elastic,
          " valued_stale=",
          summary.valued_stale,
          " valued in cell lines=",
          valued_in_lines);
  if (summary.valued_elastic + summary.valued_stale > 0) {
    CHECK(valued_in_lines > 0);
  }
}
