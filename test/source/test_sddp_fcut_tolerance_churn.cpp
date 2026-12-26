// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_fcut_tolerance_churn.cpp
 * @brief     multi_cut forward fcuts: a re-emitted bound that the trial
 *            violates only by the solver tolerance must not hide the
 *            substitutable requirement (CL-PE Atarjea, 2026-12-08)
 * @date      2026-12-08
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Production 2026-12-08 (CL-PE SDDP, `elastic_mode = multi_cut`,
 * hydrology 1993, hard 20 m3/s Atarjea rule in July): scene s4 looped
 * "p7 infeasible -> elastic -> fcut on p6 -> backtrack" 514 times with
 * the SAME two rows (Yuracmayo >= 9.7943 hm3, Cullicoch >= 0.1875 hm3).
 *  - p7 needs ~17.2 hm3 more in Eulalia2 OR Eulalia14 (substitutable):
 *    `multi_cut_projection` correctly drops that per-state bound.
 *  - Yuracmayo has a genuine own bound, installed at the first event.
 *    p6's forward solve (barrier, crossover none) keeps it only to the
 *    solver tolerance: 1.6e-5 hm3 short.  The elastic clone of p7 moves
 *    Yuracmayo by that residual, so its bound is RE-EMITTED, identical.
 *  - The duplicate cuts the trial off by more than
 *    `fcut_no_progress_tol` (1e-7 relative), so it counts as progress:
 *    `mc_added > 0` suppresses the aggregated fallback that carries the
 *    substitutable requirement, and the no-progress escalation never
 *    fires.  p6 re-solves to the same point: the loop never ends.
 *
 * Fixture (3 phases x 4 one-hour blocks, single bus):
 *  - reservoir Y (emax 100, eini 20, inflow 5/block) must release
 *    `y_out`/block in phase 3 at its own junction: Y alone, so p3 needs
 *    Y >= 4·y_out − 20 at its start — a genuine per-state bound;
 *  - reservoirs A, B (emax 100, eini 20, inflow 5/block) feed junction
 *    C, which must release 30/block in phase 3: A + B >= 80 at the start
 *    of p3, either can supply part — the projection drops both bounds;
 *  - hydro is cheaper than thermal, so the myopic first forward pass
 *    drains every reservoir in p1-p2.
 *
 * The forward solves of the reproduction use a loose primal
 * feasibility tolerance (`forward_solver_options.feasible_eps`) on a
 * barrier without crossover: the trial then sits a tolerance short of
 * the installed Y bound, as in production.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto phase3_only(double v) -> STBRealFieldSched
{
  return STBRealFieldSched {
      std::vector<std::vector<std::vector<double>>> {
          {
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  v,
                  v,
                  v,
                  v,
              },
          },
      },
  };
}

