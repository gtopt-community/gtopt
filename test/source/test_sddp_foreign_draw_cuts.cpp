// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_foreign_draw_cuts.cpp
 * @brief     A backward cut never comes from another realization's data
 *            (forward_sampling_mode = resampled / apertures, #1113)
 * @date      2026-12-16
 *
 * Under a forward re-draw the forward solution of a cell (scene s,
 * phase t) is at a drawn realization r.  Its cached cut data (objective,
 * state values, reduced costs) are a cut of r's value function, valid on
 * r's column only.  Every path that would install such data on another
 * column must instead re-solve at the cut's own data, or install nothing:
 *
 *  (a) multicut: the own-data cut runs first and its successful re-solve
 *      overwrites the cache with s's data; when the drawn re-solve then
 *      fails, the drawn cut on `varphi_r` must not fall back to that
 *      cache (it would put s's data on r's column);
 *  (b) the aperture-fallback cut (bcut) of a drawn cell with
 *      `backward_resolve_target = false`, or with a re-solve that fails;
 *  (c) `resampled` with `backward_resolve_target = false` drops the
 *      drawn cells' cuts: warned once at start-up, counted per iteration;
 *  (d) scenes that differ in scenario-indexed data the re-draw does not
 *      rewrite (the drawn realization is a hybrid): warned at start-up.
 *
 * Failures of the target re-solve are injected through
 * `SDDPMethod::set_backward_target_resolve_filter`.
 */

#include <atomic>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// The 2-scene / 3-phase hydro fixture with WET / DRY scenes (constant
/// inflow 11 vs 5), so a drawn realization changes the forward LP data.
[[nodiscard]] auto fdc_planning() -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  constexpr std::size_t phases = 3;
  constexpr std::size_t blocks = 4;
  std::vector<std::vector<std::vector<double>>> sched;
  for (const double q : {11.0, 5.0}) {
    sched.emplace_back(phases, std::vector<double>(blocks, q));
  }
  planning.system.flow_array[0].discharge = STBRealFieldSched {sched};
  planning.options.method = MethodType::sddp;
  return planning;
}

[[nodiscard]] auto fdc_options(CutSharingMode sharing) -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 6;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.cut_sharing = sharing;
  opts.forward_sampling = ForwardSamplingMode::resampled;
  opts.apertures = std::vector<Uid> {};  // pure Benders backward
  opts.enable_api = false;
  return opts;
}

/// Stored optimality cuts of a scene s that put a coefficient on another
/// scene's multicut column `varphi_r` (r != s) of the same cell.
[[nodiscard]] int fdc_foreign_column_cuts(const SDDPMethod& sddp,
                                          const PlanningLP& plp)
{
  const auto& sim = plp.simulation();
  const auto num_scenes = sim.scene_count();
  int n = 0;
  for (const auto& cut : sddp.stored_cuts()) {
    if (cut.type != CutType::Optimality) {
      continue;
    }
    for (const auto s : iota_range<SceneIndex>(0, num_scenes)) {
      if (sim.scenes()[s].uid() != cut.scene_uid) {
        continue;
      }
      for (const auto p : iota_range<PhaseIndex>(0, sim.phase_count())) {
        if (sim.phases()[p].uid() != cut.phase_uid) {
          continue;
        }
        for (const auto r : iota_range<SceneIndex>(0, num_scenes)) {
          if (r == s) {
            continue;
          }
          const auto* varphi = find_alpha_state_var(sim, s, p, r);
          if (varphi == nullptr) {
            continue;
          }
          for (const auto& [col, coeff] : cut.coefficients) {
            if (col == varphi->col() && coeff != 0.0) {
              ++n;
            }
          }
        }
      }
    }
  }
  return n;
}

struct FdcBcutRun
{
  int dropped {0};
  int foreign_cells {0};
  int foreign_failed {0};
  int resolves {0};
};

