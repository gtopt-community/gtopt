// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_investment_master.cpp
 * @brief     OptGen-style investment-master Benders loop
 *            (`solve_investment_master`) — the deliverable-4 acceptance
 *            oracle of the SDDiP campaign (design in
 *            docs/analysis/investigations/sddp/sddip_integer_expansion_2026-07.md
 *            §7; loop in `sddp_investment_master.cpp`).
 *
 * The acceptance test runs a SMALL pure-expansion fixture (single bus, NO
 * hydro so the capacity-space projection is EXACT — 0 dropped
 * coordinates, design §7.3 caveat 1) with one INTEGER expansion candidate
 * and 2 scenes / 2 stages, then asserts the master↔SDDP loop converges to
 * the MONOLITHIC MIP optimum on the same planning within tolerance.
 *
 * MIP-gated: the operational subproblems and the master both need an exact
 * MIP backend (`integer_expmod = true` makes the monolithic per-scene
 * problem a MIP, and the master is an integer program), so the test skips
 * when no exact MIP solver is loaded and treats a license failure as a
 * skip (`run_or_skip_license`), matching the unit-commitment conventions.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <ranges>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_investment_master.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/system_lp.hpp>

#include "fixture_helpers.hpp"
#include "sddp_engine_test_options.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;
using gtopt::test_fixtures::make_single_stage_phases;
using gtopt::test_fixtures::make_uniform_blocks;
using gtopt::test_fixtures::make_uniform_stages;

namespace
{

/// Pure-expansion, single-bus, no-hydro planning.
///
/// Economics (per stage, 1 block of 1 h, 2 stages, 2 equiprobable
/// scenes):
///   * demand `d1` = 100 MW, must be served or pay `demand_fail_cost`.
///   * base thermal `thermal` = 100 MW at $80/MWh — EXPENSIVE but able to
///     cover the whole load on its own.
///   * candidate `cheap` — base capacity 0, ONE integer module of 100 MW
///     at $5/MWh dispatch, `annual_capcost` set so building the single
///     module pays for itself across the horizon.
///
/// With `integer_expmod = true` the build is 0 or 1 (no fractional
/// module).  Building 1 module lets the cheap unit serve all 100 MW at
/// $5/MWh instead of $80/MWh — an operating saving that dwarfs the module
/// carrying charge, so the monolithic MIP (and the master) build exactly
/// one module.
[[nodiscard]] Planning make_pure_expansion_planning(std::string solver_name)
{
  constexpr int num_stages = 2;
  constexpr int blocks_per_stage = 1;

  auto block_array =
      make_uniform_blocks(static_cast<std::size_t>(num_stages)
                              * static_cast<std::size_t>(blocks_per_stage),
                          1.0);
  auto stage_array =
      make_uniform_stages(static_cast<std::size_t>(num_stages),
                          static_cast<std::size_t>(blocks_per_stage));
  auto phase_array =
      make_single_stage_phases(static_cast<std::size_t>(num_stages));

  Simulation simulation = {
      .block_array = std::move(block_array),
      .stage_array = std::move(stage_array),
      .scenario_array =
          {
              {
                  .uid = Uid {1},
                  .probability_factor = 0.5,
              },
              {
                  .uid = Uid {2},
                  .probability_factor = 0.5,
              },
          },
      .phase_array = std::move(phase_array),
      .scene_array =
          {
              {
                  .uid = Uid {1},
                  .name = "scene1",
                  .active = true,
                  .first_scenario = 0,
                  .count_scenario = 1,
              },
              {
                  .uid = Uid {2},
                  .name = "scene2",
                  .active = true,
                  .first_scenario = 1,
                  .count_scenario = 1,
              },
          },
  };

  const Array<Bus> bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
  };

  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "thermal",
          .bus = Uid {1},
          .gcost = 80.0,
          .capacity = 100.0,
      },
      {
          .uid = Uid {2},
          .name = "cheap",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 0.0,
          .expcap = 100.0,
          .expmod = 1.0,
          .annual_capcost = 8760.0,  // $1/MW-hour carrying charge
          .integer_expmod = true,
      },
  };

  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = 100.0,
      },
  };

  const System system = {
      .name = "invmaster_pure_expansion",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 10000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  options.lp_matrix_options.solver_name = std::move(solver_name);

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = system,
  };
}

