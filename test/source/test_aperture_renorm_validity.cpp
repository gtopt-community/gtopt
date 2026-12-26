// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Validity of the expected aperture cut when apertures are dropped
// (`aperture_drop_weighting`; ApertureInfeasibilityMode::drop, the soft
// window of `aperture_fcut_after_drops > 0`, and every fallback).
//
// Hand-solved 2-phase / 2-aperture example (state x = reservoir volume,
// phase-2 LP per aperture; p_A = p_B = 0.5; hard cap 10, no spillway,
// turbine cap 12, demand 12, thermal 100 $/MWh):
//   A (wet,  inflow 14): needs release u >= x + 4, u <= 12  ->  feasible iff
//                        x <= 8;  cost 100*max(0, 12 - u) = 0.
//   B (dry,  inflow  0): u <= x, u <= 12                    ->  feasible on
//                        [0, 10]; cost Q_B(x) = 100*max(0, 12 - x).
// True Q(x) = 0.5 Q_A + 0.5 Q_B = 50*max(0, 12-x) on [0, 8], +inf for x > 8.
// Trial x^ = 9: A infeasible, B feasible with Q_B = 300, slope -100.
//
// The cut renormalised over the feasible apertures (B alone, weight 1) is
// alpha >= 1200 - 100x: 2x the true Q on [0, 8].  A renormalised cut is
// valid only if (1 - P_F) Q_F(x) <= sum_D p_k Q_k(x), false here (Q_A = 0).
// The probability-preserving cut 0.5 (B cut) + 0.5 (alpha >= L), with L = 0
// a floor of Q_A, is alpha >= 600 - 50x = Q on [0, 8]: valid and tight.

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{
constexpr double q_true(double x)
{
  return 50.0 * (12.0 - x > 0.0 ? 12.0 - x : 0.0);  // valid for x in [0, 8]
}

// cut row  alpha + 100 x >= rhs   (alpha = col 0, x = col 1)
SparseRow make_cut(double scale, double rhs)
{
  auto c = SparseRow {
      .lowb = rhs,
      .uppb = LinearProblem::DblMax,
  };
  c[ColIndex {0}] = scale;
  c[ColIndex {1}] = 100.0 * scale;
  return c;
}

// alpha >= lb  (the dropped aperture's floor row)
SparseRow make_bound_row(double lb)
{
  auto c = SparseRow {
      .lowb = lb,
      .uppb = LinearProblem::DblMax,
  };
  c[ColIndex {0}] = 1.0;
  return c;
}

// alpha lower bound implied by the cut at state x (alpha >= (rhs - a_x x)/a_a)
double cut_value(const SparseRow& c, double x)
{
  const auto it = c.cmap.find(ColIndex {1});
  const double a_x = it == c.cmap.end() ? 0.0 : it->second;
  return (c.lowb - (a_x * x)) / c.cmap.at(ColIndex {0});
}
}  // namespace

TEST_CASE("renormalised aperture cut overestimates Q (drop mode)")  // NOLINT
{
  // Aperture B alone survives; `weighted_average_benders_cut` renormalises
  // its weight to 1 (the pre-2026-12 production path), so the expected cut
  // is B's cut verbatim.
  const std::vector<SparseRow> cuts = {make_cut(1.0, 1200.0)};
  const std::vector<double> w = {0.5};  // total_weight 0.5 -> renormalised 1
  const auto ecut = weighted_average_benders_cut(cuts, w);

  SUBCASE("tight at the trial point's Q_B, but above the true Q on [0,8]")
  {
    CHECK(cut_value(ecut, 9.0) == doctest::Approx(300.0));
    for (const double x : {0.0, 2.0, 4.0, 6.0, 8.0}) {
      CAPTURE(x);
      CHECK(cut_value(ecut, x) > q_true(x) + 1.0);  // INVALID cut
    }
    CHECK(cut_value(ecut, 8.0) == doctest::Approx(400.0));
    CHECK(q_true(8.0) == doctest::Approx(200.0));  // overestimate = 200
  }

  SUBCASE("probability-preserving cut (weight 0.5, Q_A >= 0) is valid")
  {
    // 0.5 (alpha + 100x >= 1200) + 0.5 (alpha >= 0) = alpha + 50x >= 600.
    // (The first draft scaled the alpha coefficient too, which is the
    // renormalised cut again.)
    auto vcut = make_cut(1.0, 600.0);
    vcut[ColIndex {1}] = 50.0;
    for (const double x : {0.0, 2.0, 4.0, 6.0, 8.0}) {
      CAPTURE(x);
      CHECK(cut_value(vcut, x) <= q_true(x) + 1e-9);
    }
    CHECK(cut_value(vcut, 8.0) == doctest::Approx(q_true(8.0)));
  }
}

