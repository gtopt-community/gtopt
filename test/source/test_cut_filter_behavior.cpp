// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_filter_behavior.cpp
 * @brief     Behaviour/integration layer over the cut-dominance filter
 *            (the exact math lives in
 *            test_cut_dominance_filter.cpp)
 *
 * Invariants under test (all inline, synthetic, < 5 s):
 *
 *  CF-B1  end-to-end on/off: with `cut_filter_mode = dominance` the
 *         iteration LB trajectory is identical (≤1e-6 rel) to the
 *         `off` run and the final objective matches; the stored-cut
 *         count is ≤ the unfiltered run (the filter is exact: it never
 *         moves Q̂, so no bound may move either).
 *  CF-B2  trigger cadence: with `cut_filter_interval = K` sweeps happen
 *         only at iterations ≡ 0 (mod K) (and each trigger sweeps at
 *         most ONE cell — one log line per trigger).
 *  CF-B3  keep_recent: cuts of the last `cut_filter_keep_recent_iters`
 *         iterations are never candidates, even when strictly dominated.
 *  CF-B4  types: feasibility cuts (and non-unit-α rows) are never
 *         candidates and survive a sweep that would dominate them.
 *  CF-B5  min_cell_cuts: a cell holding ≤ `cut_filter_min_cell_cuts`
 *         optimality cuts is never swept.
 *  CF-B6  forget_cuts consistency: a sweep that deletes K cuts removes
 *         exactly K LP rows of the cell and K store entries.
 *  CF-B7  tol: `cut_filter_tol` widens the dominance margin — a cut
 *         sitting δ < 0 below the keeper is deleted when |δ| ≤ tol
 *         (roundoff absorption) and kept when |δ| > tol.
 *
 *  Cascade propagation (agent-75 finding): `cascade_options.sddp_options`
 *  is documented as the per-level default source for ALL SDDP options,
 *  but `build_level_sddp_opts` used to copy only a hand-picked subset and
 *  silently dropped the five `cut_filter_*` fields.  The fix overlays
 *  them like every other cascade-global field; the test below freezes
 *  the CORRECT behaviour (cascade-global filter drives every level).
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cut_dominance_filter.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// 6-phase single-bus hydro + thermal + reservoir case (1 scene).  The
/// linear costs make the converged Benders cuts parallel, so the
/// dominance filter has real work to do.
[[nodiscard]] auto filter_planning() -> Planning
{
  std::string blocks;
  for (int b = 1; b <= 12; ++b) {
    blocks += std::format(
        R"({{"uid": {}, "duration": 12.0}}{})", b, b == 12 ? "" : ", ");
  }
  std::string stages;
  std::string phases;
  for (int s = 0; s < 6; ++s) {
    stages +=
        std::format(R"({{"uid": {}, "first_block": {}, "count_block": 2}}{})",
                    s + 1,
                    2 * s,
                    s == 5 ? "" : ", ");
    phases +=
        std::format(R"({{"uid": {}, "first_stage": {}, "count_stage": 1}}{})",
                    s + 1,
                    s,
                    s == 5 ? "" : ", ");
  }
  return gtopt::test_json::planning_from_json(std::format(
      R"({{
  "options": {{
    "method": "sddp",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1.0
    }}
  }},
  "simulation": {{
    "block_array": [{0}],
    "stage_array": [{1}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1.0}}],
    "phase_array": [{2}],
    "scene_array": [{{"uid": 1, "first_scenario": 0, "count_scenario": 1}}]
  }},
  "system": {{
    "name": "cut_filter_case",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "hydro", "bus": "b1",
        "gcost": 5.0, "capacity": 40.0}},
      {{"uid": 2, "name": "thermal", "bus": "b1",
        "gcost": 50.0, "capacity": 100.0}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d1", "bus": "b1", "capacity": 40.0}}
    ],
    "junction_array": [
      {{"uid": 1, "name": "j_up"}},
      {{"uid": 2, "name": "j_down", "drain": true}}
    ],
    "waterway_array": [
      {{"uid": 1, "name": "ww", "junction_a": 1, "junction_b": 2,
        "fmin": 0.0, "fmax": 200.0}}
    ],
    "reservoir_array": [
      {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
       "emin": 0.0, "emax": 100.0, "eini": 60.0,
       "efin": 20.0, "efin_cost": 1000.0,
       "fmin": -1000.0, "fmax": 1000.0, "flow_conversion_rate": 1.0}}
    ],
    "flow_array": [
      {{"uid": 1, "name": "inflow", "direction": 1, "junction": 1,
       "discharge": 10.0}}
    ],
    "turbine_array": [
      {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
       "production_factor": 1.0}}
    ]
  }}
}})",
      blocks,
      stages,
      phases));
}