/// Monolithic MIP total objective on @p planning: sum of every
/// (scene, phase) system's LP/MIP objective.  With `integer_expmod`
/// active each per-scene LP is a MIP, so this is the true two-stage
/// stochastic MIP optimum — the loop's convergence target.
[[nodiscard]] double monolithic_mip_objective(Planning planning)
{
  PlanningLP plp(std::move(planning));
  MonolithicMethod method;
  const auto r = method.solve(plp, {});
  REQUIRE(r.has_value());

  double total = 0.0;
  for (const auto& phase_systems : plp.systems()) {
    for (const auto& system : phase_systems) {
      total += system.linear_interface().get_obj_value();
    }
  }
  return total;
}

}  // namespace

TEST_CASE(  // NOLINT
    "solve_investment_master — converges to the monolithic MIP optimum on a "
    "pure-expansion fixture")
{
  const auto mip_solver = solver_test::first_mip_solver();
  if (mip_solver.empty()) {
    MESSAGE("no exact MIP solver loaded — skipping investment-master test");
    return;
  }

  const bool ran = solver_test::run_or_skip_license(
      [&]
      {
        const auto planning = make_pure_expansion_planning(mip_solver);

        // Candidate discovery finds exactly the cheap unit.
        const auto cands = find_expansion_candidates(planning);
        REQUIRE(cands.size() == 1);
        CHECK(cands.front().class_name == "Generator");
        CHECK(cands.front().uid == Uid {2});
        CHECK(cands.front().max_expmod == doctest::Approx(1.0));
        CHECK(cands.front().integer);

        // Ground truth: monolithic MIP on the SAME planning.
        const double mono = monolithic_mip_objective(planning);

        InvestmentMasterOptions opts;

        opts.sddp_options = gtopt::test::engine_sddp_options();
        opts.max_iterations = 12;
        opts.tol = 1.0e-3;
        opts.sddp_options.max_iterations = 8;
        opts.sddp_options.convergence_tol = 1.0e-9;
        opts.sddp_options.stationary_tol = 0.0;
        opts.sddp_options.cut_sharing = CutSharingMode::none;
        opts.sddp_options.apertures = std::vector<Uid> {};
        opts.sddp_options.enable_api = false;

        const auto res = solve_investment_master(planning, opts);
        REQUIRE(res.has_value());

        // The loop closes its gap (UB − LB ≤ tol; the difference can go
        // slightly negative when the master LB nudges past the operational
        // UB, so the assertion is one-sided).
        CHECK(res->converged);
        CHECK((res->upper_bound - res->lower_bound) <= opts.tol);

        // Both bounds match the monolithic MIP optimum.
        const double reltol = 1.0e-3 * std::max(1.0, std::abs(mono));
        CHECK(res->lower_bound == doctest::Approx(mono).epsilon(1.0e-4));
        CHECK(res->upper_bound == doctest::Approx(mono).epsilon(1.0e-4));
        CHECK(std::abs(res->upper_bound - mono) <= reltol);

        // The master builds exactly one module — the integer optimum.
        REQUIRE(res->best_builds.size() == 1);
        CHECK(res->best_builds.front() == doctest::Approx(1.0));
      });

  if (!ran) {
    MESSAGE("MIP solver license unavailable — investment-master test skipped");
  }
}

TEST_CASE(  // NOLINT
    "find_expansion_candidates — no candidates when no element expands")
{
  const auto mip_solver = solver_test::first_mip_solver();
  const std::string solver = mip_solver.empty() ? std::string {} : mip_solver;
  auto planning = make_pure_expansion_planning(solver);
  // Strip the candidate's expansion headroom.
  for (auto& g : planning.system.generator_array) {
    if (g.uid == Uid {2}) {
      g.expcap = {};
      g.expmod = {};
    }
  }
  CHECK(find_expansion_candidates(planning).empty());

  InvestmentMasterOptions opts;

  opts.sddp_options = gtopt::test::engine_sddp_options();
  const auto res = solve_investment_master(planning, opts);
  // No candidates → a clean error, not a crash.
  CHECK_FALSE(res.has_value());
}

