// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Nested (stage-wise) mean-CVaR of the SDDP backward pass
// (`model_options.risk_measure = "cvar"` under method sddp; experimental).
//
// Hand-solved 2-phase hydro toy used by the SDDP cases below (state x =
// reservoir volume after phase 1; every LP in $):
//   phase 1: demand 4, free hydro (x = 10 − u1, u1 <= 4) or thermal at
//            30 $/MWh  →  first-stage cost 30·(x − 6), x ∈ [6, 10];
//   phase 2: demand 12, free hydro (turbine cap 12) or thermal at
//            100 $/MWh; four equiprobable apertures with inflow
//            I = 0 / 3 / 5 / 8  →  Q_a(x) = 100·max(0, 12 − x − I_a).
// Risk-neutral: f(x) = 30(x − 6) + E Q(x), slopes −45 / −20 / +5 on
// [6,7] / [7,9] / [9,10]  →  x* = 9, f* = 90 + 75 = 165.
// Mean-CVaR α = 0.5, λ = 0.5: ρ(Q(10)) = 0.5·50 + 0.5·100 = 75 and the
// slope on [9, 10] is 30 − 0.5·25 − 0.5·50 = −7.5  →  x* = 10,
// f* = 120 + 75 = 195 (stores more water, pays more first-stage cost).
// λ = 1, α = 0: CVaR_0 = E  →  165.  λ = 1, α = 0.99: the worst case
// (I = 0)  →  30(x − 6) + 100(12 − x) at x = 10 = 320.

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_nested_cvar.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/solver_status_document.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace sddp_nested_cvar_test
{

namespace
{

constexpr std::array<double, 4> ncv_inflow {0.0, 3.0, 5.0, 8.0};
constexpr std::array<double, 4> ncv_prob {0.25, 0.25, 0.25, 0.25};

/// Q_a(x) of the toy (see the file header).
[[nodiscard]] double toy_q(double x, double inflow)
{
  return 100.0 * std::max(0.0, 12.0 - x - inflow);
}

/// ρ-total cost of the toy at state x.
[[nodiscard]] double toy_total(double x, double alpha, double weight)
{
  std::array<double, 4> q {};
  for (std::size_t a = 0; a < q.size(); ++a) {
    q[a] = toy_q(x, ncv_inflow[a]);
  }
  return (30.0 * (x - 6.0)) + nested_cvar_value(q, ncv_prob, alpha, weight);
}

/// Brute force of the toy: min over x ∈ [6, 10] on a 0.001 grid (the
/// breakpoints 7, 9 and the box ends are grid points).
[[nodiscard]] double toy_optimum(double alpha, double weight)
{
  double best = toy_total(6.0, alpha, weight);
  for (int i = 1; i <= 4000; ++i) {
    best = std::min(best, toy_total(6.0 + (0.001 * i), alpha, weight));
  }
  return best;
}

/// Cut row α − g x ≥ Q(x̂) − g x̂ of the aperture with inflow @p inflow at
/// the trial @p x_hat (α = col 0, x = col 1).
[[nodiscard]] SparseRow toy_cut(double x_hat, double inflow)
{
  const double g = (x_hat + inflow < 12.0) ? -100.0 : 0.0;
  auto c = SparseRow {
      .lowb = toy_q(x_hat, inflow) - (g * x_hat),
      .uppb = LinearProblem::DblMax,
  };
  c[ColIndex {0}] = 1.0;
  c[ColIndex {1}] = -g;
  return c;
}

/// α implied by a cut row at state x.
[[nodiscard]] double toy_cut_at(const SparseRow& c, double x)
{
  const std::array<std::pair<ColIndex, double>, 1> trial {
      std::pair {ColIndex {1}, x},
  };
  return nested_cvar_cut_value(c, ColIndex {0}, trial).value_or(-1e300);
}

/// The 2-phase hydro toy as a gtopt planning (one forward scene: the dry
/// scenario I = 0; phase 2 has the four apertures).
[[nodiscard]] Planning toy_planning(const std::string& solver)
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
              {
                  .uid = Uid {3},
                  .probability_factor = 1.0,
              },
              {
                  .uid = Uid {4},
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
                  .apertures = {Uid {1}, Uid {2}, Uid {3}, Uid {4}},
              },
          },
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
                  .probability_factor = 0.25,
              },
              Aperture {
                  .uid = Uid {2},
                  .source_scenario = Uid {2},
                  .probability_factor = 0.25,
              },
              Aperture {
                  .uid = Uid {3},
                  .source_scenario = Uid {3},
                  .probability_factor = 0.25,
              },
              Aperture {
                  .uid = Uid {4},
                  .source_scenario = Uid {4},
                  .probability_factor = 0.25,
              },
          },
      .probability_rescale = ProbabilityRescaleMode::none,
  };

  System system = {
      .name = "nested_cvar_toy",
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
                  .lmax = Vec2D {{4.0}, {12.0}},
                  .capacity = 12.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro_gen",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 12.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal_p1",
                  .bus = Uid {1},
                  .pmax = Vec2D {{100.0}, {0.0}},
                  .gcost = 30.0,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {3},
                  .name = "thermal_p2",
                  .bus = Uid {1},
                  .pmax = Vec2D {{0.0}, {100.0}},
                  .gcost = 100.0,
                  .capacity = 100.0,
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
                  // scenario x stage x block: no inflow in phase 1,
                  // I = 0 / 3 / 5 / 8 in phase 2.
                  .discharge = Vec3D {{{0.0}, {0.0}},
                                      {{0.0}, {3.0}},
                                      {{0.0}, {5.0}},
                                      {{0.0}, {8.0}}},
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv1",
                  .junction = Uid {1},
                  .capacity = 20.0,
                  .emin = 0.0,
                  .emax = 20.0,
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
  options.sddp_options.alpha_floor_mode = AlphaFloorMode::box_min;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

struct ToyRun
{
  std::vector<SDDPIterationResult> results;
  std::vector<StoredCut> cuts;
  double max_lb {-1e300};
};

/// Run the toy for a fixed 8 iterations (no gap / stationary stop).
[[nodiscard]] ToyRun run_toy(const std::string& solver,
                             RiskMeasure measure,
                             double alpha,
                             double weight)
{
  PlanningLP plp(toy_planning(solver));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 8;
  o.convergence_tol = -1.0;  // no gap stop
  o.stationary_tol = 0.0;  // no stationary stop
  o.enable_api = false;
  o.apertures = std::nullopt;  // per-phase aperture lists
  o.risk_measure = measure;
  o.cvar_alpha = alpha;
  o.cvar_weight = weight;
  SDDPMethod sddp(plp, o);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  ToyRun run {
      .results = std::move(*results),
      .cuts = sddp.stored_cuts(),
  };
  for (const auto& r : run.results) {
    run.max_lb = std::max(run.max_lb, r.lower_bound);
    MESSAGE("measure=",
            std::string {enum_name(measure)},
            " alpha=",
            alpha,
            " weight=",
            weight,
            " i",
            static_cast<int>(r.iteration_index),
            " lb=",
            r.lower_bound,
            " ub=",
            r.upper_bound);
  }
  return run;
}

/// Phase-1 state x of the policy, read off the dry-scene UB
/// 30(x − 6) + 100(12 − x) = 1020 − 70x (strictly decreasing in x).
[[nodiscard]] double toy_state_from_ub(double ub)
{
  return (1020.0 - ub) / 70.0;
}

}  // namespace