/// Y (own requirement) + A, B (substitutable requirement), see file doc.
auto make_atarjea_planning(std::string_view cost_model = "energy",
                           double y_out = 15.0) -> Planning
{
  constexpr int num_phases = 3;
  constexpr int blocks_per_phase = 4;
  constexpr int total_blocks = num_phases * blocks_per_phase;

  Simulation simulation = {
      .block_array =
          make_uniform_blocks(static_cast<std::size_t>(total_blocks), 1.0),
      .stage_array =
          make_uniform_stages(static_cast<std::size_t>(num_phases),
                              static_cast<std::size_t>(blocks_per_phase)),
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
      .phase_array =
          make_single_stage_phases(static_cast<std::size_t>(num_phases)),
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  options.model_options.elastic_cost_model = OptName {std::string {cost_model}};

  // Energy factors differ per reservoir (as Yuracmayo / Eulalia2 /
  // Eulalia14 do), and the small pond P is almost worthless per hm3.
  auto reservoir = [](Uid uid,
                      std::string name,
                      Uid junction,
                      double factor,
                      double emax = 100.0,
                      double eini = 20.0)
  {
    return Reservoir {
        .uid = uid,
        .name = std::move(name),
        .junction = junction,
        .capacity = emax,
        .emin = 0.0,
        .emax = emax,
        .eini = eini,
        .energy_equivalent_factor = factor,
        .fmin = -1000.0,
        .fmax = +1000.0,
        .flow_conversion_rate = 1.0,
    };
  };
  auto generator = [](Uid uid, std::string name, double gcost)
  {
    return Generator {
        .uid = uid,
        .name = std::move(name),
        .bus = Uid {1},
        .gcost = gcost,
        .capacity = (gcost > 10.0) ? 500.0 : 100.0,
    };
  };
  auto waterway = [](Uid uid, std::string name, Uid ja, Uid jb)
  {
    return Waterway {
        .uid = uid,
        .name = std::move(name),
        .junction_a = ja,
        .junction_b = jb,
        .fmin = 0.0,
        .fmax = 100.0,
    };
  };
  auto turbine = [](Uid uid, std::string name, Uid ww, Uid gen)
  {
    return Turbine {
        .uid = uid,
        .name = std::move(name),
        .waterway = ww,
        .generator = gen,
        .production_factor = 1.0,
    };
  };
  auto inflow = [](Uid uid, std::string name, Uid junction)
  {
    return Flow {
        .uid = uid,
        .name = std::move(name),
        .direction = 1,
        .junction = junction,
        .discharge = 5.0,
    };
  };

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "sddp_atarjea_tolerance_churn",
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
                          .name = "load1",
                          .bus = Uid {1},
                          .capacity = 120.0,
                      },
                  },
              .generator_array =
                  {
                      generator(Uid {1}, "hydro_y", 1.0),
                      generator(Uid {2}, "hydro_a", 1.0),
                      generator(Uid {3}, "hydro_b", 1.0),
                      generator(Uid {4}, "thermal", 100.0),
                  },
              .junction_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "j_y",
                      },
                      {
                          .uid = Uid {2},
                          .name = "j_a",
                      },
                      {
                          .uid = Uid {3},
                          .name = "j_b",
                      },
                      {
                          .uid = Uid {4},
                          .name = "j_c",
                          .drain = true,
                      },
                      {
                          .uid = Uid {5},
                          .name = "j_sea",
                          .drain = true,
                      },
                      {
                          .uid = Uid {6},
                          .name = "j_pond",
                      },
                  },
              .waterway_array =
                  {
                      waterway(Uid {1}, "ww_y", Uid {1}, Uid {5}),
                      waterway(Uid {2}, "ww_a", Uid {2}, Uid {4}),
                      waterway(Uid {3}, "ww_b", Uid {3}, Uid {6}),
                      waterway(Uid {4}, "ww_pond", Uid {6}, Uid {4}),
                  },
              .flow_array =
                  {
                      inflow(Uid {1}, "inflow_y", Uid {1}),
                      inflow(Uid {2}, "inflow_a", Uid {2}),
                      inflow(Uid {3}, "inflow_b", Uid {3}),
                      {
                          .uid = Uid {4},
                          .name = "mandatory_y",
                          .direction = -1,
                          .junction = Uid {1},
                          .discharge = phase3_only(y_out),
                      },
                      {
                          .uid = Uid {5},
                          .name = "mandatory_c",
                          .direction = -1,
                          .junction = Uid {4},
                          .discharge = phase3_only(30.0),
                      },
                  },
              .reservoir_array =
                  {
                      reservoir(Uid {1}, "rsv_y", Uid {1}, 5.0),
                      reservoir(Uid {2}, "rsv_a", Uid {2}, 1.0),
                      reservoir(Uid {3}, "rsv_b", Uid {3}, 3.0),
                      reservoir(Uid {4}, "pond_p", Uid {6}, 0.01, 5.0, 0.0),
                  },
              .turbine_array =
                  {
                      turbine(Uid {1}, "tur_y", Uid {1}, Uid {1}),
                      turbine(Uid {2}, "tur_a", Uid {2}, Uid {2}),
                      turbine(Uid {3}, "tur_b", Uid {3}, Uid {3}),
                  },
          },
  };
}