TEST_CASE(  // NOLINT
    "probability_weighted_benders_cut - preserves the probability mass")
{
  const auto b_cut = make_cut(1.0, 1200.0);

  SUBCASE("lower_bound completion: 0.5 B + 0.5 (alpha >= 0) = 600 - 50x")
  {
    const auto lb_cut = probability_weighted_benders_cut(
        {b_cut, make_bound_row(0.0)}, {0.5, 0.5});
    CHECK(lb_cut.cmap.at(ColIndex {0}) == doctest::Approx(1.0));
    CHECK(lb_cut.cmap.at(ColIndex {1}) == doctest::Approx(50.0));
    CHECK(lb_cut.lowb == doctest::Approx(600.0));
    // Valid on the whole feasible domain, and tight on [0, 8].
    for (int i = 0; i <= 32; ++i) {
      const double x = 0.25 * i;
      CAPTURE(x);
      CHECK(cut_value(lb_cut, x) <= q_true(x) + 1e-9);
      CHECK(cut_value(lb_cut, x) == doctest::Approx(q_true(x)));
    }
  }

  SUBCASE("a floor L below min Q_A keeps the cut valid (looser)")
  {
    const auto lb_cut = probability_weighted_benders_cut(
        {b_cut, make_bound_row(-100.0)}, {0.5, 0.5});
    for (int i = 0; i <= 16; ++i) {
      const double x = 0.5 * i;
      CAPTURE(x);
      CHECK(cut_value(lb_cut, x) <= q_true(x) + 1e-9);
      CHECK(cut_value(lb_cut, x) == doctest::Approx(q_true(x) - 50.0));
    }
  }

  SUBCASE("no renormalisation behind the caller's back")
  {
    // One cut with weight 0.5: weighted_average returns it verbatim (rhs
    // 1200), the mass-preserving sum halves every term (rhs 600, alpha 0.5).
    const auto half = probability_weighted_benders_cut({b_cut}, {0.5});
    CHECK(half.lowb == doctest::Approx(600.0));
    CHECK(half.cmap.at(ColIndex {0}) == doctest::Approx(0.5));
    CHECK(weighted_average_benders_cut({b_cut}, {0.5}).lowb
          == doctest::Approx(1200.0));
  }

  SUBCASE("weights renormalised by the caller reproduce the legacy cut")
  {
    const auto rn = probability_weighted_benders_cut({b_cut}, {1.0});
    CHECK(rn.lowb == doctest::Approx(1200.0));
    CHECK(rn.cmap.at(ColIndex {1}) == doctest::Approx(100.0));
  }

  SUBCASE("empty / size mismatch give an empty row")
  {
    CHECK(probability_weighted_benders_cut({}, {}).cmap.empty());
    CHECK(probability_weighted_benders_cut({b_cut}, {0.5, 0.5}).cmap.empty());
  }
}

