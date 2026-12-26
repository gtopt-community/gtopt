// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_run_determinism.cpp
 * @brief     Two runs of one SDDP case are identical bit for bit (#980)
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * with `basis_cross_mode = full_cross` two runs of the CEN
 * 2y case gave different per-cell objectives and outputs on an older
 * tree.  Scenes run in parallel, so any dependence on which thread
 * finishes first shows up as a run-to-run difference.  These tests run
 * the same multi-scene case twice in one process and require the bounds
 * of every iteration, every stored cut (in order) and the forward
 * objective of every (scene, phase) cell to be identical, bit for bit.
 */

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_backward_trace.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_registry.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Everything two runs must agree on, as raw bit patterns (so `-0.0` vs
/// `0.0` or a NaN payload would count as a difference too).
struct RunFingerprint
{
  std::vector<std::uint64_t> bounds {};  ///< per iteration: ub, lb, per scene
  std::vector<std::uint64_t> cuts {};  ///< stored cuts, in store order
  std::vector<std::uint64_t> cells {};  ///< forward objective per cell
  std::size_t iterations {0};
  std::size_t num_cuts {0};
};

[[nodiscard]] std::uint64_t bits(double v) noexcept
{
  return std::bit_cast<std::uint64_t>(v);
}

[[nodiscard]] RunFingerprint fingerprint(
    const SDDPMethod& sddp, const std::vector<SDDPIterationResult>& results)
{
  RunFingerprint fp;
  fp.iterations = results.size();
  for (const auto& ir : results) {
    fp.bounds.push_back(bits(ir.upper_bound));
    fp.bounds.push_back(bits(ir.lower_bound));
    for (const double v : ir.scene_upper_bounds) {
      fp.bounds.push_back(bits(v));
    }
    for (const double v : ir.scene_lower_bounds) {
      fp.bounds.push_back(bits(v));
    }
  }
  const auto cuts = sddp.stored_cuts();
  fp.num_cuts = cuts.size();
  for (const auto& cut : cuts) {
    fp.cuts.push_back(static_cast<std::uint64_t>(cut.type));
    fp.cuts.push_back(static_cast<std::uint64_t>(cut.phase_uid.value()));
    fp.cuts.push_back(static_cast<std::uint64_t>(cut.scene_uid.value()));
    fp.cuts.push_back(bits(cut.rhs));
    fp.cuts.push_back(bits(cut.scale));
    fp.cuts.push_back(cut.coefficients.size());
    for (const auto& [col, coeff] : cut.coefficients) {
      fp.cuts.push_back(
          static_cast<std::uint64_t>(static_cast<std::size_t>(col)));
      fp.cuts.push_back(bits(coeff));
    }
  }
  for (const auto& scene_states : sddp.all_scene_phase_states()) {
    for (const auto& st : scene_states) {
      fp.cells.push_back(bits(st.forward_full_obj_physical));
    }
  }
  return fp;
}

/// The solvers the determinism tests run on: CPLEX and HiGHS, each only
/// when its plugin is loaded.
[[nodiscard]] std::vector<std::string> determinism_solvers()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  std::vector<std::string> out;
  for (const auto* name : {"cplex", "highs"}) {
    if (reg.has_solver(name)) {
      out.emplace_back(name);
    }
  }
  return out;
}

/// Multi-scene case with backward apertures and `full_cross`.
[[nodiscard]] RunFingerprint run_aperture_full_cross(const std::string& solver)
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1e-9;
  opts.stationary_tol = 0.0;
  opts.cut_sharing = CutSharingMode::multicut;
  opts.apertures = std::vector<Uid> {
      Uid {1},
      Uid {2},
  };
  opts.aperture_solve_mode = ApertureSolveMode::warm;
  opts.basis_cross_mode = BasisCrossMode::full_cross;
  opts.enable_api = false;

  SDDPMethod sddp(planning_lp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return fingerprint(sddp, *results);
}

/// Multi-scene case whose first forward pass is infeasible at a later
/// phase, so iteration 1 goes through the elastic fallback and the
/// backtrack, with `full_cross`.
[[nodiscard]] RunFingerprint run_forward_infeasible_full_cross(
    const std::string& solver)
{
  auto planning = make_2scene_backtracking_recovery_two_reservoir_planning();
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 8;
  opts.convergence_tol = 1e-3;
  opts.elastic_filter_mode = ElasticFilterMode::single_cut;
  opts.multi_cut_threshold = -1;
  opts.forward_max_attempts = 200;
  opts.forward_fail_stop = false;
  opts.cut_coeff_eps = 1e-6;
  opts.elastic_penalty = 1e2;
  opts.cut_sharing = CutSharingMode::multicut;
  opts.basis_cross_mode = BasisCrossMode::full_cross;
  opts.enable_api = false;

  SDDPMethod sddp(planning_lp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return fingerprint(sddp, *results);
}

void check_same(const RunFingerprint& a, const RunFingerprint& b)
{
  CHECK(a.iterations == b.iterations);
  CHECK(a.num_cuts == b.num_cuts);
  CHECK(a.bounds == b.bounds);
  CHECK(a.cuts == b.cuts);
  CHECK(a.cells == b.cells);
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP full_cross with apertures: two runs are identical bit for bit")
{
  const auto solvers = determinism_solvers();
  if (solvers.empty()) {
    MESSAGE("neither cplex nor highs is loaded: skipped");
    return;
  }
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    const auto first = run_aperture_full_cross(solver);
    REQUIRE(first.iterations > 1);
    REQUIRE(first.num_cuts > 0);
    // Three repeats: one identical pair can be luck.
    for (int rep = 0; rep < 3; ++rep) {
      CAPTURE(rep);
      check_same(first, run_aperture_full_cross(solver));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP full_cross with a forward infeasibility: two runs are identical")
{
  const auto solvers = determinism_solvers();
  if (solvers.empty()) {
    MESSAGE("neither cplex nor highs is loaded: skipped");
    return;
  }
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    const auto first = run_forward_infeasible_full_cross(solver);
    REQUIRE(first.num_cuts > 0);
    for (int rep = 0; rep < 3; ++rep) {
      CAPTURE(rep);
      check_same(first, run_forward_infeasible_full_cross(solver));
    }
  }
}

TEST_CASE("SDDP backward trace is silent unless switched on")  // NOLINT
{
  // The test process does not set $GTOPT_SDDP_BACKWARD_TRACE.
  REQUIRE_FALSE(sddp_backward_trace_enabled());

  const auto solvers = determinism_solvers();
  if (solvers.empty()) {
    MESSAGE("neither cplex nor highs is loaded: skipped");
    return;
  }
  const gtopt::test::LogCapture capture(/*capacity=*/8192);
  std::ignore = run_aperture_full_cross(solvers.front());
  CHECK_FALSE(capture.contains("BWDTRACE"));
}

TEST_CASE("SDDP backward trace hashes are order sensitive")  // NOLINT
{
  const std::vector<double> a {
      1.0,
      2.0,
      3.0,
  };
  const std::vector<double> swapped {
      2.0,
      1.0,
      3.0,
  };
  CHECK(trace_hash_doubles(a) == trace_hash_doubles(a));
  CHECK(trace_hash_doubles(a) != trace_hash_doubles(swapped));
  // Same values, different length.
  CHECK(trace_hash_doubles(std::span {a}.first(2)) != trace_hash_doubles(a));
  // 0.0 and -0.0 compare equal but are different bit patterns.
  const std::vector<double> pos {0.0};
  const std::vector<double> neg {-0.0};
  CHECK(trace_hash_doubles(pos) != trace_hash_doubles(neg));

  CHECK(trace_hash_basis(Basis {}) == 0);
  const Basis b1 {
      .col_status = {BasisStatus::basic, BasisStatus::at_lower},
      .row_status = {BasisStatus::at_lower},
  };
  const Basis b2 {
      .col_status = {BasisStatus::at_lower, BasisStatus::basic},
      .row_status = {BasisStatus::at_lower},
  };
  // Moving one status from the columns to the rows changes the hash.
  const Basis b3 {
      .col_status = {BasisStatus::basic},
      .row_status = {BasisStatus::at_lower, BasisStatus::at_lower},
  };
  CHECK(trace_hash_basis(b1) != 0);
  CHECK(trace_hash_basis(b1) == trace_hash_basis(b1));
  CHECK(trace_hash_basis(b1) != trace_hash_basis(b2));
  CHECK(trace_hash_basis(b1) != trace_hash_basis(b3));
}