auto make_churn_options(double forward_feas_eps, bool skip_implied)
    -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.fcut_skip_implied = skip_implied;
  opts.max_iterations = 1;
  opts.elastic_filter_mode = ElasticFilterMode::multi_cut;
  opts.multi_cut_threshold = -1;
  opts.forward_max_attempts = 200;
  opts.forward_fail_stop = false;  // PLP-style backtracking
  opts.forward_no_progress_stop = true;
  opts.enable_api = false;
  if (forward_feas_eps > 0.0) {
    opts.forward_solver_options = SolverOptions {
        .algorithm = LPAlgo::barrier,
        .feasible_eps = forward_feas_eps,
        .barrier_eps = forward_feas_eps,
        .crossover = CrossoverMode::none,
    };
  }
  return opts;
}

[[nodiscard]] auto count_messages(const gtopt::test::LogCapture& logs,
                                  std::string_view needle) -> int
{
  return static_cast<int>(std::ranges::count_if(
      logs.messages(), [needle](const auto& m) { return m.contains(needle); }));
}

}  // namespace

namespace
{

/// One elastic slack price of the sweep: the `elastic_cost_model` and
/// the energy share α of `sddp_options.elastic_energy_alpha`.
struct Pricing
{
  std::string_view model;
  double alpha;
  std::string_view label;
  std::optional<double> base {};  ///< unset = mean energy weight
};

constexpr std::array k_pricings {
    Pricing {
        .model = "penalty",
        .alpha = 1.0,
        .label = "uniform (penalty model)",
    },
    Pricing {
        .model = "energy",
        .alpha = 0.0,
        .label = "a=0",
    },
    Pricing {
        .model = "energy",
        .alpha = 0.0,
        .label = "a=0 base=1",
        .base = 1.0,
    },
    Pricing {
        .model = "energy",
        .alpha = 1e-4,
        .label = "a=1e-4",
    },
    Pricing {
        .model = "energy",
        .alpha = 1e-3,
        .label = "a=1e-3",
    },
    Pricing {
        .model = "energy",
        .alpha = 1e-2,
        .label = "a=1e-2",
    },
    Pricing {
        .model = "energy",
        .alpha = 1e-1,
        .label = "a=1e-1",
    },
    Pricing {
        .model = "energy",
        .alpha = 1.0,
        .label = "a=1 (energy)",
    },
};

struct ChurnRun
{
  int backtracks {0};
  int fallbacks {0};
  bool feasible {false};
};

auto run_atarjea(const Pricing& pricing,
                 double feas_eps,
                 bool skip_implied,
                 ElasticFilterMode mode) -> ChurnRun
{
  PlanningLP plp(make_atarjea_planning(pricing.model));
  auto opts = make_churn_options(feas_eps, skip_implied);
  opts.elastic_filter_mode = mode;
  opts.elastic_energy_alpha = pricing.alpha;
  opts.elastic_base_cost = pricing.base;
  gtopt::test::LogCapture logs(16384);
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  ChurnRun run {
      .backtracks = count_messages(logs, "backtrack→p"),
      .fallbacks = count_messages(logs, "falling back to aggregated"),
  };
  run.feasible = results.has_value() && !results->empty()
      && std::ranges::count(results->front().scene_feasible, uint8_t {1})
          == std::ssize(results->front().scene_feasible);
  return run;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP fcut - Atarjea shape: own bound + substitutable requirement")
{
  for (const auto mode : {ElasticFilterMode::multi_cut,
                          ElasticFilterMode::single_cut,
                          ElasticFilterMode::elastic_recursive})
  {
    for (const bool skip_implied : {false, true}) {
      for (const auto& pricing : k_pricings) {
        for (const double feas_eps : {0.0, 1e-4}) {
          CAPTURE(mode);
          CAPTURE(skip_implied);
          CAPTURE(pricing.label);
          CAPTURE(feas_eps);
          const auto run = run_atarjea(pricing, feas_eps, skip_implied, mode);
          MESSAGE("mode=" << enum_name(mode) << " skip_implied=" << skip_implied
                          << " pricing=" << pricing.label << " feas_eps="
                          << feas_eps << " backtracks=" << run.backtracks
                          << " fallbacks=" << run.fallbacks
                          << " feasible=" << run.feasible);
          // Hard checks on multi_cut, the mode this fix targets (and
          // the CL-PE one).  single_cut / elastic_recursive are swept
          // for the numbers only: they lose the scene on some prices
          // with skip_implied on AND off (a pre-existing gap, e.g.
          // elastic_recursive under the pure energy price: the pond's
          // weight 0.01 shrinks the p3 repair to V = 1e-3 and the
          // cut no longer cuts off the p2 trial).
          const bool checked = mode == ElasticFilterMode::multi_cut;
          if (skip_implied && checked) {
            CHECK(run.backtracks <= 20);
            CHECK(run.feasible);
          }
        }
      }
    }
  }
}

TEST_CASE("fcut_row_implied - an installed row already implies the new one")
{
  const std::vector<std::pair<ColIndex, double>> inst = {
      {ColIndex {3}, 2.0},
      {ColIndex {5}, 1.0},
  };
  auto row = [](double a3, double a5, double lowb)
  {
    SparseRow r;
    r[ColIndex {3}] = a3;
    r[ColIndex {5}] = a5;
    r.lowb = lowb;
    r.uppb = LinearProblem::DblMax;
    return r;
  };

  SUBCASE("the identical row")
  {
    CHECK(fcut_row_implied(row(2.0, 1.0, 10.0), inst, 10.0));
  }
  SUBCASE("a positive multiple with a weaker or equal side")
  {
    CHECK(fcut_row_implied(row(4.0, 2.0, 20.0), inst, 10.0));
    CHECK(fcut_row_implied(row(4.0, 2.0, 15.0), inst, 10.0));
  }
  SUBCASE("a noise-sized tighter side is still implied")
  {
    CHECK(fcut_row_implied(row(2.0, 1.0, 10.0 + 1e-7), inst, 10.0));
  }
  SUBCASE("a really tighter side is new information")
  {
    CHECK_FALSE(fcut_row_implied(row(2.0, 1.0, 10.01), inst, 10.0));
  }
  SUBCASE("another direction is new information")
  {
    CHECK_FALSE(fcut_row_implied(row(2.0, 1.5, 10.0), inst, 10.0));
    CHECK_FALSE(fcut_row_implied(row(-2.0, -1.0, -10.0), inst, 10.0));
  }
  SUBCASE("other columns are new information")
  {
    SparseRow r = row(2.0, 1.0, 10.0);
    r[ColIndex {7}] = 1.0;
    CHECK_FALSE(fcut_row_implied(r, inst, 10.0));
    SparseRow one;
    one[ColIndex {3}] = 2.0;
    one.lowb = 1.0;
    one.uppb = LinearProblem::DblMax;
    CHECK_FALSE(fcut_row_implied(one, inst, 10.0));
  }
  SUBCASE("a row with a finite upper side is never implied")
  {
    SparseRow r = row(2.0, 1.0, 10.0);
    r.uppb = 50.0;
    CHECK_FALSE(fcut_row_implied(r, inst, 10.0));
  }
  SUBCASE("an empty row is never implied")
  {
    CHECK_FALSE(fcut_row_implied(SparseRow {}, {}, 0.0));
  }
}

namespace
{

/// Three pinned states A, B, P (trial 0, box [0, 100], [0, 100], [0, 5])
/// under `xA + xB + xP >= 80`: all three can deliver to the floor, P is
/// the almost worthless pond.  Energy weights wA = 1, wB = 3, wP = 0.01.
struct ThreeSupplierElastic
{
  std::vector<double> slack_costs;  ///< sdn cost per link (raw clone)
  std::vector<double> sup_costs;  ///< sup cost per link (raw clone)
  std::vector<double> moves;  ///< sdn − sup per link (LP units)
  std::vector<double> activations;  ///< sdn + sup per link (LP units)
  std::vector<double> duals;  ///< −row dual of each fixing row
  double objective {0.0};  ///< Phase-1 optimum V
};

/// Three suppliers x_i in [0, 1000] of one floor row Σ x_i >= floor,
/// (@p floor_rhs) each fixed at the trial 0 by a state link with box [0,
/// upps_i] and energy weight @p weights_i (elastic_cost = w·7, ref 7 when
/// @p energy; the penalty model otherwise).
auto supplier_elastic(std::array<double, 3> weights,
                      bool energy,
                      double alpha,
                      double base = 1.0,
                      double floor_rhs = 80.0) -> ThreeSupplierElastic
{
  LinearInterface li;
  std::vector<ColIndex> cols;
  cols.reserve(3);
  for (int i = 0; i < 3; ++i) {
    cols.push_back(li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 1000.0,
    }));
  }
  SparseRow floor_row;
  for (const auto c : cols) {
    floor_row[c] = 1.0;
  }
  floor_row.lowb = floor_rhs;
  floor_row.uppb = LinearProblem::DblMax;
  (void)li.add_row(floor_row);
  for (const auto c : cols) {
    li.set_col(c, 0.0);
  }
  const std::array upps = {100.0, 100.0, 5.0};
  std::vector<StateVarLink> links;
  links.reserve(3);
  for (std::size_t i = 0; i < 3; ++i) {
    links.push_back(StateVarLink {
        .source_col = ColIndex {static_cast<int>(10 + i)},
        .dependent_col = cols[i],
        .target_phase_index = PhaseIndex {1},
        .trial_value = 0.0,
        .source_low = 0.0,
        .source_upp = upps[i],
        .elastic_cost = energy ? weights[i] * 7.0 : 0.0,
        .elastic_cost_ref = energy ? 7.0 : 0.0,
    });
  }
  ElasticCostPolicy policy;
  policy.energy_alpha = alpha;
  policy.base_cost = base;
  auto el = elastic_filter_solve(li, links, 1.0, SolverOptions {}, policy);
  if (!el.has_value()) {
    FAIL("elastic_filter_solve returned no result");
    return {};
  }
  auto& res = *el;
  REQUIRE(res.solved);
  ThreeSupplierElastic out;
  out.objective = res.clone.get_obj_value();
  const auto costs = res.clone.get_obj_coeff();
  const auto sol = res.clone.get_col_sol_raw();
  const auto duals = res.clone.get_row_dual();
  for (const auto& info : res.link_infos) {
    REQUIRE(info.relaxed);
    out.slack_costs.push_back(costs[info.sdn_col]);
    out.sup_costs.push_back(costs[info.sup_col]);
    out.moves.push_back(sol[info.sdn_col] - sol[info.sup_col]);
    out.activations.push_back(sol[info.sdn_col] + sol[info.sup_col]);
    out.duals.push_back(-duals[info.fixing_row]);
  }
  return out;
}

auto three_supplier_elastic(bool energy, double alpha, double base = 1.0)
    -> ThreeSupplierElastic
{
  return supplier_elastic({1.0, 3.0, 0.01}, energy, alpha, base);
}

}  // namespace