TEST_CASE("ApertureDropWeighting - names, aliases, default, JSON")  // NOLINT
{
  CHECK(enum_name(ApertureDropWeighting::lower_bound) == "lower_bound");
  CHECK(enum_name(ApertureDropWeighting::skip_cut) == "skip_cut");
  CHECK(enum_name(ApertureDropWeighting::renormalise) == "renormalise");
  CHECK(enum_from_name<ApertureDropWeighting>("renormalize")
        == ApertureDropWeighting::renormalise);
  CHECK_FALSE(enum_from_name<ApertureDropWeighting>("rescale").has_value());
  CHECK(default_aperture_drop_weighting == ApertureDropWeighting::lower_bound);
  CHECK(default_aperture_fcut_after_drops == 0);

  const SDDPOptions runtime {};
  CHECK(runtime.aperture_drop_weighting == ApertureDropWeighting::lower_bound);
  CHECK(runtime.aperture_fcut_after_drops == 0);

  SUBCASE("parse, absent, unknown")
  {
    const auto opts = daw::json::from_json<SddpOptions>(
        std::string_view {R"({"aperture_drop_weighting": "skip_cut"})"});
    CHECK(opts.aperture_drop_weighting == ApertureDropWeighting::skip_cut);
    const auto none =
        daw::json::from_json<SddpOptions>(std::string_view {"{}"});
    CHECK_FALSE(none.aperture_drop_weighting.has_value());
    CHECK_THROWS((void)daw::json::from_json<SddpOptions>(
        std::string_view {R"({"aperture_drop_weighting": "rescale"})"}));
  }
  SUBCASE("round trip")
  {
    for (const auto w : {ApertureDropWeighting::lower_bound,
                         ApertureDropWeighting::skip_cut,
                         ApertureDropWeighting::renormalise})
    {
      SddpOptions opts {};
      opts.aperture_drop_weighting = w;
      const std::string json = daw::json::to_json(opts);
      CAPTURE(json);
      const auto rt =
          daw::json::from_json<SddpOptions>(std::string_view {json});
      CHECK(rt.aperture_drop_weighting == w);
    }
  }
  SUBCASE("merge: overlay wins, unset keeps the base")
  {
    SddpOptions base {};
    base.aperture_drop_weighting = ApertureDropWeighting::renormalise;
    base.merge(SddpOptions {});
    CHECK(base.aperture_drop_weighting == ApertureDropWeighting::renormalise);
    SddpOptions overlay {};
    overlay.aperture_drop_weighting = ApertureDropWeighting::skip_cut;
    base.merge(std::move(overlay));
    CHECK(base.aperture_drop_weighting == ApertureDropWeighting::skip_cut);
  }
  SUBCASE("PlanningOptionsLP accessor")
  {
    auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
    {
      const PlanningLP plp(Planning {planning});
      CHECK(plp.options().sddp_aperture_drop_weighting()
            == ApertureDropWeighting::lower_bound);
    }
    planning.options.sddp_options.aperture_drop_weighting =
        ApertureDropWeighting::renormalise;
    const PlanningLP plp(std::move(planning));
    CHECK(plp.options().sddp_aperture_drop_weighting()
          == ApertureDropWeighting::renormalise);
  }
}

TEST_CASE(  // NOLINT
    "ApertureDropTracker - drop-cut outcomes and once-per-run flag")
{
  ApertureDropTracker tracker;
  const IterationIndex i0 {0};
  const IterationIndex i1 {1};
  CHECK_FALSE(tracker.record_drop_cut(i0, ApertureDropCutOutcome::none));
  CHECK_FALSE(tracker.record_drop_cut(i0, ApertureDropCutOutcome::lower_bound));
  CHECK_FALSE(tracker.record_drop_cut(i0, ApertureDropCutOutcome::skipped));
  CHECK_FALSE(
      tracker.record_drop_cut(i1, ApertureDropCutOutcome::skipped_no_bound));
  // The first renormalised cut asks for the WARNING, later ones do not.
  CHECK(tracker.record_drop_cut(i1, ApertureDropCutOutcome::renormalised));
  CHECK_FALSE(
      tracker.record_drop_cut(i1, ApertureDropCutOutcome::renormalised));

  const auto c0 = tracker.iteration_counts(i0);
  CHECK(c0.lb_cuts == 1);
  CHECK(c0.skipped_cuts == 1);
  CHECK(c0.renormalised_cuts == 0);
  const auto c1 = tracker.iteration_counts(i1);
  CHECK(c1.skipped_cuts == 1);
  CHECK(c1.renormalised_cuts == 2);

  const auto sum = tracker.summary();
  CHECK(sum.lb_cuts == 1);
  CHECK(sum.skipped_cuts == 2);
  CHECK(sum.renormalised_cuts == 2);

  ApertureSummary total;
  total.accumulate(sum);
  total.accumulate(sum);
  CHECK(total.renormalised_cuts == 4);

  // reset() re-arms the once-per-run warning.
  tracker.reset();
  CHECK(tracker.summary().renormalised_cuts == 0);
  CHECK(tracker.record_drop_cut(i0, ApertureDropCutOutcome::renormalised));
}