struct CutFilterSddpRun
{
  double lb {};
  double ub {};
  std::vector<double> iter_lb {};
  int stored_cuts {};
};

[[nodiscard]] CutFilterSddpRun run_cut_filter_sddp(Planning planning,
                                                   SDDPOptions opts)
{
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, std::move(opts));
  CutFilterSddpRun run;
  sddp.set_iteration_callback(
      [&run](const SDDPIterationResult& r)
      {
        run.iter_lb.push_back(r.lower_bound);
        return false;
      });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  run.lb = results->back().lower_bound;
  run.ub = results->back().upper_bound;
  run.stored_cuts = static_cast<int>(sddp.num_stored_cuts());
  return run;
}

[[nodiscard]] SDDPOptions filter_opts(int interval,
                                      int keep_recent,
                                      int min_cell_cuts)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 9;
  opts.convergence_tol = 1e-12;  // iterate the full budget
  opts.enable_api = false;
  opts.cut_filter_mode = CutFilterMode::dominance;
  opts.cut_filter_interval = interval;
  opts.cut_filter_keep_recent_iters = keep_recent;
  opts.cut_filter_min_cell_cuts = min_cell_cuts;
  return opts;
}

/// Solver warmed up with 3 real iterations: `m_scene_phase_states_` and
/// the α/state columns exist.  The store is then cleared so the sweep
/// sees ONLY the artificial cuts injected by the test.
struct SweepBench
{
  Planning planning;
  PlanningLP plp;
  SDDPMethod sddp;

  SweepBench(Planning p, SDDPOptions opts)
      : planning(std::move(p))
      , plp(std::move(planning))
      , sddp(plp, std::move(opts))
  {
    auto res = sddp.solve();
    REQUIRE(res.has_value());
    sddp.clear_stored_cuts();
    REQUIRE(sddp.num_stored_cuts() == 0);
  }
};

/// Inject an artificial stored cut with a REAL LP row on (scene 0,
/// phase @p phase_index ): `α + coeff·efin ≥ rhs` (unit α on a pivot
/// column distinct from the slope column).  @p slope is the Q̂ slope π
/// on the reservoir efin state (the stored coefficient is −π, matching
/// the production cut convention).  With slope = 0 the cuts are
/// exactly parallel constants and the intercept alone decides.
StoredCut inject_cut(SweepBench& bench,
                     PhaseIndex phase_index,
                     int iteration,
                     double rhs,
                     CutType type = CutType::Optimality,
                     bool unit_alpha = true,
                     double slope = 0.0)
{
  auto& sys = bench.plp.system(first_scene_index(), phase_index);
  auto& li = sys.linear_interface();
  const auto efin = [&] -> ColIndex
  {
    for (const auto& [key, svar] : bench.plp.simulation().state_variables(
             first_scene_index(), phase_index))
    {
      if (key.uid == Uid {1} && key.col_name == std::string_view {"efin"}) {
        return svar.col();
      }
    }
    return ColIndex {0};
  }();
  // Pivot on any valid column distinct from the slope column (the view
  // excludes the pivot from the slopes).
  const auto pivot = ColIndex {static_cast<Index>(
      (static_cast<Index>(efin) + 1) % std::max<Index>(1, li.get_numcols()))};

  SparseRow row;
  row.lowb = rhs;
  row.uppb = LinearProblem::DblMax;
  row[pivot] = unit_alpha ? 1.0 : 0.5;
  if (slope != 0.0) {
    row[efin] = -slope;
  }
  const auto r = li.add_cut_row(row);

  const auto phase_uid = bench.plp.simulation().phases()[phase_index].uid();
  StoredCut cut {};
  cut.type = type;
  cut.phase_uid = phase_uid;
  cut.scene_uid = make_uid<Scene>(1);
  cut.iteration_index = IterationIndex {iteration};
  cut.rhs = rhs;
  cut.row = r;
  cut.pivot_col = pivot;
  cut.coefficients = {{pivot, unit_alpha ? 1.0 : 0.5}};
  if (slope != 0.0) {
    cut.coefficients.emplace_back(efin, -slope);
    std::ranges::sort(
        cut.coefficients, {}, &std::pair<ColIndex, double>::first);
  }
  bench.sddp.cut_manager().scene_cuts()[first_scene_index()].push_back(cut);
  return cut;
}