TEST_CASE("elastic_energy_alpha - the endpoints are bit-identical")
{
  auto same = [](const ThreeSupplierElastic& a, const ThreeSupplierElastic& b)
  {
    REQUIRE(a.slack_costs.size() == b.slack_costs.size());
    for (std::size_t i = 0; i < a.slack_costs.size(); ++i) {
      CHECK(a.slack_costs[i] == b.slack_costs[i]);  // bitwise
      CHECK(a.moves[i] == b.moves[i]);
      CHECK(a.duals[i] == b.duals[i]);
    }
  };
  SUBCASE("alpha 0 = the uniform price (penalty model, base 1)")
  {
    same(three_supplier_elastic(/*energy=*/false, 1.0),
         three_supplier_elastic(/*energy=*/true, 0.0));
  }
  SUBCASE("alpha 1 = the pure energy price, whatever the base")
  {
    same(three_supplier_elastic(/*energy=*/true, 1.0, 1.0),
         three_supplier_elastic(/*energy=*/true, 1.0, 7.3));
    const auto r = three_supplier_elastic(/*energy=*/true, 1.0, 7.3);
    // w = elastic_cost / elastic_cost_ref, to the last ulp.
    CHECK(r.slack_costs[0] == doctest::Approx(1.0).epsilon(1e-15));
    CHECK(r.slack_costs[1] == doctest::Approx(3.0).epsilon(1e-15));
    CHECK(r.slack_costs[2] == doctest::Approx(0.01).epsilon(1e-15));
  }
  SUBCASE("alpha 0 with another base: base on every state")
  {
    const auto r = three_supplier_elastic(/*energy=*/true, 0.0, 2.5);
    for (const double c : r.slack_costs) {
      CHECK(c == 2.5);
    }
  }
}