// The TEST_CASEs stay inside the namespace: in a unity batch another
// file's global `using namespace` must not make these names ambiguous.

TEST_CASE("nested_cvar_weights - hand-computed, split and ties")  // NOLINT
{
  // p = 0.2 / 0.1 / 0.3 / 0.4, values 4 / 9 / 4 / 1, α = 0.5 (caps
  // p / 0.5 = 0.4 / 0.2 / 0.6 / 0.8).  Order: a1 (9), then the tie
  // a0 = a2 = 4 in input order, then a3.  q: a1 0.2, a0 0.4, a2 the
  // remaining 0.4 of its cap 0.6 (split), a3 0.
  // w = 0.5 p + 0.5 q = 0.3 / 0.15 / 0.35 / 0.2.
  const std::array<double, 4> values {4.0, 9.0, 4.0, 1.0};
  const std::array<double, 4> prob {0.2, 0.1, 0.3, 0.4};
  const auto w = nested_cvar_weights(values, prob, 0.5, 0.5);
  REQUIRE(w.size() == 4);
  CHECK(w[0] == doctest::Approx(0.30));
  CHECK(w[1] == doctest::Approx(0.15));
  CHECK(w[2] == doctest::Approx(0.35));
  CHECK(w[3] == doctest::Approx(0.20));
  CHECK(w[0] + w[1] + w[2] + w[3] == doctest::Approx(1.0));
  // ρ = 0.5 E + 0.5 CVaR = 0.5·3.3 + 0.5·5.0 = 4.15.
  CHECK(nested_cvar_value(values, prob, 0.5, 0.5) == doctest::Approx(4.15));

  SUBCASE("probabilities are normalised over the cell")
  {
    const std::array<double, 4> raw {2.0, 1.0, 3.0, 4.0};
    const auto wn = nested_cvar_weights(values, raw, 0.5, 0.5);
    for (std::size_t a = 0; a < 4; ++a) {
      CHECK(wn[a] == doctest::Approx(w[a]));
    }
  }
  SUBCASE("weight 0 is the expectation, exactly")
  {
    const auto w0 = nested_cvar_weights(values, prob, 0.5, 0.0);
    for (std::size_t a = 0; a < 4; ++a) {
      CHECK(w0[a] == doctest::Approx(prob[a]).epsilon(1e-15));
    }
  }
  SUBCASE("alpha 0: CVaR is the expectation")
  {
    const auto w1 = nested_cvar_weights(values, prob, 0.0, 1.0);
    for (std::size_t a = 0; a < 4; ++a) {
      CHECK(w1[a] == doctest::Approx(prob[a]));
    }
    CHECK(nested_cvar_value(values, prob, 0.0, 1.0) == doctest::Approx(3.3));
  }
  SUBCASE("alpha near 1: the worst case")
  {
    const auto w1 = nested_cvar_weights(values, prob, 0.999, 1.0);
    CHECK(w1[1] == doctest::Approx(1.0));
    CHECK(w1[0] == doctest::Approx(0.0));
    CHECK(w1[2] == doctest::Approx(0.0));
    CHECK(w1[3] == doctest::Approx(0.0));
    CHECK(nested_cvar_value(values, prob, 0.999, 1.0) == doctest::Approx(9.0));
  }
  SUBCASE("ties are broken by position, deterministically")
  {
    // Four equal values, α = 0.5: the first two take the tail.
    const std::array<double, 4> flat {5.0, 5.0, 5.0, 5.0};
    const auto wt = nested_cvar_weights(flat, ncv_prob, 0.5, 1.0);
    CHECK(wt[0] == doctest::Approx(0.5));
    CHECK(wt[1] == doctest::Approx(0.5));
    CHECK(wt[2] == doctest::Approx(0.0));
    CHECK(wt[3] == doctest::Approx(0.0));
  }
  SUBCASE("bad inputs throw")
  {
    CHECK_THROWS_AS((void)nested_cvar_weights(values, prob, 1.0, 0.5),
                    std::invalid_argument);
    CHECK_THROWS_AS((void)nested_cvar_weights(values, prob, 0.5, 1.5),
                    std::invalid_argument);
    const std::array<double, 3> short_prob {0.2, 0.3, 0.5};
    CHECK_THROWS_AS((void)nested_cvar_weights(values, short_prob, 0.5, 0.5),
                    std::invalid_argument);
    const std::array<double, 4> zero {0.0, 0.0, 0.0, 0.0};
    CHECK_THROWS_AS((void)nested_cvar_weights(values, zero, 0.5, 0.5),
                    std::invalid_argument);
  }
}