[[nodiscard]] int fdc_total_dropped(
    const std::vector<SDDPIterationResult>& results)
{
  int n = 0;
  for (const auto& r : results) {
    n += r.foreign_cuts_dropped;
  }
  return n;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP resampled multicut: a failed drawn re-solve after a successful own "
    "re-solve installs no cut on varphi_r")
{
  SUBCASE("control: the drawn cuts land on varphi_r when re-solves succeed")
  {
    PlanningLP plp(fdc_planning());
    SDDPMethod sddp(plp, fdc_options(CutSharingMode::multicut));
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    // Foreign draws happened and their cuts went to the drawn column.
    CHECK(fdc_foreign_column_cuts(sddp, plp) > 0);
    CHECK(fdc_total_dropped(*results) == 0);
  }

  SUBCASE("every drawn re-solve fails: no cut on any varphi_r")
  {
    PlanningLP plp(fdc_planning());
    SDDPMethod sddp(plp, fdc_options(CutSharingMode::multicut));
    std::atomic<int> drawn_failed {0};
    // The own-data re-solve (realization == scene) succeeds and rewrites
    // the cached cut data with the scene's own data; the drawn one fails.
    sddp.set_backward_target_resolve_filter(
        [&drawn_failed](SceneIndex s, PhaseIndex /*p*/, SceneIndex realization)
        {
          if (realization == s) {
            return true;
          }
          drawn_failed.fetch_add(1);
          return false;
        });
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE(drawn_failed.load() > 0);
    // Before the fix each failed drawn re-solve fell back to the cache —
    // by then the scene's OWN data — and installed it on varphi_r.
    CHECK(fdc_foreign_column_cuts(sddp, plp) == 0);
    CHECK(fdc_total_dropped(*results) == drawn_failed.load());
  }
}

TEST_CASE(  // NOLINT
    "SDDP resampled + backward_resolve_target=false drops the drawn cells' "
    "cuts, warned once and counted per iteration")
{
  for (const auto sharing : {CutSharingMode::none, CutSharingMode::multicut}) {
    CAPTURE(enum_name(sharing));
    PlanningLP plp(fdc_planning());
    auto opts = fdc_options(sharing);
    opts.backward_resolve_target = false;
    gtopt::test::LogCapture logs;
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    CHECK(logs.contains("backward_resolve_target=false"));
    CHECK(fdc_total_dropped(*results) > 0);
    CHECK(logs.contains("cut(s) not installed"));
    // Without a re-solve the cache of a drawn cell is r's forward solve:
    // valid on varphi_r (multicut), invalid on the scene's own α.
    for (const auto& r : *results) {
      CHECK(r.foreign_cuts_dropped >= 0);
      CHECK(r.foreign_cuts_dropped <= 2 * 2);  // scenes × backward phases
    }
  }

  SUBCASE("the default (re-solve on) neither warns nor drops")
  {
    PlanningLP plp(fdc_planning());
    gtopt::test::LogCapture logs;
    SDDPMethod sddp(plp, fdc_options(CutSharingMode::none));
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    CHECK_FALSE(logs.contains("backward_resolve_target=false"));
    CHECK(fdc_total_dropped(*results) == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP aperture fallback cut after a foreign draw: no cut from the drawn "
    "data")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available");
    return;
  }
  // Soft efin: every aperture LP is feasible.  The aperture-built cut is
  // discarded through the test seam, so every cell takes the Benders
  // fallback (bcut) path — otherwise reached only through rare solver
  // outcomes (an expected cut that breaks the source LP's optimality).
  // Both scenes are drawn from at every phase >= 1 (`resampled`), so some
  // cells hold the OTHER scene's forward solution.
  //
  // Before the fix the bcut of such a cell was built from the drawn
  // (foreign) forward data whenever no re-solve at the scene's own data
  // succeeded, and nothing was counted: `dropped` stayed 0, failing the
  // `dropped == foreign_cells` checks below.
  const auto run = [&solver](bool resolve_target, bool fail_resolve)
  {
    auto planning =
        make_4aperture_10phase_two_reservoir_planning(/*soft_efin=*/true);
    planning.options.lp_matrix_options.solver_name = solver;
    PlanningLP plp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 3;
    opts.convergence_tol = 1e-9;
    opts.stationary_tol = 0.0;
    opts.enable_api = false;
    opts.apertures = std::nullopt;  // per-phase aperture lists
    opts.aperture_solve_mode = ApertureSolveMode::warm;
    opts.forward_sampling = ForwardSamplingMode::resampled;
    opts.backward_resolve_target = resolve_target;
    SDDPMethod sddp(plp, opts);
    std::atomic<int> foreign_cells {0};
    std::atomic<int> foreign_failed {0};
    std::atomic<int> resolves {0};
    const auto is_foreign = [&sddp](SceneIndex s, PhaseIndex p)
    {
      const auto& st = sddp.all_scene_phase_states()[s][p];
      return st.sampled_scene.value_or(s) != s
          || st.sampled_aperture_scenario.has_value();
    };
    sddp.set_aperture_expected_cut_filter(
        [&](SceneIndex s, PhaseIndex p)
        {
          if (is_foreign(s, p)) {
            foreign_cells.fetch_add(1);
          }
          return false;  // always take the bcut path
        });
    if (fail_resolve) {
      sddp.set_backward_target_resolve_filter(
          [&](SceneIndex s, PhaseIndex p, SceneIndex /*realization*/)
          {
            resolves.fetch_add(1);
            if (is_foreign(s, p)) {
              foreign_failed.fetch_add(1);
            }
            return false;
          });
    }
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    return FdcBcutRun {
        .dropped = fdc_total_dropped(*results),
        .foreign_cells = foreign_cells.load(),
        .foreign_failed = foreign_failed.load(),
        .resolves = resolves.load(),
    };
  };

  SUBCASE("backward_resolve_target = false: every drawn cell loses its bcut")
  {
    const auto out = run(false, false);
    REQUIRE(out.foreign_cells > 0);
    CHECK(out.dropped == out.foreign_cells);
  }
  SUBCASE("the re-solve at the scene's own data fails")
  {
    const auto out = run(true, true);
    REQUIRE(out.resolves > 0);
    REQUIRE(out.foreign_cells > 0);
    CHECK(out.foreign_failed == out.foreign_cells);
    // Exactly the drawn cells whose re-solve failed lose their bcut; a
    // cell solved at its own data keeps the forward-cached bcut.
    CHECK(out.dropped == out.foreign_failed);
  }
  SUBCASE("control: successful re-solves drop nothing")
  {
    const auto out = run(true, false);
    REQUIRE(out.foreign_cells > 0);
    CHECK(out.dropped == 0);
  }
}