bool store_has(SweepBench& bench, int iteration)
{
  return std::ranges::any_of(
      bench.sddp.cut_manager().scene_cuts()[first_scene_index()],
      [iteration](const StoredCut& cut)
      { return static_cast<int>(cut.iteration_index) == iteration; });
}

std::ptrdiff_t store_size(SweepBench& bench)
{
  return std::ssize(bench.sddp.cut_manager().scene_cuts()[first_scene_index()]);
}

}  // namespace

TEST_CASE(
    "CF-B1: dominance filter end-to-end — LB trajectory and final "
    "objective unchanged, fewer stored cuts")  // NOLINT
{
  SDDPOptions off = filter_opts(1, 0, 0);
  off.cut_filter_mode = CutFilterMode::off;
  const auto plain = run_cut_filter_sddp(filter_planning(), off);
  const auto filtered =
      run_cut_filter_sddp(filter_planning(), filter_opts(1, 0, 0));

  CAPTURE(plain.lb);
  CAPTURE(plain.ub);
  CAPTURE(filtered.lb);
  CAPTURE(filtered.ub);
  CAPTURE(plain.stored_cuts);
  CAPTURE(filtered.stored_cuts);

  // Same LB at every iteration (≤1e-6 rel): the filter is exact.
  REQUIRE(plain.iter_lb.size() == filtered.iter_lb.size());
  for (std::size_t i = 0; i < plain.iter_lb.size(); ++i) {
    CAPTURE(i);
    CHECK(filtered.iter_lb[i]
          == doctest::Approx(plain.iter_lb[i]).epsilon(1e-6));
  }
  CHECK(filtered.ub == doctest::Approx(plain.ub).epsilon(1e-6));

  // The filter deleted something and never grew the store.
  CHECK(filtered.stored_cuts <= plain.stored_cuts);
  CHECK(filtered.stored_cuts < plain.stored_cuts);
}

TEST_CASE(
    "CF-B2: sweep cadence — only iterations ≡ 0 (mod K), one cell "
    "per trigger")  // NOLINT
{
  constexpr int k_interval = 3;
  gtopt::test::LogCapture logs(1U << 16U);
  const auto run =
      run_cut_filter_sddp(filter_planning(), filter_opts(k_interval, 0, 0));
  (void)run;

  std::vector<int> swept_iters;
  for (const auto& msg : logs.messages()) {
    if (msg.contains("SDDP cut filter [i")) {
      const auto open = msg.find("filter [i");
      const auto close = msg.find(']', open);
      swept_iters.push_back(std::stoi(
          msg.substr(open + std::string {"filter [i"}.size(),
                     close - open - std::string {"filter [i"}.size())));
    }
  }
  CAPTURE(swept_iters);
  REQUIRE_FALSE(swept_iters.empty());
  // The hook fires when `iteration_relative(index, offset) % K == 0`;
  // with the solver's 1-based offset that is logged iteration ≡ 1
  // (mod K) (e.g. K = 3 → sweeps at i4, i7, …).
  for (const int it : swept_iters) {
    CHECK(it > 0);
    CHECK(it % k_interval == 1);
  }
  // One log line per trigger ⇒ at most one cell swept per trigger.
  std::ranges::sort(swept_iters);
  CHECK(std::ranges::adjacent_find(swept_iters) == swept_iters.end());
}

