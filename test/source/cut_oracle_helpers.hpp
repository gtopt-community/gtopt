// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      cut_oracle_helpers.hpp
 * @brief     Shared driver of the SDDP cut-validity oracle tests
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `cut_oracle_run` solves a Planning with SDDP, captures the model from
 * the live LPs, audits every installed cut against the exact
 * deterministic equivalent (`SddpCutOracle`) and compares every
 * reported lower bound with the true optimum.
 */

#pragma once

#include <cmath>
#include <filesystem>
#include <format>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/iteration.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_oracle.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

namespace gtopt::test
{

struct CutOracleOutcome
{
  bool solved {false};
  CutOracleReport report {};
  double true_optimum {0.0};  ///< USD
  double max_lb_excess {0.0};  ///< max over iterations of LB - optimum [USD]
  double final_lb {0.0};  ///< USD
  double final_ub {0.0};  ///< USD
  std::vector<SDDPIterationResult> iterations {};
};

/// LB tolerance: one master solve per scene, solver-feasibility noise
/// proportional to the objective magnitude.
[[nodiscard]] inline double cut_oracle_lb_tol(double optimum) noexcept
{
  return 1.0e-6 * (1.0 + std::abs(optimum));
}

/// Solve with SDDP and audit.  No assertion here: the callers decide
/// which violations are expected (reproducers) and which are fatal.
[[nodiscard]] inline CutOracleOutcome cut_oracle_run(
    PlanningLP& plp, const SDDPOptions& opts, CutOracleOptions oracle_opts = {})
{
  CutOracleOutcome out;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  if (!results.has_value() || results->empty()) {
    return out;
  }
  out.solved = true;
  out.iterations = std::move(*results);

  SddpCutOracle oracle(plp, opts, std::move(oracle_opts));
  oracle.capture();
  out.report = oracle.audit();
  out.true_optimum = oracle.true_optimum();
  for (const auto& ir : out.iterations) {
    out.max_lb_excess =
        std::max(out.max_lb_excess, ir.lower_bound - out.true_optimum);
  }
  out.final_lb = out.iterations.back().lower_bound;
  out.final_ub = out.iterations.back().upper_bound;
  return out;
}

/// One boundary cut of the single-reservoir fixtures: the row
/// `iteration, scene, rhs, rsv1` of a boundary-cut CSV file.
struct CutOracleBoundaryCut
{
  int iteration {1};
  int scene {1};
  double rhs {0.0};
  double rsv1 {0.0};
};

/// Write a boundary-cut CSV file (through the Arrow CSV writer).
inline void cut_oracle_write_boundary_cuts(
    const std::filesystem::path& path,
    const std::vector<CutOracleBoundaryCut>& cuts)
{
  CsvTable table({
      {.name = "iteration", .kind = CsvKind::number},
      {.name = "scene", .kind = CsvKind::number},
      {.name = "rhs", .kind = CsvKind::real},
      {.name = "rsv1", .kind = CsvKind::real},
  });
  for (const auto& cut : cuts) {
    table.add_row({
        std::format("{}", cut.iteration),
        std::format("{}", cut.scene),
        std::format("{}", cut.rhs),
        std::format("{}", cut.rsv1),
    });
  }
  const auto written = table.write(path);
  REQUIRE(written.has_value());
}

/// One SDDP iteration seen by the oracle: the cuts the backward pass
/// built, checked against the LPs its forward pass solved.
struct CutOracleIteration
{
  int iteration_uid {0};
  double lower_bound {0.0};  ///< USD
  double upper_bound {0.0};  ///< USD
  double true_optimum {0.0};  ///< of the LPs of this iteration [USD]
  CutOracleReport report {};
};

/// Solve with SDDP, capturing every cell right after its forward solve
/// and auditing each iteration's cuts at the end of the iteration.
[[nodiscard]] inline std::vector<CutOracleIteration>
cut_oracle_run_per_iteration(PlanningLP& plp,
                             const SDDPOptions& opts,
                             CutOracleOptions oracle_opts = {})
{
  std::vector<CutOracleIteration> out;
  SDDPMethod sddp(plp, opts);
  if (!sddp.ensure_initialized().has_value()) {
    return out;
  }
  SddpCutOracle oracle(plp, opts, std::move(oracle_opts));
  oracle.prepare();
  sddp.set_forward_solved_observer([&](SceneIndex scene, PhaseIndex phase)
                                   { oracle.capture_cell(scene, phase); });
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& r)
      {
        const int uid =
            static_cast<int>(gtopt::uid_of(r.iteration_index).value());
        out.push_back(CutOracleIteration {
            .iteration_uid = uid,
            .lower_bound = r.lower_bound,
            .upper_bound = r.upper_bound,
            .true_optimum = oracle.true_optimum(),
            .report = oracle.audit(uid),
        });
        return false;
      });
  auto results = sddp.solve();
  if (!results.has_value()) {
    out.clear();
  }
  return out;
}

/// The regression gate: no violation on reachable states, no violation
/// on the state box, every lower bound at or below the true optimum.
inline void cut_oracle_require_valid(const CutOracleOutcome& out)
{
  REQUIRE(out.solved);
  INFO("violations:\n" << out.report.describe_violations());
  INFO("true optimum [USD] = " << out.true_optimum
                               << ", final LB [USD] = " << out.final_lb
                               << ", final UB [USD] = " << out.final_ub);
  CHECK(out.report.violation_count(CutOracleDomain::reachable) == 0);
  CHECK(out.report.violation_count(CutOracleDomain::box) == 0);
  CHECK(out.max_lb_excess <= cut_oracle_lb_tol(out.true_optimum));
  CHECK_FALSE(out.report.records.empty());
}

}  // namespace gtopt::test