// ─── SDDP integration: the counterexample as a live 2-phase model ──────────
//
// Phase 1 (forward scene = the dry scenario): eini 10, no inflow, demand 3
// served by a free solar unit (3 MW) or the hydro (1 $/MWh); the reservoir
// end volume x = 10 - u1 is the state.  Phase 2 (demand 12, turbine cap 12,
// hydro 1 $/MWh, thermal 100 $/MWh, cap 10, NO spillway) has two
// apertures, p = 0.5 each: A wet (inflow 14, feasible iff x <= 8) and B dry
// (inflow 0).
//   Q_A(x) = x + 4,  Q_B(x) = 1200 - 99x,  Q(x) = 602 - 49x on [7, 8],
//   total(u1) = u1 + Q(10 - u1) = 112 + 50 u1,  x <= 8  =>  u1 >= 2,
//   deterministic-equivalent optimum = 212  (u1 = 2, x = 8).
// Iteration 1 is myopic (alpha = 0): u1 = 0, x^ = 10, so A is infeasible.
//
// The old settings (feasibility_cut with aperture_fcut_after_drops = 2 and
// renormalised cuts) install alpha >= 1200 - 99x at x^ = 10 twice, then
// the feasibility cut x <= 8: the master is forced to x = 8 where the
// invalid cut gives alpha >= 408, so LB = 410 > 212 = optimum.
namespace
{

constexpr double wet_cap_optimum = 212.0;

auto make_wet_cap_planning(const std::string& solver) -> Planning
{
  using Vec2D = std::vector<std::vector<double>>;
  using Vec3D = std::vector<std::vector<std::vector<double>>>;

  Simulation simulation = {
      .block_array = make_uniform_blocks(2, 1.0),
      .stage_array =
          {
              Stage {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
              Stage {
                  .uid = Uid {2},
                  .first_block = 1,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
                  .probability_factor = 1.0,
              },
              {
                  .uid = Uid {2},
                  .probability_factor = 1.0,
              },
          },
      .phase_array =
          {
              Phase {
                  .uid = Uid {1},
                  .first_stage = 0,
                  .count_stage = 1,
              },
              Phase {
                  .uid = Uid {2},
                  .first_stage = 1,
                  .count_stage = 1,
                  .apertures = {Uid {1}, Uid {2}},
              },
          },
      // One forward scene: the dry scenario.  The wet scenario is only an
      // aperture source (its forward phase 2 would be infeasible at
      // x^ = 10 and trigger the forward elastic path instead).
      .scene_array =
          {
              {
                  .uid = Uid {1},
                  .name = "dry",
                  .active = true,
                  .first_scenario = 0,
                  .count_scenario = 1,
              },
          },
      .aperture_array =
          {
              Aperture {
                  .uid = Uid {1},
                  .source_scenario = Uid {1},
                  .probability_factor = 0.5,
              },
              Aperture {
                  .uid = Uid {2},
                  .source_scenario = Uid {2},
                  .probability_factor = 0.5,
              },
          },
      .probability_rescale = ProbabilityRescaleMode::none,
  };

  System system = {
      .name = "aperture_wet_cap",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {1},
                  .lmax = Vec2D {{3.0}, {12.0}},
                  .capacity = 12.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro_gen",
                  .bus = Uid {1},
                  .gcost = 1.0,
                  .capacity = 12.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal_gen",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {3},
                  .name = "solar",
                  .bus = Uid {1},
                  .pmax = Vec2D {{3.0}, {0.0}},
                  .gcost = 0.0,
                  .capacity = 3.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_up",
              },
              {
                  .uid = Uid {2},
                  .name = "j_down",
                  .drain = true,
              },
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww1",
                  .junction_a = Uid {1},
                  .junction_b = Uid {2},
                  .fmin = 0.0,
                  .fmax = 12.0,
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .direction = 1,
                  .junction = Uid {1},
                  // scenario x stage x block: dry 0 / 0, wet 0 / 14.
                  .discharge = Vec3D {{{0.0}, {0.0}}, {{0.0}, {14.0}}},
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv1",
                  .junction = Uid {1},
                  .capacity = 10.0,
                  .emin = 0.0,
                  .emax = 10.0,
                  .eini = 10.0,
                  .fmin = -500.0,
                  .fmax = +500.0,
                  .flow_conversion_rate = 1.0,
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "tur1",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
          },
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  options.lp_matrix_options.solver_name = solver;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

struct WetCapRun
{
  std::vector<SDDPIterationResult> results;
  ApertureSummary summary {};
  double max_lb {};
};

auto run_wet_cap(const std::string& solver,
                 int after_drops,
                 ApertureDropWeighting weighting,
                 std::optional<double> alpha_min = std::nullopt,
                 ApertureFcutCellCut cell_cut = default_aperture_fcut_cell_cut)
    -> WetCapRun
{
  auto planning = make_wet_cap_planning(solver);
  planning.options.sddp_options.alpha_min = alpha_min;
  // The floor of the dropped mass is exactly the declared alpha_min
  // (opt-in: here every aperture's cost-to-go is >= 0) and never the
  // `alpha_floor_mode = auto` proof, so "without alpha_min" has none.
  planning.options.sddp_options.aperture_drop_floor_alpha_min =
      alpha_min.has_value();
  planning.options.sddp_options.alpha_floor_mode = AlphaFloorMode::box_min;
  PlanningLP plp(std::move(planning));
  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 8;
  sddp_opts.convergence_tol = 1e-6;
  sddp_opts.enable_api = false;
  sddp_opts.apertures = std::nullopt;  // per-phase aperture lists
  sddp_opts.aperture_infeasibility = ApertureInfeasibilityMode::feasibility_cut;
  sddp_opts.aperture_fcut_after_drops = after_drops;
  sddp_opts.aperture_drop_weighting = weighting;
  // Pinned to the pre-1.4 `aperture_failure_value` (the default is now
  // `wettest`): these fixtures assert the drop accounting.
  sddp_opts.aperture_failure_value = ApertureFailureValue::drop_weighting;
  sddp_opts.aperture_fcut_cell_cut = cell_cut;
  SDDPMethod sddp(plp, sddp_opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  WetCapRun run {
      .results = std::move(*results),
      .summary = sddp.aperture_drop_tracker().summary(),
  };
  for (const auto& r : run.results) {
    run.max_lb = std::max(run.max_lb, r.lower_bound);
    MESSAGE("after_drops=",
            after_drops,
            " weighting=",
            std::string {enum_name(weighting)},
            " i",
            static_cast<int>(r.iteration_index),
            " lb=",
            r.lower_bound,
            " ub=",
            r.upper_bound,
            " dropped=",
            r.apertures_dropped,
            " fcuts=",
            r.aperture_fcuts,
            " converged=",
            r.converged);
  }
  return run;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP aperture drop weighting - wet cap counterexample, LB vs optimum")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  constexpr double tol = 1e-6;

  SUBCASE("new defaults: feasibility cut at the first infeasibility")
  {
    const auto run = run_wet_cap(solver,
                                 default_aperture_fcut_after_drops,
                                 default_aperture_drop_weighting);
    CHECK(run.summary.fcuts > 0);
    CHECK(run.summary.dropped() == 0);
    CHECK(run.summary.renormalised_cuts == 0);
    CHECK(run.results.front().aperture_fcuts > 0);
    CHECK(run.max_lb <= wet_cap_optimum + tol);
    // The policy reaches the optimum: u1 = 2 plus Q(8) = 210.
    CHECK(run.results.back().lower_bound
          == doctest::Approx(wet_cap_optimum).epsilon(1e-6));
  }

  SUBCASE("old settings (after_drops = 2, renormalise): LB > optimum")
  {
    const gtopt::test::LogCapture logs {1U << 18U};
    const auto run = run_wet_cap(
        solver, /*after_drops=*/2, ApertureDropWeighting::renormalise);
    CHECK(run.summary.renormalised_cuts == 2);  // the two soft drops
    CHECK(run.summary.fcuts > 0);
    // alpha >= 1200 - 99x at x = 8 (408), plus u1 = 2.
    CHECK(run.max_lb > wet_cap_optimum + 1.0);
    CHECK(run.results.back().lower_bound == doctest::Approx(410.0));
    CHECK(logs.contains("renormalised (possibly invalid) expected cut"));
    // An LB built on renormalised cuts proves nothing: never converged.
    for (const auto& r : run.results) {
      CHECK_FALSE(r.converged);
    }
  }

  SUBCASE("soft window + lower_bound with alpha_min = 0: valid LB")
  {
    const auto run = run_wet_cap(solver,
                                 /*after_drops=*/2,
                                 ApertureDropWeighting::lower_bound,
                                 /*alpha_min=*/0.0);
    // The two soft drops, plus the cell whose aperture gets its
    // feasibility cut at the third infeasibility: with
    // `aperture_fcut_cell_cut = lower_bound` (default) it installs the
    // probability-preserving cut next to it.
    CHECK(run.summary.lb_cuts == 3);
    CHECK(run.summary.renormalised_cuts == 0);
    CHECK(run.max_lb <= wet_cap_optimum + tol);
    CHECK(run.results.back().lower_bound
          == doctest::Approx(wet_cap_optimum).epsilon(1e-6));
  }

  SUBCASE("soft window + lower_bound, aperture_fcut_cell_cut = skip")
  {
    const auto run = run_wet_cap(solver,
                                 /*after_drops=*/2,
                                 ApertureDropWeighting::lower_bound,
                                 /*alpha_min=*/0.0,
                                 ApertureFcutCellCut::skip);
    CHECK(run.summary.lb_cuts == 2);  // the two soft drops only
    CHECK(run.summary.renormalised_cuts == 0);
    CHECK(run.max_lb <= wet_cap_optimum + tol);
  }

  SUBCASE("soft window + lower_bound without alpha_min: cut skipped")
  {
    const auto run = run_wet_cap(
        solver, /*after_drops=*/2, ApertureDropWeighting::lower_bound);
    CHECK(run.summary.lb_cuts == 0);
    CHECK(run.summary.skipped_cuts == 2);
    CHECK(run.summary.renormalised_cuts == 0);
    CHECK(run.max_lb <= wet_cap_optimum + tol);
  }

  SUBCASE("soft window + skip_cut: no optimality cut while dropped")
  {
    const auto run =
        run_wet_cap(solver, /*after_drops=*/2, ApertureDropWeighting::skip_cut);
    CHECK(run.summary.skipped_cuts == 2);
    CHECK(run.summary.lb_cuts == 0);
    CHECK(run.summary.renormalised_cuts == 0);
    // No cut on alpha during the two dropped iterations: the LB stays at
    // the myopic phase-1 cost (0) until the feasibility cut lands.
    REQUIRE(run.results.size() >= 2);
    CHECK(run.results[0].lower_bound == doctest::Approx(0.0));
    CHECK(run.results[1].lower_bound == doctest::Approx(0.0));
    CHECK(run.max_lb <= wet_cap_optimum + tol);
  }
}