// ─── low_memory = compress ─────────────────────────────────────
//
// `low_memory_mode = compress` is the production default of SDDP / cascade
// (gtopt-defaults.conf).  After `SDDPMethod::solve()` every cell's backend
// is released, its flat-LP snapshot dropped (post simulation pass) and its
// row-label metadata dropped.  The investment master used to read the
// capacity duals only from LIVE backends located by row LABEL, so under
// compress every scene came back unresolved, the loop fell back to the
// α-tail cut and stalled at LB 8000 / UB 16000 with no build (optimum
// 1200).  These tests pin the fix: identical results in off and compress.

namespace
{

/// The fixture with the expansion relaxed to a continuous module — the
/// LP the investment master's operational oracle solves.
[[nodiscard]] Planning make_continuous_expansion_planning(
    std::string solver_name)
{
  auto planning = make_pure_expansion_planning(std::move(solver_name));
  for (auto& g : planning.system.generator_array) {
    if (g.uid == Uid {2}) {
      g.integer_expmod = false;
    }
  }
  return planning;
}

[[nodiscard]] InvestmentMasterOptions make_master_opts(LowMemoryMode mode)
{
  InvestmentMasterOptions opts;
  opts.sddp_options = gtopt::test::engine_sddp_options();
  opts.max_iterations = 12;
  opts.tol = 1.0e-3;
  opts.sddp_options.max_iterations = 8;
  opts.sddp_options.convergence_tol = 1.0e-9;
  opts.sddp_options.stationary_tol = 0.0;
  opts.sddp_options.cut_sharing = CutSharingMode::none;
  opts.sddp_options.apertures = std::vector<Uid> {};
  opts.sddp_options.enable_api = false;
  opts.sddp_options.low_memory_mode = mode;
  return opts;
}

/// What one (scene, phase) cell looks like after an SDDP run.
struct CellProbe
{
  Index numrows {0};
  Index numcols {0};
  double obj {0.0};
  /// Σ of the duals of the expansion candidate's `capacity` rows.
  double cap_dual_sum {0.0};
  std::size_t cap_rows {0};
  std::size_t cached_row_dual {0};
  bool released {false};
};

struct SddpProbe
{
  double lower_bound {0.0};
  double upper_bound {0.0};
  std::vector<CellProbe> cells;
};

/// Run plain SDDP on the continuous fixture under @p mode and probe every
/// cell the way `solve_investment_master` reads it.
[[nodiscard]] SddpProbe run_probe_sddp(LowMemoryMode mode)
{
  PlanningLP plp(make_continuous_expansion_planning(""));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 8;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.cut_sharing = CutSharingMode::none;
  opts.apertures = std::vector<Uid> {};
  opts.enable_api = false;
  opts.low_memory_mode = mode;
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());

  SddpProbe probe {
      .lower_bound = results->back().lower_bound,
      .upper_bound = results->back().upper_bound,
      .cells = {},
  };
  const auto& sim = plp.simulation();
  for (const auto si : iota_range<SceneIndex>(0, sim.scene_count())) {
    for (const auto pi : iota_range<PhaseIndex>(0, sim.phase_count())) {
      auto& sys = plp.system(si, pi);
      auto& li = sys.linear_interface();
      CellProbe cell {
          .numrows = li.get_numrows(),
          .numcols = li.get_numcols(),
          .obj = li.get_obj_value(),
          .cap_dual_sum = 0.0,
          .cap_rows = 0,
          .cached_row_dual = li.cached_row_dual_size(),
          .released = li.is_backend_released(),
      };
      // Element wrappers (dropped under compress) are rebuilt from the
      // System data — the path the investment master now uses.
      sys.rebuild_collections_if_needed();
      const auto duals = li.get_row_dual();
      const auto ndual = cell.cached_row_dual > 0
          ? std::min(duals.size(), cell.cached_row_dual)
          : duals.size();
      for (const auto& g : sys.elements<GeneratorLP>()) {
        if (g.uid() != Uid {2}) {
          continue;
        }
        for (const auto& brows : g.all_capacity_rows() | std::views::values) {
          for (const auto& row : brows | std::views::values) {
            ++cell.cap_rows;
            if (to_size(row) < ndual) {
              cell.cap_dual_sum += duals[row];
            }
          }
        }
      }
      probe.cells.push_back(cell);
    }
  }
  return probe;
}

}  // namespace