TEST_CASE("nested_cvar_cut_value - cut row at the trial point")  // NOLINT
{
  // α + 100 x ≥ 1200 at x = 9: α ≥ 300.
  auto c = SparseRow {
      .lowb = 1200.0,
      .uppb = LinearProblem::DblMax,
  };
  c[ColIndex {0}] = 1.0;
  c[ColIndex {1}] = 100.0;
  const std::array<std::pair<ColIndex, double>, 1> trial {
      std::pair {ColIndex {1}, 9.0},
  };
  CHECK(nested_cvar_cut_value(c, ColIndex {0}, trial).value_or(0.0)
        == doctest::Approx(300.0));
  // α coefficient 2: the value is divided by it.
  auto c2 = c;
  c2[ColIndex {0}] = 2.0;
  CHECK(nested_cvar_cut_value(c2, ColIndex {0}, trial).value_or(0.0)
        == doctest::Approx(150.0));
  // A column without a trial value, or no α: empty.
  auto c3 = c;
  c3[ColIndex {7}] = 1.0;
  CHECK_FALSE(nested_cvar_cut_value(c3, ColIndex {0}, trial).has_value());
  CHECK_FALSE(nested_cvar_cut_value(c, ColIndex {5}, trial).has_value());
}

TEST_CASE(  // NOLINT
    "nested_cvar_aperture_cut - valid for rho, tight at the trial")
{
  for (const double x_hat : {6.5, 8.0, 9.5, 10.0}) {
    std::vector<SparseRow> cuts;
    cuts.reserve(ncv_inflow.size());
    for (const double inflow : ncv_inflow) {
      cuts.push_back(toy_cut(x_hat, inflow));
    }
    const std::array<std::pair<ColIndex, double>, 1> trial {
        std::pair {ColIndex {1}, x_hat},
    };
    for (const auto& [alpha, weight] : {std::pair {0.5, 0.5},
                                        std::pair {0.0, 1.0},
                                        std::pair {0.75, 1.0},
                                        std::pair {0.99, 0.3}})
    {
      CAPTURE(x_hat);
      CAPTURE(alpha);
      CAPTURE(weight);
      const auto rcut = nested_cvar_aperture_cut(
          cuts,
          ncv_prob,
          ColIndex {0},
          trial,
          NestedCvarSpec {.alpha = alpha, .weight = weight});
      REQUIRE(rcut.has_value());
      // Tight at x̂ ...
      const auto rho_at = [&](double x)
      {
        std::array<double, 4> q {};
        for (std::size_t a = 0; a < 4; ++a) {
          q[a] = toy_q(x, ncv_inflow[a]);
        }
        return nested_cvar_value(q, ncv_prob, alpha, weight);
      };
      CHECK(toy_cut_at(rcut.value_or(SparseRow {}), x_hat)
            == doctest::Approx(rho_at(x_hat)));
      // ... and below ρ(Q(x)) on the whole state box.
      for (int i = 0; i <= 40; ++i) {
        const double x = 6.0 + (0.1 * i);
        CAPTURE(x);
        CHECK(toy_cut_at(rcut.value_or(SparseRow {}), x) <= rho_at(x) + 1e-9);
      }
    }
    // Weight 0 reproduces the expected cut.
    {
      const auto e = weighted_average_benders_cut(
          cuts, std::vector<double>(ncv_prob.begin(), ncv_prob.end()));
      const auto r0 = nested_cvar_aperture_cut(
          cuts,
          ncv_prob,
          ColIndex {0},
          trial,
          NestedCvarSpec {.alpha = 0.5, .weight = 0.0});
      REQUIRE(r0.has_value());
      CHECK(r0.value_or(SparseRow {}).lowb == doctest::Approx(e.lowb));
      CHECK(r0.value_or(SparseRow {}).get_coeff(ColIndex {1})
            == doctest::Approx(e.get_coeff(ColIndex {1})));
    }
  }
  // A cut that cannot be evaluated at the trial point: no risk cut.
  {
    std::vector<SparseRow> cuts {toy_cut(8.0, 0.0), toy_cut(8.0, 3.0)};
    cuts[1][ColIndex {9}] = 1.0;
    const std::array<std::pair<ColIndex, double>, 1> trial {
        std::pair {ColIndex {1}, 8.0},
    };
    const std::array<double, 2> p {0.5, 0.5};
    CHECK_FALSE(nested_cvar_aperture_cut(
                    cuts, p, ColIndex {0}, trial, NestedCvarSpec {})
                    .has_value());
  }
}