TEST_CASE(  // NOLINT
    "elastic_energy_alpha - every deliverable state is priced in the cut")
{
  for (const double alpha : {0.0, 1e-4, 1e-3, 1e-2, 1e-1, 1.0}) {
    CAPTURE(alpha);
    const auto r = three_supplier_elastic(/*energy=*/true, alpha);
    MESSAGE("alpha=" << alpha << ": cost " << r.slack_costs[0] << " "
                     << r.slack_costs[1] << " " << r.slack_costs[2] << "  move "
                     << r.moves[0] << " " << r.moves[1] << " " << r.moves[2]
                     << "  dual " << r.duals[0] << " " << r.duals[1] << " "
                     << r.duals[2]);
    // The repair closes the 80 gap.
    CHECK(r.moves[0] + r.moves[1] + r.moves[2] == doctest::Approx(80.0));
    // Every state that can deliver to the floor carries a positive
    // aggregated-cut coefficient (the fixing-row dual).
    for (const double d : r.duals) {
      CHECK(d > 0.0);
    }
    if (alpha > 0.0) {
      // Ranked by energy: the pond (w 0.01) to its box, then A (w 1),
      // never B (w 3).
      CHECK(r.moves[2] == doctest::Approx(5.0));
      CHECK(r.moves[0] == doctest::Approx(75.0));
      CHECK(r.moves[1] == doctest::Approx(0.0));
    }
  }
}