TEST_CASE(  // NOLINT
    "investment master low_memory — plain SDDP expansion matches the "
    "monolithic optimum under off and compress")
{
  // Plain SDDP (no master) on the continuous expansion: capainst is an
  // SDDP state.  Must reach the monolithic LP optimum in both modes, so
  // regular SDDP / cascade expansion runs are NOT affected.
  const double mono =
      monolithic_mip_objective(make_continuous_expansion_planning(""));
  CHECK(mono == doctest::Approx(1200.0));

  for (const auto mode : {LowMemoryMode::off, LowMemoryMode::compress}) {
    CAPTURE(enum_name(mode));
    const auto probe = run_probe_sddp(mode);
    CHECK(probe.lower_bound == doctest::Approx(mono).epsilon(1.0e-6));
    CHECK(probe.upper_bound == doctest::Approx(mono).epsilon(1.0e-6));
  }
}

TEST_CASE(  // NOLINT
    "investment master low_memory — cells keep columns, cut rows and "
    "capacity duals across the compress/release cycle")
{
  const auto off = run_probe_sddp(LowMemoryMode::off);
  const auto cmp = run_probe_sddp(LowMemoryMode::compress);
  REQUIRE(off.cells.size() == cmp.cells.size());
  REQUIRE_FALSE(off.cells.empty());

  for (std::size_t i = 0; i < off.cells.size(); ++i) {
    CAPTURE(i);
    const auto& a = off.cells[i];
    const auto& b = cmp.cells[i];
    // off keeps the backend; compress releases every cell after the run
    // but serves the solution from the LI cache.
    CHECK_FALSE(a.released);
    CHECK(b.released);
    CHECK(b.cached_row_dual == static_cast<std::size_t>(b.numrows));

    // Same structure: investment (capainst / expmod / capacost) columns
    // and α survive the release (numcols), and so do the cut rows
    // (numrows = structural + replayed cuts).
    CHECK(b.numcols == a.numcols);
    CHECK(b.numrows == a.numrows);
    CHECK(b.obj == doctest::Approx(a.obj).epsilon(1.0e-6));

    // The capacity rows are found on the released cell (index-based, no
    // label metadata) and their duals equal the live-backend duals.
    CHECK(a.cap_rows > 0);
    CHECK(b.cap_rows == a.cap_rows);
    CHECK(b.cap_dual_sum
          == doctest::Approx(a.cap_dual_sum).epsilon(1.0e-6).scale(1.0));
  }
}

namespace
{

/// Master-shaped LP:  min θ  s.t.  K − 100·n = 0,  θ + 10·K ≥ 2000 (the
/// cut, added after the snapshot), n ∈ [0, 1], K ∈ [0, 100], θ ≥ −1e6.
/// Optimum n = 1, K = 100, θ = 1000.
[[nodiscard]] FlatLinearProblem make_master_shaped_flat(bool integer_n)
{
  LinearProblem lp;
  const auto n_col = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1.0,
      .cost = 0.0,
      .is_integer = integer_n,
  });
  const auto k_col = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .cost = 0.0,
  });
  (void)lp.add_col(SparseCol {
      .lowb = -1.0e6,
      .uppb = DblMax,
      .cost = 1.0,
  });
  const auto acc = lp.add_row(SparseRow {
      .lowb = 0.0,
      .uppb = 0.0,
  });
  lp.set_coeff(acc, k_col, 1.0);
  lp.set_coeff(acc, n_col, -100.0);
  return lp.flatten({});
}

}  // namespace