TEST_CASE("nested CVaR toy - brute-force optima")  // NOLINT
{
  CHECK(toy_optimum(0.5, 0.0) == doctest::Approx(165.0));
  CHECK(toy_optimum(0.5, 0.5) == doctest::Approx(195.0));
  CHECK(toy_optimum(0.0, 1.0) == doctest::Approx(165.0));
  CHECK(toy_optimum(0.99, 1.0) == doctest::Approx(320.0));
  CHECK(toy_total(10.0, 0.5, 0.5) == doctest::Approx(195.0));
  CHECK(toy_total(9.0, 0.5, 0.0) == doctest::Approx(165.0));
}

TEST_CASE("SDDP nested CVaR - hydro toy, policy and bounds")  // NOLINT
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  constexpr double tol = 1e-6;

  const auto neutral = run_toy(solver, RiskMeasure::expected, 0.5, 0.5);
  const auto averse = run_toy(solver, RiskMeasure::cvar, 0.5, 0.5);

  SUBCASE("risk-neutral reaches the expected-cost optimum")
  {
    CHECK(neutral.max_lb <= toy_optimum(0.5, 0.0) + tol);
    CHECK(neutral.results.back().lower_bound == doctest::Approx(165.0));
    CHECK(toy_state_from_ub(neutral.results.back().upper_bound)
          == doctest::Approx(9.0));
  }
  SUBCASE("risk-averse: valid LB, the rho optimum, more water stored")
  {
    // Cut validity: no iterate's LB exceeds the brute-force ρ optimum.
    CHECK(averse.max_lb <= toy_optimum(0.5, 0.5) + tol);
    CHECK(averse.results.back().lower_bound == doctest::Approx(195.0));
    CHECK(averse.results.back().lower_bound
          >= neutral.results.back().lower_bound - tol);
    const double x_averse =
        toy_state_from_ub(averse.results.back().upper_bound);
    const double x_neutral =
        toy_state_from_ub(neutral.results.back().upper_bound);
    CHECK(x_averse == doctest::Approx(10.0));
    CHECK(x_averse > x_neutral + 0.5);
    // More first-stage cost: 30(x − 6) = 120 vs 90.
    CHECK(30.0 * (x_averse - 6.0) > (30.0 * (x_neutral - 6.0)) + 1.0);
  }
  SUBCASE("weight 0 under cvar: identical bounds and cuts")
  {
    const auto zero = run_toy(solver, RiskMeasure::cvar, 0.5, 0.0);
    REQUIRE(zero.results.size() == neutral.results.size());
    for (std::size_t k = 0; k < zero.results.size(); ++k) {
      CAPTURE(k);
      CHECK(zero.results[k].lower_bound
            == doctest::Approx(neutral.results[k].lower_bound).epsilon(1e-12));
      CHECK(zero.results[k].upper_bound
            == doctest::Approx(neutral.results[k].upper_bound).epsilon(1e-12));
    }
    REQUIRE(zero.cuts.size() == neutral.cuts.size());
    for (std::size_t k = 0; k < zero.cuts.size(); ++k) {
      CAPTURE(k);
      CHECK(zero.cuts[k].rhs
            == doctest::Approx(neutral.cuts[k].rhs).epsilon(1e-12));
      REQUIRE(zero.cuts[k].coefficients.size()
              == neutral.cuts[k].coefficients.size());
      for (std::size_t j = 0; j < zero.cuts[k].coefficients.size(); ++j) {
        CHECK(zero.cuts[k].coefficients[j].first
              == neutral.cuts[k].coefficients[j].first);
        CHECK(zero.cuts[k].coefficients[j].second
              == doctest::Approx(neutral.cuts[k].coefficients[j].second)
                     .epsilon(1e-12));
      }
    }
  }
}