TEST_CASE(  // NOLINT
    "elastic_energy_alpha - negative and zero energy costs stay positive")
{
  // A: negative energy factor (w = -2), B: zero factor, P: w = 3.
  constexpr std::array weights = {-2.0, 0.0, 3.0};
  // Default base: the mean of |w| over the non-zero costs = 2.5.
  constexpr double base = 2.5;
  for (const double alpha : {0.0, 1e-3, 1e-1, 1.0}) {
    CAPTURE(alpha);
    SUBCASE("infeasible trial: every slack strictly positive")
    {
      const auto r = supplier_elastic(weights, /*energy=*/true, alpha, base);
      for (std::size_t i = 0; i < 3; ++i) {
        CHECK(r.slack_costs[i] > 0.0);
        CHECK(r.sup_costs[i] > 0.0);
      }
      // |w| and the floor: at alpha 1 the costs are 2, 0.0025, 3.
      if (alpha == 1.0) {
        CHECK(r.slack_costs[0] == doctest::Approx(2.0));
        CHECK(r.slack_costs[1] == doctest::Approx(k_elastic_cost_floor * base));
        CHECK(r.slack_costs[2] == doctest::Approx(3.0));
      }
      CHECK(r.moves[0] + r.moves[1] + r.moves[2] == doctest::Approx(80.0));
      CHECK(r.objective > 0.0);
    }
    SUBCASE("feasible trial: no fictitious volume")
    {
      // The floor is already met at the trial: a negative price would
      // let the repair profit from moving a state; with |w| and the
      // floor every slack stays at zero and V = 0.
      const auto r =
          supplier_elastic(weights, /*energy=*/true, alpha, base, 0.0);
      for (const double a : r.activations) {
        CHECK(a == doctest::Approx(0.0));
      }
      CHECK(r.objective == doctest::Approx(0.0));
    }
  }
  SUBCASE("mean_elastic_energy_weight uses absolute values")
  {
    std::vector<StateVarLink> links(3);
    for (std::size_t i = 0; i < 3; ++i) {
      links[i].elastic_cost = weights[i] * 7.0;
      links[i].elastic_cost_ref = 7.0;
    }
    CHECK(mean_elastic_energy_weight(links) == doctest::Approx(2.5));
  }
}