TEST_CASE(  // NOLINT
    "forward_draw_unrewritten_data: scenario data the re-draw keeps")
{
  SUBCASE("per-scene Generator.gcost is not rewritten: listed and warned")
  {
    auto planning = fdc_planning();
    std::vector<std::vector<std::vector<double>>> gcost;
    for (const double c : {40.0, 60.0}) {
      gcost.emplace_back(3, std::vector<double>(4, c));
    }
    planning.system.generator_array[1].gcost = TBSTBRealFieldSched {gcost};
    PlanningLP plp(std::move(planning));
    const auto fields = forward_draw_unrewritten_data(plp);
    REQUIRE(fields.size() == 1);
    CHECK(fields.front().contains("Generator"));
    CHECK(fields.front().contains("gcost"));

    gtopt::test::LogCapture logs;
    SDDPMethod sddp(plp, fdc_options(CutSharingMode::multicut));
    REQUIRE(sddp.ensure_initialized().has_value());
    CHECK(logs.contains("re-draws only inflows and profiles"));
  }

  SUBCASE("persistent forward sampling does not warn")
  {
    auto planning = fdc_planning();
    std::vector<std::vector<std::vector<double>>> gcost;
    for (const double c : {40.0, 60.0}) {
      gcost.emplace_back(3, std::vector<double>(4, c));
    }
    planning.system.generator_array[1].gcost = TBSTBRealFieldSched {gcost};
    PlanningLP plp(std::move(planning));
    gtopt::test::LogCapture logs;
    auto opts = fdc_options(CutSharingMode::multicut);
    opts.forward_sampling = ForwardSamplingMode::persistent;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.ensure_initialized().has_value());
    CHECK_FALSE(logs.contains("re-draws only inflows and profiles"));
  }

  SUBCASE("identical rows are not listed")
  {
    auto planning = fdc_planning();
    std::vector<std::vector<std::vector<double>>> gcost;
    gcost.reserve(2);
    for (int i = 0; i < 2; ++i) {
      gcost.emplace_back(3, std::vector<double>(4, 50.0));
    }
    planning.system.generator_array[1].gcost = TBSTBRealFieldSched {gcost};
    PlanningLP plp(std::move(planning));
    CHECK(forward_draw_unrewritten_data(plp).empty());
  }

  SUBCASE("scenario-dependent demand through a DemandProfile is re-drawn")
  {
    // The profile elements carry update_aperture: the draw rewrites them,
    // so a per-scene demand is not a hybrid and is not listed.
    auto planning = fdc_planning();
    std::vector<std::vector<std::vector<double>>> profile;
    for (const double f : {0.8, 1.0}) {
      profile.emplace_back(3, std::vector<double>(4, f));
    }
    planning.system.demand_profile_array = {
        DemandProfile {
            .uid = Uid {1},
            .name = "dp1",
            .demand = Uid {1},
            .profile = STBRealFieldSched {profile},
        },
    };
    PlanningLP plp(std::move(planning));
    CHECK(forward_draw_unrewritten_data(plp).empty());
    gtopt::test::LogCapture logs;
    SDDPMethod sddp(plp, fdc_options(CutSharingMode::multicut));
    REQUIRE(sddp.ensure_initialized().has_value());
    CHECK_FALSE(logs.contains("re-draws only inflows and profiles"));
  }
}