TEST_CASE("SDDP nested CVaR - alpha limits on the hydro toy")  // NOLINT
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }
  constexpr double tol = 1e-6;

  SUBCASE("weight 1, alpha 0: CVaR_0 is the expectation")
  {
    const auto run = run_toy(solver, RiskMeasure::cvar, 0.0, 1.0);
    CHECK(run.max_lb <= toy_optimum(0.0, 1.0) + tol);
    CHECK(run.results.back().lower_bound == doctest::Approx(165.0));
  }
  SUBCASE("weight 1, alpha 0.99: the worst case")
  {
    const auto run = run_toy(solver, RiskMeasure::cvar, 0.99, 1.0);
    CHECK(run.max_lb <= toy_optimum(0.99, 1.0) + tol);
    CHECK(run.results.back().lower_bound == doctest::Approx(320.0));
  }
}

TEST_CASE("nested CVaR - convergence check ignores the gap")  // NOLINT
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.min_iterations = 1;
  o.stationary_tol = 0.005;
  o.stationary_window = 2;
  o.risk_measure = RiskMeasure::cvar;
  o.cvar_alpha = 0.5;
  o.cvar_weight = 0.5;
  REQUIRE(o.risk_averse());

  SDDPIterationResult ir;
  ir.lower_bound = 195.0;  // risk-adjusted
  ir.upper_bound = 120.0;  // an expected cost below it: no overshoot
  ir.gap = (ir.upper_bound - ir.lower_bound) / ir.upper_bound;
  ir.gap_change = 0.0;
  ir.ub_best_change = 0.0;

  SUBCASE("LB still moving: not converged, whatever UB does")
  {
    ir.lb_change = 0.2;
    const auto c = evaluate_convergence_check(
        ir, IterationIndex {5}, IterationIndex {0}, o, 5, 0);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.gap_ok);
    CHECK(c.risk_averse);
  }
  SUBCASE("LB and best simulated cost stationary: converged")
  {
    ir.lb_change = 0.0;
    const auto c = evaluate_convergence_check(
        ir, IterationIndex {5}, IterationIndex {0}, o, 5, 0);
    CHECK(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::ub_lb);
  }
  SUBCASE("LB flat while the policy still improves: no stop")
  {
    // PSR Brazil GEP (IEEE DataPort cwrk-6412): the risk-adjusted LB sat
    // on its first value for 5 iterations while the simulated expected
    // cost fell 56 % over the window; watching the LB alone stopped the
    // run at iteration 6.  The default `ub_lb` waits for both.
    ir.lb_change = 0.0;
    ir.gap_change = 0.56;
    ir.ub_best_change = 0.56;
    const auto c = evaluate_convergence_check(
        ir, IterationIndex {5}, IterationIndex {0}, o, 5, 0);
    CHECK(c.lb_stalled);
    CHECK_FALSE(c.ub_stalled);
    CHECK_FALSE(c.ub_best_stalled);
    CHECK_FALSE(c.converged());
    CHECK(c.stalled_bound(o.stationary_bound) == StationaryBound::lb);
  }
  SUBCASE("stationary_bound = lb: the LB alone, no gap test")
  {
    auto l = o;
    l.stationary_bound = StationaryBound::lb;
    ir.lb_change = 0.0;
    ir.ub_best_change = 0.56;
    ir.upper_bound = 1000.0;  // +80 % "gap": not a ceiling under cvar
    ir.gap = (ir.upper_bound - ir.lower_bound) / ir.upper_bound;
    const auto c = evaluate_convergence_check(
        ir, IterationIndex {5}, IterationIndex {0}, l, 5, 0);
    CHECK(c.converged());
    CHECK(c.stalled_bound(l.stationary_bound) == StationaryBound::lb);
  }
  SUBCASE("a zero gap never stops a risk-averse run")
  {
    auto g = o;
    g.convergence_mode = ConvergenceMode::gap_only;
    ir.upper_bound = ir.lower_bound;
    ir.gap = 0.0;
    ir.lb_change = 0.0;
    const auto c = evaluate_convergence_check(ir,
                                              IterationIndex {5},
                                              IterationIndex {0},
                                              g,
                                              5,
                                              0,
                                              0,
                                              /*stateless=*/true);
    CHECK_FALSE(c.converged());
    CHECK_FALSE(c.stateless_gap_ok);
  }
  SUBCASE("weight 0 is the risk-neutral rule")
  {
    auto n = o;
    n.cvar_weight = 0.0;
    CHECK_FALSE(n.risk_averse());
    n.convergence_mode = ConvergenceMode::gap_only;
    ir.upper_bound = ir.lower_bound;
    ir.gap = 0.0;
    const auto c = evaluate_convergence_check(
        ir, IterationIndex {5}, IterationIndex {0}, n, 5, 0);
    CHECK(c.gap_ok);
  }
}