TEST_CASE(  // NOLINT
    "investment master low_memory — LinearInterface release/reconstruct "
    "keeps build columns, bounds, cut rows and cached duals")
{
  const ColIndex k_col {1};
  const ColIndex theta_col {2};
  auto flat = make_master_shaped_flat(/*integer_n=*/false);

  LinearInterface li;
  li.load_flat(flat);
  li.save_base_numrows();
  li.set_low_memory(LowMemoryMode::compress);
  li.save_snapshot(FlatLinearProblem {flat});

  // The cut, recorded for replay exactly like an SDDP cut.
  SparseRow cut;
  cut[theta_col] = 1.0;
  cut[k_col] = 10.0;
  cut.lowb = 2000.0;
  cut.uppb = SparseRow::DblMax;
  const auto cut_row = li.add_row(cut);
  li.record_cut_row(cut);

  REQUIRE(li.resolve().has_value());
  REQUIRE(li.is_optimal());
  const double obj = li.get_obj_value();
  CHECK(obj == doctest::Approx(1000.0));
  const auto numrows = li.get_numrows();
  const auto numcols = li.get_numcols();
  REQUIRE(li.get_row_dual().size() == static_cast<std::size_t>(numrows));
  const double cut_dual = li.get_row_dual()[cut_row];
  CHECK(std::abs(cut_dual) > 0.0);  // the cut binds
  const auto low_before =
      std::ranges::to<std::vector<double>>(li.get_col_low_raw());
  const auto upp_before =
      std::ranges::to<std::vector<double>>(li.get_col_upp_raw());

  li.release_backend();
  REQUIRE(li.is_backend_released());

  // Released: duals served from the cache, same size as the LP — the
  // read the investment master relies on after an SDDP run.
  CHECK(li.cached_row_dual_size() == static_cast<std::size_t>(numrows));
  CHECK(li.get_numrows() == numrows);
  CHECK(li.get_row_dual()[cut_row] == doctest::Approx(cut_dual));
  CHECK(li.get_obj_value() == doctest::Approx(obj));

  li.reconstruct_backend();
  REQUIRE_FALSE(li.is_backend_released());

  // Columns, bounds and the cut row are all back.
  CHECK(li.get_numcols() == numcols);
  CHECK(li.get_numrows() == numrows);
  const auto low_after = li.get_col_low_raw();
  const auto upp_after = li.get_col_upp_raw();
  REQUIRE(low_after.size() == low_before.size());
  REQUIRE(upp_after.size() == upp_before.size());
  for (std::size_t j = 0; j < low_before.size(); ++j) {
    CAPTURE(j);
    // Exact match first: doctest::Approx(inf) never equals inf (HiGHS
    // reports an unbounded column as +inf).
    CHECK((low_after[j] == low_before[j]
           || low_after[j] == doctest::Approx(low_before[j])));
    CHECK((upp_after[j] == upp_before[j]
           || upp_after[j] == doctest::Approx(upp_before[j])));
  }

  // Re-solving the reconstructed LP gives the same optimum and cut dual.
  REQUIRE(li.resolve().has_value());
  CHECK(li.get_obj_value() == doctest::Approx(obj));
  CHECK(li.get_row_dual()[cut_row] == doctest::Approx(cut_dual));
}

TEST_CASE(  // NOLINT
    "investment master low_memory — release/reconstruct keeps the integer "
    "build column")
{
  const ColIndex n_col {0};
  const ColIndex k_col {1};
  auto flat = make_master_shaped_flat(/*integer_n=*/true);

  LinearInterface li;
  li.load_flat(flat);
  li.save_base_numrows();
  li.set_low_memory(LowMemoryMode::compress);
  li.save_snapshot(FlatLinearProblem {flat});

  // Whatever the backend reports for the integer flag (an LP-only backend
  // relaxes it), the reconstruct must report the same.
  const bool n_int = li.is_integer(n_col);
  const bool k_int = li.is_integer(k_col);
  CHECK_FALSE(k_int);
  const auto numcols = li.get_numcols();

  li.release_backend();
  REQUIRE(li.is_backend_released());
  li.reconstruct_backend();
  REQUIRE_FALSE(li.is_backend_released());

  CHECK(li.get_numcols() == numcols);
  CHECK(li.is_integer(n_col) == n_int);
  CHECK(li.is_integer(k_col) == k_int);
}