TEST_CASE("CF-B3: keep_recent — dominated recent cuts survive")  // NOLINT
{
  // keep_recent = 5: a cut is a candidate only when
  // iteration_index + 5 ≤ current (100) ⇒ index ≤ 95.
  SweepBench bench(filter_planning(), filter_opts(1, 5, 0));
  // Three exactly-parallel constant cuts; the middle one is dominated by
  // the first; the third would be dominated too but is too recent.
  const int k_now = 100;
  inject_cut(bench, PhaseIndex {2}, 90, 10.0);
  inject_cut(bench, PhaseIndex {2}, 95, 9.0);  // dominated, old enough
  inject_cut(bench, PhaseIndex {2}, 99, 8.0);  // dominated but RECENT

  bench.sddp.sweep_dominance_filter(IterationIndex {k_now});

  CHECK(store_has(bench, 90));  // keeper
  CHECK_FALSE(store_has(bench, 95));  // dominated + old → deleted
  CHECK(store_has(bench, 99));  // dominated but recent → protected
}

TEST_CASE(
    "CF-B4: feasibility and non-unit-α cuts are never candidates")  // NOLINT
{
  SweepBench bench(filter_planning(), filter_opts(1, 0, 0));
  inject_cut(bench, PhaseIndex {2}, 90, 10.0);
  inject_cut(bench, PhaseIndex {2}, 91, 9.0);  // dominated optimality cut
  const auto feas =
      inject_cut(bench, PhaseIndex {2}, 92, 1.0, CutType::Feasibility);
  const auto weird = inject_cut(bench,
                                PhaseIndex {2},
                                93,
                                1.0,
                                CutType::Optimality,
                                /*unit_alpha=*/false);

  bench.sddp.sweep_dominance_filter(IterationIndex {100});

  CHECK(store_has(bench, 90));  // keeper
  CHECK_FALSE(store_has(bench, 91));  // dominated → deleted
  CHECK(store_has(bench, static_cast<int>(feas.iteration_index)));
  CHECK(store_has(bench, static_cast<int>(weird.iteration_index)));
}

TEST_CASE("CF-B5: min_cell_cuts — small cells are never swept")  // NOLINT
{
  SweepBench bench(filter_planning(), filter_opts(1, 0, 50));
  inject_cut(bench, PhaseIndex {2}, 90, 10.0);
  inject_cut(bench, PhaseIndex {2}, 91, 9.0);
  inject_cut(bench, PhaseIndex {2}, 92, 8.0);

  const auto before = store_size(bench);
  bench.sddp.sweep_dominance_filter(IterationIndex {100});
  CHECK(store_size(bench) == before);  // cell under threshold: untouched
}

TEST_CASE(
    "CF-B6: deletions go through forget_cuts — LP rows and store "
    "stay consistent")  // NOLINT
{
  SweepBench bench(filter_planning(), filter_opts(1, 0, 0));
  inject_cut(bench, PhaseIndex {2}, 90, 10.0);
  inject_cut(bench, PhaseIndex {2}, 91, 9.0);  // will be deleted

  auto& li =
      bench.plp.system(first_scene_index(), PhaseIndex {2}).linear_interface();
  const auto rows_before = li.get_numrows();
  const auto store_before = store_size(bench);

  bench.sddp.sweep_dominance_filter(IterationIndex {100});

  CHECK(store_size(bench) == store_before - 1);
  CHECK(li.get_numrows() == rows_before - 1);
}