TEST_CASE("nested CVaR - solver_status risk_measure block")  // NOLINT
{
  SDDPOptions o = gtopt::test::engine_sddp_options();
  CHECK_FALSE(sddp_status_risk_measure(o).has_value());
  o.risk_measure = RiskMeasure::cvar;
  o.cvar_alpha = 0.9;
  o.cvar_weight = 0.25;
  const auto block = sddp_status_risk_measure(o);
  REQUIRE(block.has_value());
  CHECK(block.value_or(StatusRiskMeasure {}).measure == "cvar");
  CHECK(block.value_or(StatusRiskMeasure {}).alpha == doctest::Approx(0.9));
  CHECK(block.value_or(StatusRiskMeasure {}).lower_bound == "risk_adjusted");
  CHECK(block.value_or(StatusRiskMeasure {}).upper_bound == "expected_cost");

  SDDPIterationResult r;
  r.lower_bound = 195.0;
  r.upper_bound = 120.0;
  r.gap = -0.625;
  const std::vector<SDDPIterationResult> results {r};
  SolverStatusSnapshot snap {
      .iteration_index = IterationIndex {1},
      .gap = -0.625,
      .lower_bound = 195.0,
      .upper_bound = 120.0,
  };
  snap.risk_measure = block;
  const auto doc = build_iteration_status(results, 1.0, snap);
  CHECK_FALSE(doc.gap.has_value());
  REQUIRE(doc.risk_measure.has_value());
  REQUIRE(doc.history.has_value());
  REQUIRE(doc.history.value_or(std::vector<StatusHistoryEntry> {}).size() == 1);
  CHECK_FALSE(doc.history.value_or(std::vector<StatusHistoryEntry> {})
                  .front()
                  .gap.has_value());
  const auto json = solver_status_to_json(doc);
  CHECK(json.contains(R"("risk_measure")"));
  CHECK(json.contains(R"("stationary_or_max_iterations")"));

  // Without the block nothing changes: the gap is written.
  snap.risk_measure.reset();
  const auto plain = build_iteration_status(results, 1.0, snap);
  CHECK(plain.gap.has_value());
  CHECK_FALSE(plain.risk_measure.has_value());
}