TEST_CASE(  // NOLINT
    "investment master low_memory — compress reaches the monolithic plan "
    "like off")
{
  const auto mip_solver = solver_test::first_mip_solver();
  if (mip_solver.empty()) {
    MESSAGE("no exact MIP solver loaded — skipping");
    return;
  }
  const bool ran = solver_test::run_or_skip_license(
      [&]
      {
        const auto planning = make_pure_expansion_planning(mip_solver);
        const double mono = monolithic_mip_objective(planning);
        CHECK(mono == doctest::Approx(1200.0));

        // compress is the production default for SDDP / cascade; off is
        // the reference that always converged.
        for (const auto mode : {LowMemoryMode::off, LowMemoryMode::compress}) {
          CAPTURE(enum_name(mode));
          const auto opts = make_master_opts(mode);
          const auto res = solve_investment_master(planning, opts);
          REQUIRE(res.has_value());
          CHECK(res->converged);
          CHECK(res->lower_bound == doctest::Approx(mono).epsilon(1.0e-4));
          CHECK(res->upper_bound == doctest::Approx(mono).epsilon(1.0e-4));
          REQUIRE(res->best_builds.size() == 1);
          CHECK(res->best_builds.front() == doctest::Approx(1.0));
          REQUIRE_FALSE(res->iterations.empty());
          // Every iteration adds one full-value cut per scene (no α-cut
          // fallback), and LB never decreases across master iterations.
          for (const auto& it : res->iterations) {
            CHECK(it.cuts_added == std::ssize(planning.simulation.scene_array));
          }
          for (std::size_t i = 1; i < res->iterations.size(); ++i) {
            CHECK(res->iterations[i].lower_bound
                  >= res->iterations[i - 1].lower_bound - 1.0e-6);
          }
        }
      });
  if (!ran) {
    MESSAGE("MIP solver license unavailable — skipped");
  }
}

TEST_CASE(  // NOLINT
    "find_expansion_candidates — demand candidates, vector fields, "
    "continuous modules")
{
  auto planning = make_pure_expansion_planning("");

  // A demand expansion given as per-stage vectors: the first entry is the
  // candidate's module size / module count.
  REQUIRE_FALSE(planning.system.demand_array.empty());
  auto& dem = planning.system.demand_array.front();
  dem.expcap = std::vector<Real> {25.0, 30.0};
  dem.expmod = std::vector<Real> {2.0, 2.0};
  dem.integer_expmod = false;

  // A generator with an empty vector expcap is not a candidate.
  auto& gen0 = planning.system.generator_array.front();
  gen0.expcap = std::vector<Real> {};
  gen0.expmod = 3.0;

  const auto cands = find_expansion_candidates(planning);
  REQUIRE(cands.size() == 2);
  // Generators are listed first, then demands.
  CHECK(cands[0].class_name == "Generator");
  CHECK(cands[0].uid == Uid {2});
  CHECK(cands[0].integer);
  CHECK(cands[1].class_name == "Demand");
  CHECK(cands[1].uid == dem.uid);
  CHECK(cands[1].expcap == doctest::Approx(25.0));
  CHECK(cands[1].max_expmod == doctest::Approx(2.0));
  CHECK_FALSE(cands[1].integer);
}

TEST_CASE(  // NOLINT
    "solve_investment_master — max_iterations=1 stops with a valid bracket")
{
  const auto mip_solver = solver_test::first_mip_solver();
  if (mip_solver.empty()) {
    MESSAGE("no exact MIP solver loaded — skipping");
    return;
  }
  const bool ran = solver_test::run_or_skip_license(
      [&]
      {
        const auto planning = make_pure_expansion_planning(mip_solver);
        const double mono = monolithic_mip_objective(planning);

        InvestmentMasterOptions opts;

        opts.sddp_options = gtopt::test::engine_sddp_options();
        opts.max_iterations = 1;
        opts.sddp_options.max_iterations = 4;
        opts.sddp_options.stationary_tol = 0.0;
        opts.sddp_options.cut_sharing = CutSharingMode::none;
        opts.sddp_options.apertures = std::vector<Uid> {};
        opts.sddp_options.enable_api = false;

        const auto res = solve_investment_master(planning, opts);
        REQUIRE(res.has_value());
        CHECK(res->iterations.size() == 1);
        CHECK(res->best_builds.size() == 1);
        // UB is an operational cost of a feasible plan: never below the
        // true optimum; the master LB never above it.
        CHECK(res->upper_bound >= mono - (1.0e-6 * std::max(1.0, mono)));
        CHECK(res->lower_bound <= mono + (1.0e-6 * std::max(1.0, mono)));
      });
  if (!ran) {
    MESSAGE("MIP solver license unavailable — skipped");
  }
}