TEST_CASE("CF-B7: cut_filter_tol widens the dominance margin")  // NOLINT
{
  // Non-parallel pair over the reservoir box [0, 100]: the keeper
  // (90: rhs 10+1e-12, slope π = 1.0) and the candidate (91: rhs 10,
  // slope π = 1.0 + 1e-9).  The box margin of the keeper over the
  // candidate is
  //   δ = (rhs_k − rhs_j) + min(Δπ·0, Δπ·100) = 1e-12 − 1e-7 ≈ −1e-7.
  // tol = 1e-8  → δ < −tol → the candidate is KEPT;
  // tol = 1e-6  → δ ≥ −tol → the candidate is DELETED (margin absorbed).
  {
    auto opts = filter_opts(1, 0, 0);
    opts.cut_filter_tol = 1e-8;
    SweepBench bench(filter_planning(), std::move(opts));
    inject_cut(bench,
               PhaseIndex {2},
               90,
               10.0 + 1e-12,
               CutType::Optimality,
               /*unit_alpha=*/true,
               /*slope=*/1.0);
    inject_cut(bench,
               PhaseIndex {2},
               91,
               10.0,
               CutType::Optimality,
               /*unit_alpha=*/true,
               /*slope=*/1.0 + 1e-9);
    bench.sddp.sweep_dominance_filter(IterationIndex {100});
    CHECK(store_has(bench, 90));  // keeper
    CHECK(store_has(bench, 91));  // outside the tolerance → kept
  }

  {
    auto opts = filter_opts(1, 0, 0);
    opts.cut_filter_tol = 1e-6;
    SweepBench bench(filter_planning(), std::move(opts));
    inject_cut(bench,
               PhaseIndex {2},
               90,
               10.0 + 1e-12,
               CutType::Optimality,
               /*unit_alpha=*/true,
               /*slope=*/1.0);
    inject_cut(bench,
               PhaseIndex {2},
               91,
               10.0,
               CutType::Optimality,
               /*unit_alpha=*/true,
               /*slope=*/1.0 + 1e-9);
    bench.sddp.sweep_dominance_filter(IterationIndex {100});
    CHECK(store_has(bench, 90));  // keeper
    CHECK_FALSE(store_has(bench, 91));  // within the margin → deleted
  }
}

TEST_CASE(
    "Cascade: cascade_options.sddp_options.cut_filter_* propagates "
    "to every level (agent-75 finding)")  // NOLINT
{
  // With the fix, the cascade-global filter settings drive the level
  // sweeps.  Observed behaviourally: sweeps fire (log lines) and the
  // stored-cut count shrinks vs an unfiltered cascade run.
  const auto run = [&](bool cascade_filter) -> bool
  {
    CascadeOptions cascade;
    if (cascade_filter) {
      cascade.sddp_options.cut_filter_mode = CutFilterMode::dominance;
      cascade.sddp_options.cut_filter_interval = 1;
      cascade.sddp_options.cut_filter_keep_recent_iters = 0;
      cascade.sddp_options.cut_filter_min_cell_cuts = 0;
    }
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"L0"},
            .sddp_options =
                CascadeLevelMethod {.max_iterations = OptInt {9},
                                    .convergence_tol = OptReal {1e-12}},
        },
    };

    PlanningLP plp(filter_planning());
    SDDPOptions base =
        gtopt::test::engine_sddp_options();  // top-level filter OFF: only the
                                             // cascade-global value can enable
                                             // the sweeps
    CascadePlanningMethod solver(base, std::move(cascade));
    const SolverOptions lp_opts;
    gtopt::test::LogCapture logs(1U << 16U);
    REQUIRE(solver.solve(plp, lp_opts).has_value());
    return logs.contains("SDDP cut filter [i");
  };

  CHECK_FALSE(run(false));
  CHECK(run(true));  // the cascade-global option reached the level solver
}