TEST_CASE("nested CVaR - options wiring and validation")  // NOLINT
{
  const auto has = [](const ValidationResult& r, std::string_view needle)
  {
    return std::ranges::any_of(
        r.errors, [&](const std::string& e) { return e.contains(needle); });
  };

  SUBCASE("build_sddp_options carries the measure")
  {
    PlanningOptions popts;
    popts.method = MethodType::sddp;
    popts.model_options.risk_measure = "cvar";
    popts.model_options.cvar_alpha = 0.7;
    popts.model_options.cvar_weight = 0.3;
    const PlanningOptionsLP options_lp(std::move(popts));
    auto method = make_planning_method(options_lp, /*num_phases=*/3);
    REQUIRE(method != nullptr);
    const auto* sddp = dynamic_cast<SDDPPlanningMethod*>(method.get());
    REQUIRE(sddp != nullptr);
    const auto& so = sddp->sddp_options();
    CHECK(so.risk_measure == RiskMeasure::cvar);
    CHECK(so.cvar_alpha == doctest::Approx(0.7));
    CHECK(so.cvar_weight == doctest::Approx(0.3));
    CHECK(so.risk_averse());
  }
  SUBCASE("default: expected, not risk-averse")
  {
    PlanningOptions popts;
    popts.method = MethodType::sddp;
    const PlanningOptionsLP options_lp(std::move(popts));
    auto method = make_planning_method(options_lp, /*num_phases=*/3);
    const auto* sddp = dynamic_cast<SDDPPlanningMethod*>(method.get());
    REQUIRE(sddp != nullptr);
    CHECK(sddp->sddp_options().risk_measure == RiskMeasure::expected);
    CHECK_FALSE(sddp->sddp_options().risk_averse());
  }
  SUBCASE("cvar under sddp is accepted")
  {
    Planning planning;
    planning.options.method = MethodType::sddp;
    planning.options.model_options.risk_measure = "cvar";
    CHECK_FALSE(has(validate_planning(planning), "risk_measure"));
    planning.options.method = MethodType::cascade;
    CHECK_FALSE(has(validate_planning(planning), "risk_measure"));
  }
  SUBCASE("trim and index ranking are monolithic only")
  {
    Planning planning;
    planning.options.method = MethodType::sddp;
    planning.options.model_options.risk_measure = "trim";
    planning.options.model_options.risk_rank_by = "index";
    planning.options.model_options.cvar_alpha = 0.5;
    CHECK(has(validate_planning(planning), "nested mean-CVaR"));
    planning.options.model_options.risk_measure = "cvar";
    CHECK(has(validate_planning(planning), "nested mean-CVaR"));
  }
  SUBCASE("use_user_alpha is rejected")
  {
    Planning planning;
    planning.options.method = MethodType::sddp;
    planning.options.model_options.risk_measure = "cvar";
    planning.system.future_cost_array = {
        FutureCost {
            .uid = Uid {1},
            .name = "fcf",
            .use_user_alpha = true,
        },
    };
    CHECK(has(validate_planning(planning), "use_user_alpha"));
  }
  SUBCASE("per-level cascade risk_measure is rejected")
  {
    Planning planning;
    planning.options.method = MethodType::cascade;
    planning.options.cascade_options.model_options.risk_measure = "cvar";
    CHECK(has(validate_planning(planning), "set once"));
  }
}

}  // namespace sddp_nested_cvar_test
