// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_fcut_edge_duals.cpp
 * @brief     `fcut_strip_edge_duals`: box-edge degenerate fixing-row duals
 *            must not enter the elastic feasibility cuts.
 *
 * Regression for the 2026-12-07 XM weekly case (156 phases): the forward
 * pass looped 500 times between p11 and p12.  p12 was short of water in
 * ONE reservoir, but the elastic_recursive cut also priced the 8 other
 * reservoirs parked exactly at emin: their outward slack is fixed at 0
 * and the dependent column sits on the box bound, so every σ in
 * [0, slack price] is optimal and CPLEX / HiGHS return the slack price.
 * p11 satisfied each cut by keeping free water in one of those, and the
 * reservoir that needed it was never raised.
 *
 * Fixture: reservoir A (needs 40 hm3 at the start of the last phase for
 * a mandatory outflow) and reservoir B (scaled column, energy scale 10,
 * parked at its emin 10 hm3), both drained by the first phase.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_monitor.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

#include "dump_room_guard.hpp"
#include "log_capture.hpp"
#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kEdgeFactEps = 1e-8;

/// The target-phase LP of `EdgeFixture` (columns in the order
/// dep_A, vf_A, dep_B, vf_B, dep_C, vf_C).
[[nodiscard]] FlatLinearProblem make_edge_lp(double outflow_a = 40.0)
{
  constexpr double kScale = 10.0;
  LinearProblem lp("fcut_edge_duals");
  const auto add =
      [&lp](double low, double scale, std::string_view name, int uid)
  {
    return lp.add_col(SparseCol {
        .lowb = low,
        .uppb = 100.0,
        .scale = scale,
        .class_name = "Reservoir",
        .variable_name = name,
        .variable_uid = uid,
    });
  };
  const auto da = add(0.0, 1.0, "eini", 1);
  const auto va = add(0.0, 1.0, "efin", 1);
  const auto db = add(0.0, kScale, "eini", 2);
  const auto vb = add(10.0, kScale, "efin", 2);
  const auto dc = add(0.0, 1.0, "eini", 3);
  const auto vc = add(0.0, 1.0, "efin", 3);
  const auto balance = [&lp](ColIndex vf, ColIndex dep, double rhs, int uid)
  {
    SparseRow row {
        .lowb = rhs,
        .uppb = rhs,
        .class_name = "Reservoir",
        .constraint_name = "balance",
        .variable_uid = uid,
    };
    row[vf] = 1.0;
    row[dep] = -1.0;
    std::ignore = lp.add_row(std::move(row));
  };
  balance(va, da, -outflow_a, 1);
  balance(vb, db, 5.0, 2);
  balance(vc, dc, 5.0, 3);

  LpMatrixOptions mopts;
  mopts.scale_objective = 1000.0;
  mopts.equilibration_method = LpEquilibrationMethod::none;
  return lp.flatten(mopts);
}

/// LP-level fixture: three relaxed links on one target-phase LP,
/// built through `LinearProblem::flatten` with scale_objective 1000 and
/// a scale-10 column for B (the auto_scale_reservoirs shape).
///
///   A: vf_A − dep_A = −40      (mandatory outflow; trial 0 = box low)
///   B: vf_B − dep_B = +5       (inflow; trial = box low 10, scale 10)
///   C: vf_C − dep_C = +5,      vf_C ≤ 100 (trial = box upp 95)
///
/// Only A is infeasible: the repair raises dep_A by 40 (dep_A basic).
/// B and C sit on their box edge, outward slack capped at 0, dependent
/// column nonbasic on the bound: degenerate σ_B ∈ [0, c], σ_C ∈ [−c, 0].
struct EdgeFixture
{
  LinearInterface li;
  ColIndex dep_a {0};
  ColIndex dep_b {2};
  ColIndex dep_c {4};
  std::vector<StateVariable> svars;
  std::vector<StateVarLink> links;

  static constexpr double kScaleB = 10.0;
  static constexpr double kOutflowA = 40.0;
  static constexpr double kEminB = 10.0;
  static constexpr double kEmaxC = 95.0;
  static constexpr ColIndex kSrcA {101};
  static constexpr ColIndex kSrcB {102};
  static constexpr ColIndex kSrcC {103};

  explicit EdgeFixture(double trial_b_phys = kEminB,
                       double outflow_a = kOutflowA)
      : li("", make_edge_lp(outflow_a))
  {
    REQUIRE(li.get_col_scale(dep_b) == doctest::Approx(kScaleB));

    // Feasible first solve, then pin the trial (physical setters).
    std::ignore = li.initial_solve();
    REQUIRE(li.is_optimal());
    li.set_col(dep_a, 0.0);
    li.set_col(dep_b, trial_b_phys);
    li.set_col(dep_c, kEmaxC);

    svars.reserve(3);
    svars.emplace_back(StateVariable::LPKey {}, kSrcA, 1.0, LpContext {});
    svars.emplace_back(StateVariable::LPKey {}, kSrcB, kScaleB, LpContext {});
    svars.emplace_back(StateVariable::LPKey {}, kSrcC, 1.0, LpContext {});
    svars[0].set_col_sol(0.0);
    svars[1].set_col_sol(trial_b_phys / kScaleB);  // LP units of B
    svars[2].set_col_sol(kEmaxC);

    links = {
        {
            .source_col = kSrcA,
            .dependent_col = dep_a,
            .target_phase_index = PhaseIndex {1},
            .trial_value = 0.0,
            .source_low = 0.0,
            .source_upp = 100.0,
            .state_var = svars.data(),
            .uid = Uid {1},
        },
        {
            .source_col = kSrcB,
            .dependent_col = dep_b,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial_b_phys / kScaleB,
            .source_low = kEminB,
            .source_upp = 100.0,
            .state_var = &svars[1],
            .uid = Uid {2},
        },
        {
            .source_col = kSrcC,
            .dependent_col = dep_c,
            .target_phase_index = PhaseIndex {1},
            .trial_value = kEmaxC,
            .source_low = 0.0,
            .source_upp = kEmaxC,
            .state_var = &svars[2],
            .uid = Uid {3},
        },
    };
  }
};

constexpr ElasticCostPolicy kUnitPolicy {
    .model = ElasticCostPolicy::Model::unit,
};

[[nodiscard]] double coef_or_zero(const SparseRow& row, ColIndex col)
{
  const auto it = row.cmap.find(col);
  return it == row.cmap.end() ? 0.0 : it->second;
}

[[nodiscard]] std::string slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char> {in}, {}};
}

/// Two phases × 4 one-hour blocks, one bus, demand 25 MW.
///   A: eini 50, emin 0, no inflow, mandatory outflow 10/h in phase 2.
///   B: eini 60, emin 10, energy scale 10 (the auto-scaled reservoir).
/// Phase 1 (α = 0 in iteration 1) drains A to 0 and B to its emin 10
/// with 100 MWh of hydro; phase 2 then needs 40 hm3 in A.  B's hydro
/// is the dearer one (1.1 vs 1.0 $/MWh), so a cut that also prices B
/// is met by saving B's water — which repairs nothing.
auto make_edge_planning() -> Planning
{
  constexpr int num_phases = 2;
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

  const STBRealFieldSched outflow {
      std::vector<std::vector<std::vector<double>>> {
          {
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  10.0,
                  10.0,
                  10.0,
                  10.0,
              },
          },
      },
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1000.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;
  options.variable_scales.push_back({
      .class_name = "Reservoir",
      .variable = "energy",
      .uid = Uid {2},
      .scale = 10.0,
  });

  System system {
      .name = "sddp_fcut_edge_duals",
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
                  .capacity = 25.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro_a",
                  .bus = Uid {1},
                  .gcost = 1.0,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {2},
                  .name = "hydro_b",
                  .bus = Uid {1},
                  .gcost = 1.1,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {3},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 500.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_a",
              },
              {
                  .uid = Uid {2},
                  .name = "j_b",
              },
              {
                  .uid = Uid {3},
                  .name = "j_sink",
                  .drain = true,
              },
          },
      .waterway_array =
          {
              {
                  .uid = Uid {1},
                  .name = "ww_a",
                  .junction_a = Uid {1},
                  .junction_b = Uid {3},
                  .fmin = 0.0,
                  .fmax = 100.0,
              },
              {
                  .uid = Uid {2},
                  .name = "ww_b",
                  .junction_a = Uid {2},
                  .junction_b = Uid {3},
                  .fmin = 0.0,
                  .fmax = 100.0,
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "mandatory_outflow_a",
                  .direction = -1,
                  .junction = Uid {1},
                  .discharge = outflow,
              },
          },
      .reservoir_array =
          {
              {
                  .uid = Uid {1},
                  .name = "rsv_a",
                  .junction = Uid {1},
                  .capacity = 100.0,
                  .emin = 0.0,
                  .emax = 100.0,
                  .eini = 50.0,
                  .fmin = -1000.0,
                  .fmax = +1000.0,
                  .flow_conversion_rate = 1.0,
              },
              {
                  .uid = Uid {2},
                  .name = "rsv_b",
                  .junction = Uid {2},
                  .capacity = 100.0,
                  .emin = 10.0,
                  .emax = 100.0,
                  .eini = 60.0,
                  .fmin = -1000.0,
                  .fmax = +1000.0,
                  .flow_conversion_rate = 1.0,
              },
          },
      .turbine_array =
          {
              {
                  .uid = Uid {1},
                  .name = "tur_a",
                  .waterway = Uid {1},
                  .generator = Uid {1},
                  .production_factor = 1.0,
              },
              {
                  .uid = Uid {2},
                  .name = "tur_b",
                  .waterway = Uid {2},
                  .generator = Uid {2},
                  .production_factor = 1.0,
              },
          },
  };

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

/// The forward-pass log lines (for CAPTURE on failure).
[[nodiscard]] std::string forward_log(const gtopt::test::LogCapture& logs)
{
  std::string out;
  for (const auto& m : logs.messages()) {
    if (m.contains("SDDP Forward") || m.contains("fcut")) {
      out += m;
      out += '\n';
    }
  }
  return out;
}

/// The first-event (`n1_i1`) loop dump.json under @p dir (empty if none).
[[nodiscard]] std::string first_loop_dump(const std::filesystem::path& dir)
{
  std::error_code ec;
  for (const auto& e : std::filesystem::recursive_directory_iterator(dir, ec)) {
    if (e.path().filename() == "dump.json"
        && e.path().parent_path().filename() == "n1_i1")
    {
      return slurp(e.path());
    }
  }
  return {};
}

[[nodiscard]] int count_fcut_events(const gtopt::test::LogCapture& logs)
{
  int n = 0;
  for (const auto& m : logs.messages()) {
    if (m.contains("elastic → fcut on")) {
      ++n;
    }
  }
  return n;
}

/// Physical value of `uid` in the `trial_state` of a loop dump.json.
[[nodiscard]] double dump_trial_value(const std::string& text, int uid)
{
  const auto key = std::format(R"("uid":{},"value":)", uid);
  const auto pos = text.find(key);
  REQUIRE(pos != std::string::npos);
  return std::stod(text.substr(pos + key.size()));
}

}  // namespace

TEST_CASE("elastic edge_nudge - edge states leave the cut")  // NOLINT
{
  EdgeFixture fx;

  // Legacy clone (no nudge): the solver's vertex prices B and C, which
  // sit on their box edge and repair nothing (HiGHS: σ = 1, 1, -1).
  {
    auto legacy_opt = elastic_filter_solve(
        fx.li, fx.links, 1.0, SolverOptions {}, kUnitPolicy);
    auto& legacy = test_support::require_value(legacy_opt);
    REQUIRE(legacy.solved);
    auto lres = build_elastic_recursive_cut(
        legacy, fx.links, LpContext {}, kEdgeFactEps);
    REQUIRE(lres.status == PlpCutStatus::cuts_added);
    const auto& lcut = lres.cuts.front();
    MESSAGE("legacy σ: A=" << coef_or_zero(lcut, EdgeFixture::kSrcA)
                           << " B=" << coef_or_zero(lcut, EdgeFixture::kSrcB)
                           << " C=" << coef_or_zero(lcut, EdgeFixture::kSrcC));
    CHECK(legacy.link_infos[1].trial_nudge == 0.0);
  }

  ElasticCostPolicy policy = kUnitPolicy;
  policy.edge_nudge = kElasticEdgeNudge;
  auto elastic_opt =
      elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {}, policy);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  // A (box low), B (box low) and C (box upp) are all on an edge.
  CHECK(elastic.link_infos[0].trial_nudge > 0.0);
  CHECK(elastic.link_infos[1].trial_nudge > 0.0);
  CHECK(elastic.link_infos[2].trial_nudge < 0.0);

  auto res = build_elastic_recursive_cut(
      elastic, fx.links, LpContext {}, kEdgeFactEps);
  REQUIRE(res.status == PlpCutStatus::cuts_added);
  REQUIRE(res.cuts.size() == 1);
  const auto& cut = res.cuts.front();
  CHECK(coef_or_zero(cut, EdgeFixture::kSrcB) == doctest::Approx(0.0));
  CHECK(coef_or_zero(cut, EdgeFixture::kSrcC) == doctest::Approx(0.0));
  const double sa = coef_or_zero(cut, EdgeFixture::kSrcA);
  REQUIRE(sa > 0.0);
  // x_A ≥ 40 exactly: the nudge of A is folded back into the rhs.
  CHECK(cut.lowb / sa
        == doctest::Approx(EdgeFixture::kOutflowA * (1.0 + kEdgeFactEps))
               .epsilon(1e-9));

  // The aggregated physical builder (single_cut) and the multi_cut
  // builder see the same clean duals.
  auto agg = build_feasibility_cut_physical(
      fx.links, elastic.link_infos, elastic.clone, kEdgeFactEps, 1);
  CHECK(coef_or_zero(agg, EdgeFixture::kSrcB) == doctest::Approx(0.0));
  CHECK(coef_or_zero(agg, EdgeFixture::kSrcC) == doctest::Approx(0.0));
  const double pa = coef_or_zero(agg, EdgeFixture::kSrcA);
  REQUIRE(pa > 0.0);
  CHECK(agg.lowb / pa == doctest::Approx(EdgeFixture::kOutflowA));

  auto mc = build_multi_cuts(elastic, fx.links, LpContext {}, kEdgeFactEps, 1);
  for (const auto& row : mc) {
    CHECK(coef_or_zero(row, EdgeFixture::kSrcB) == doctest::Approx(0.0));
    CHECK(coef_or_zero(row, EdgeFixture::kSrcC) == doctest::Approx(0.0));
  }

  // Validity: every state from which the phase is feasible (x_A ≥ 40,
  // B and C anywhere in their boxes) satisfies the cut.
  for (const double xa : {40.0, 55.0, 100.0}) {
    for (const double xb : {10.0, 50.0, 100.0}) {
      for (const double xc : {0.0, 95.0}) {
        const double lhs = (sa * xa)
            + (coef_or_zero(cut, EdgeFixture::kSrcB) * xb)
            + (coef_or_zero(cut, EdgeFixture::kSrcC) * xc);
        CHECK(lhs >= cut.lowb * (1.0 - 1e-7));
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "elastic edge_nudge - a consumed nudge re-solves inside the box "
    "(internal #1029)")
{
  // Colombia s3 p43 shape: A short by a residual far below its nudge
  // (1e-4 vs 1e-5 x 100 = 1e-3), B parked at emin and C at emax repair
  // nothing.  The nudged clone repairs for free (V = 0, no cut); the
  // legacy fallback re-solves AT the trial, where B and C carry the
  // degenerate edge duals (the 24-reservoir cut met by raising unrelated
  // reservoirs).  With edge_nudge_shrink the third solve sits inside the
  // box with one uniform nudge (κ·V / Σc, floored at 10 × feasible_eps):
  // only A is priced and the cut cuts its own trial off by ≈ the elastic
  // infeasibility.
  constexpr double kDeficit = 1e-4;
  constexpr double kShrink = 0.1;
  ElasticCostPolicy policy = kUnitPolicy;
  policy.edge_nudge = kElasticEdgeNudge;
  policy.edge_nudge_shrink = kShrink;
  auto pool = make_solver_work_pool();
  BendersCut pooled(pool.get());

  for (const bool use_pool : {false, true}) {
    CAPTURE(use_pool);
    EdgeFixture fx(EdgeFixture::kEminB, kDeficit);

    // True repair at the trial (no nudge): V(v̂) = kDeficit physical.
    auto plain_opt = elastic_filter_solve(
        fx.li, fx.links, 1.0, SolverOptions {}, kUnitPolicy);
    auto& plain = test_support::require_value(plain_opt);
    REQUIRE(plain.solved);
    const double v_trial =
        plain.clone.get_obj_value() - plain.clone.get_obj_constant();
    REQUIRE(v_trial > 0.0);

    auto elastic_opt = use_pool
        ? pooled.elastic_filter_solve(
              fx.li, fx.links, 1.0, SolverOptions {}, policy)
        : elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {}, policy);
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    // Inside the box again, with a nudge far below the default one.
    const double nudge_a = elastic.link_infos[0].trial_nudge;
    CHECK(nudge_a > 0.0);
    CHECK(nudge_a < kElasticEdgeNudge * 100.0);
    CHECK(elastic.link_infos[1].trial_nudge > 0.0);
    CHECK(elastic.link_infos[2].trial_nudge < 0.0);
    // Uniform nudge max(κ·V / Σc, 10 × feasible_eps): the clone still
    // repairs most of V(v̂) (acceptance: at least half).
    CHECK(nudge_a == doctest::Approx(kElasticNudgeTolFactor * 1e-6));
    const double v_inside =
        elastic.clone.get_obj_value() - elastic.clone.get_obj_constant();
    CHECK(v_inside >= 0.5 * v_trial);
    CHECK(v_inside <= v_trial * (1.0 + 1e-9));

    auto res = build_elastic_recursive_cut(
        elastic, fx.links, LpContext {}, kEdgeFactEps);
    REQUIRE(res.status == PlpCutStatus::cuts_added);
    REQUIRE(res.cuts.size() == 1);
    const auto& cut = res.cuts.front();
    // Only the reservoir that can repair is priced.
    CHECK(coef_or_zero(cut, EdgeFixture::kSrcB) == doctest::Approx(0.0));
    CHECK(coef_or_zero(cut, EdgeFixture::kSrcC) == doctest::Approx(0.0));
    const double sa = coef_or_zero(cut, EdgeFixture::kSrcA);
    REQUIRE(sa > 0.0);
    // The cut violates its own trial (A = 0, B = emin, C = emax) by the
    // elastic infeasibility: x_A ≥ kDeficit.
    const double lhs_trial = (sa * 0.0)
        + (coef_or_zero(cut, EdgeFixture::kSrcB) * EdgeFixture::kEminB)
        + (coef_or_zero(cut, EdgeFixture::kSrcC) * EdgeFixture::kEmaxC);
    const double violation = (cut.lowb - lhs_trial) / sa;
    CHECK(violation == doctest::Approx(kDeficit).epsilon(1e-6));
    // Validity: every feasible state (x_A ≥ kDeficit) satisfies it.
    for (const double xb : {EdgeFixture::kEminB, 100.0}) {
      for (const double xc : {0.0, EdgeFixture::kEmaxC}) {
        const double lhs = (sa * kDeficit)
            + (coef_or_zero(cut, EdgeFixture::kSrcB) * xb)
            + (coef_or_zero(cut, EdgeFixture::kSrcC) * xc);
        CHECK(lhs >= cut.lowb * (1.0 - 1e-6));
      }
    }

    // κ = 0 (legacy): the at-trial clone, no nudge.
    ElasticCostPolicy legacy_policy = policy;
    legacy_policy.edge_nudge_shrink = 0.0;
    auto legacy_opt = use_pool
        ? pooled.elastic_filter_solve(
              fx.li, fx.links, 1.0, SolverOptions {}, legacy_policy)
        : elastic_filter_solve(
              fx.li, fx.links, 1.0, SolverOptions {}, legacy_policy);
    auto& legacy = test_support::require_value(legacy_opt);
    REQUIRE(legacy.solved);
    CHECK(legacy.link_infos[0].trial_nudge == 0.0);
    CHECK(legacy.link_infos[1].trial_nudge == 0.0);
  }
}

TEST_CASE(  // NOLINT
    "elastic edge_free_bound - edge states leave the cut, exact V "
    "(internal #1029)")
{
  // Free the redundant box bound of the edge states instead of nudging:
  // no extra solve, V is the repair AT the trial, only A is priced, for
  // a large deficit and for one far below any nudge alike.
  ElasticCostPolicy policy = kUnitPolicy;
  policy.edge_free_bound = true;
  auto pool = make_solver_work_pool();
  BendersCut pooled(pool.get());

  for (const double deficit : {EdgeFixture::kOutflowA, 1e-4, 1e-6}) {
    for (const bool use_pool : {false, true}) {
      CAPTURE(deficit);
      CAPTURE(use_pool);
      EdgeFixture fx(EdgeFixture::kEminB, deficit);
      auto elastic_opt = use_pool
          ? pooled.elastic_filter_solve(
                fx.li, fx.links, 1.0, SolverOptions {}, policy)
          : elastic_filter_solve(
                fx.li, fx.links, 1.0, SolverOptions {}, policy);
      auto& elastic = test_support::require_value(elastic_opt);
      REQUIRE(elastic.solved);
      // No nudge: the fixing rows hold the trial itself.
      for (const auto& info : elastic.link_infos) {
        CHECK(info.trial_nudge == 0.0);
      }

      auto res = build_elastic_recursive_cut(
          elastic, fx.links, LpContext {}, kEdgeFactEps);
      REQUIRE(res.status == PlpCutStatus::cuts_added);
      const auto& cut = res.cuts.front();
      CHECK(coef_or_zero(cut, EdgeFixture::kSrcB) == doctest::Approx(0.0));
      CHECK(coef_or_zero(cut, EdgeFixture::kSrcC) == doctest::Approx(0.0));
      const double sa = coef_or_zero(cut, EdgeFixture::kSrcA);
      REQUIRE(sa > 0.0);
      // x_A ≥ deficit: the cut violates its own trial (A = 0) by the
      // elastic infeasibility.
      CHECK(cut.lowb / sa
            == doctest::Approx(deficit * (1.0 + kEdgeFactEps)).epsilon(1e-6));
      // Valid on every feasible state.
      for (const double xb : {EdgeFixture::kEminB, 100.0}) {
        for (const double xc : {0.0, EdgeFixture::kEmaxC}) {
          const double lhs = (sa * deficit)
              + (coef_or_zero(cut, EdgeFixture::kSrcB) * xb)
              + (coef_or_zero(cut, EdgeFixture::kSrcC) * xc);
          CHECK(lhs >= cut.lowb * (1.0 - 1e-6));
        }
      }
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP links - the box of a reservoir without emax is open")
{
  // The raw bound is the infinity of the solver (1e20, 1e30, inf).  Times
  // the column scale it looked like a finite box, and the edge nudge
  // (1e-5 of the width) moved an empty reservoir to 1e15 hm3.
  for (const auto& solver : solver_test::infinity_solvers()) {
    CAPTURE(solver);
    auto planning = make_edge_planning();
    planning.options.lp_matrix_options.solver_name = solver;
    for (auto& rsv : planning.system.reservoir_array) {
      rsv.capacity.reset();
      rsv.emax.reset();
    }
    PlanningLP plp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.enable_api = false;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.ensure_initialized().has_value());
    const auto& links =
        sddp.phase_states(first_scene_index())[first_phase_index()]
            .outgoing_links;
    REQUIRE(links.size() == 2);
    for (const auto& link : links) {
      CAPTURE(link.uid);
      CHECK(link.source_upp == std::numeric_limits<double>::infinity());
      CHECK(link.source_low
            == doctest::Approx(link.uid == Uid {2} ? 10.0 : 0.0));
    }
  }
}

TEST_CASE("elastic edge_nudge - interior states are not moved")  // NOLINT
{
  // B inside its box (trial 50 > emin 10): no nudge.
  EdgeFixture fx(/*trial_b_phys=*/50.0);
  ElasticCostPolicy policy = kUnitPolicy;
  policy.edge_nudge = kElasticEdgeNudge;
  auto elastic_opt =
      elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {}, policy);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  CHECK(elastic.link_infos[1].trial_nudge == 0.0);
  // Fixing-row rhs of B is its trial verbatim.
  const auto row_low = elastic.clone.get_row_low_raw();
  CHECK(row_low[static_cast<std::size_t>(
            elastic.link_infos[1].fixing_row.value_of())]
        == doctest::Approx(50.0 / EdgeFixture::kScaleB));
}

namespace
{

constexpr ColIndex kSrcD {201};

/// One reservoir D, box [0, 100], scale_objective 1000:
///   vf_D - dep_D = balance_rhs      (row 0)
///   vf_D >= cut_low                 (row 1, an installed fcut; optional)
/// dep_D pinned at `trial`.
struct OneReservoir
{
  LinearInterface li;
  ColIndex dep {0};
  StateVariable sv;
  std::vector<StateVarLink> links;

  /// @p cut_coef: coefficient of vf in the installed cut row;
  /// @p reachable = false: the installed cut is out of reach of the
  /// box (the LP itself is infeasible).
  OneReservoir(double balance_rhs,
               double trial,
               std::optional<double> cut_low = {},
               double cut_coef = 1.0,
               bool reachable = true)
      : li {"", make_lp(balance_rhs, cut_low, cut_coef)}
      , sv {StateVariable::LPKey {}, kSrcD, 1.0, LpContext {}}
  {
    std::ignore = li.initial_solve();
    REQUIRE(li.is_optimal() == reachable);
    li.set_col(dep, trial);
    sv.set_col_sol(trial);
    links = {
        {
            .source_col = kSrcD,
            .dependent_col = dep,
            .target_phase_index = PhaseIndex {1},
            .trial_value = trial,
            .source_low = 0.0,
            .source_upp = 100.0,
            .state_var = &sv,
            .uid = Uid {1},
        },
    };
  }

  [[nodiscard]] static FlatLinearProblem make_lp(double balance_rhs,
                                                 std::optional<double> cut_low,
                                                 double cut_coef)
  {
    LinearProblem lp("fcut_one_reservoir");
    const auto d = lp.add_col(SparseCol {
        .uppb = 100.0,
        .class_name = "Reservoir",
        .variable_name = "eini",
        .variable_uid = 1,
    });
    const auto vf = lp.add_col(SparseCol {
        .uppb = 100.0,
        .class_name = "Reservoir",
        .variable_name = "efin",
        .variable_uid = 1,
    });
    SparseRow balance {
        .lowb = balance_rhs,
        .uppb = balance_rhs,
        .class_name = "Reservoir",
        .constraint_name = "balance",
        .variable_uid = 1,
    };
    balance[vf] = 1.0;
    balance[d] = -1.0;
    std::ignore = lp.add_row(std::move(balance));
    if (cut_low) {
      SparseRow cut {
          .lowb = *cut_low,
          .uppb = LinearProblem::DblMax,
          .class_name = "Sddp",
          .constraint_name = "fcut",
          .variable_uid = 1,
      };
      cut[vf] = cut_coef;
      std::ignore = lp.add_row(std::move(cut));
    }
    LpMatrixOptions mopts;
    mopts.scale_objective = 1000.0;
    mopts.equilibration_method = LpEquilibrationMethod::none;
    return lp.flatten(mopts);
  }
};

}  // namespace

TEST_CASE(  // NOLINT
    "elastic edge_nudge - a deficit inside the nudge re-solves at the trial")
{
  // D parked at its emin 0 needs 1e-4 more water than the trial
  // (vf_D - dep_D = -1e-4).  The nudge (1e-5 x 100 = 1e-3) alone covers
  // the deficit, so the nudged clone has V = 0 and no cut
  // (elastic_recursive HOLGURAS on the XM 20-scene case).  Both
  // elastic_filter_solve paths (free function, pooled BendersCut — the
  // one production SDDP uses) must fall back to the trial.
  constexpr double kDeficit = 1e-4;
  ElasticCostPolicy policy = kUnitPolicy;
  policy.edge_nudge = kElasticEdgeNudge;
  auto pool = make_solver_work_pool();
  BendersCut pooled(pool.get());

  for (const bool use_pool : {false, true}) {
    CAPTURE(use_pool);
    OneReservoir fx(-kDeficit, 0.0);
    auto elastic_opt = use_pool
        ? pooled.elastic_filter_solve(
              fx.li, fx.links, 1.0, SolverOptions {}, policy)
        : elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {}, policy);
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    // Fell back: the fixing row holds the trial itself.
    CHECK(elastic.link_infos[0].trial_nudge == 0.0);

    auto res = build_elastic_recursive_cut(
        elastic, fx.links, LpContext {}, kEdgeFactEps);
    REQUIRE(res.status == PlpCutStatus::cuts_added);
    const auto& cut = res.cuts.front();
    const double sigma = coef_or_zero(cut, kSrcD);
    REQUIRE(sigma > 0.0);
    // D >= 1e-4: cuts off the trial 0, the box stays feasible.
    CHECK(cut.lowb / sigma == doctest::Approx(kDeficit).epsilon(1e-6));

    // A deficit well above the nudge water keeps the nudge.
    OneReservoir big_fx(-1.0, 0.0);
    auto big_opt = use_pool
        ? pooled.elastic_filter_solve(
              big_fx.li, big_fx.links, 1.0, SolverOptions {}, policy)
        : elastic_filter_solve(
              big_fx.li, big_fx.links, 1.0, SolverOptions {}, policy);
    auto& big = test_support::require_value(big_opt);
    REQUIRE(big.solved);
    CHECK(big.link_infos[0].trial_nudge > 0.0);
  }
}

TEST_CASE(  // NOLINT
    "elastic fcut rows hard - the state repair is priced, never z "
    "(internal #1029)")
{
  // Installed fcut a·vf_D >= 60·a with vf_D = dep_D - 1 and trial 50:
  // the only repair is raising dep_D by 11.  With the row relaxed up
  // front, a z slack costs z_factor per unit of row violation while the
  // state relieves only a per unit: for a < 1 / z_factor (a = 0.25
  // here) z was the cheaper repair, σ = 0 and no cut cut the trial
  // (Colombia s3 p35, forward_no_progress_stop).  The rows now stay
  // hard: σ = c and the cut is dep_D >= 61 for every a and z_factor.
  for (const double a : {1.0, 0.25}) {
    for (const double factor : {1.0, kElasticFcutZFactor}) {
      CAPTURE(a);
      CAPTURE(factor);
      ElasticCostPolicy policy = kUnitPolicy;
      policy.fcut_z_factor = factor;
      OneReservoir fx(-1.0, 50.0, 60.0 * a, a);
      const std::vector<RowIndex> fcut_rows {
          RowIndex {1},
      };
      auto elastic_opt = elastic_filter_solve(
          fx.li, fx.links, 1.0, SolverOptions {}, policy, fcut_rows);
      auto& elastic = test_support::require_value(elastic_opt);
      REQUIRE(elastic.solved);
      CHECK(elastic.fcut_infos.empty());  // hard: no z column
      auto res = build_elastic_recursive_cut(
          elastic, fx.links, LpContext {}, kEdgeFactEps);
      REQUIRE(res.status == PlpCutStatus::cuts_added);
      const auto& cut = res.cuts.front();
      const double sigma = coef_or_zero(cut, kSrcD);
      REQUIRE(sigma > 0.0);
      CHECK(cut.lowb / sigma == doctest::Approx(61.0).epsilon(1e-6));
      CHECK(sigma * 50.0 < cut.lowb);  // cuts the trial
    }
  }
}

TEST_CASE(  // NOLINT
    "elastic fcut rows - z only when the installed cut is out of reach")
{
  // vf_D <= 100 and vf_D = dep_D - 1: the installed cut vf_D >= 120 is
  // out of reach of every state of the box.  The hard clone is
  // infeasible, so the rows are relaxed with z (§17.2) and the clone
  // solves; V carries the unreachable part.
  ElasticCostPolicy policy = kUnitPolicy;
  policy.fcut_z_factor = kElasticFcutZFactor;
  OneReservoir fx(-1.0, 50.0, 120.0, 1.0, /*reachable=*/false);
  const std::vector<RowIndex> fcut_rows {
      RowIndex {1},
  };
  auto elastic_opt = elastic_filter_solve(
      fx.li, fx.links, 1.0, SolverOptions {}, policy, fcut_rows);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  REQUIRE(elastic.fcut_infos.size() == 1);
  CHECK(elastic.clone.get_col_sol_raw()[elastic.fcut_infos[0].z_col] > 0.0);
}

TEST_CASE(  // NOLINT
    "elastic fcut_z_factor - legacy 1:1 tie no longer reaches the cut")
{
  // The former z_factor tie case (vf_D >= 60, trial 50): with the rows
  // hard the price of z is irrelevant and the cut is dep_D >= 61.
  ElasticCostPolicy policy = kUnitPolicy;
  policy.fcut_z_factor = kElasticFcutZFactor;
  OneReservoir fx(-1.0, 50.0, 60.0);
  const std::vector<RowIndex> fcut_rows {
      RowIndex {1},
  };
  auto elastic_opt = elastic_filter_solve(
      fx.li, fx.links, 1.0, SolverOptions {}, policy, fcut_rows);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  CHECK(elastic.fcut_infos.empty());

  auto res = build_elastic_recursive_cut(
      elastic, fx.links, LpContext {}, kEdgeFactEps);
  REQUIRE(res.status == PlpCutStatus::cuts_added);
  const auto& cut = res.cuts.front();
  const double sigma = coef_or_zero(cut, kSrcD);
  REQUIRE(sigma > 0.0);
  CHECK(cut.lowb / sigma == doctest::Approx(61.0).epsilon(1e-6));
}

TEST_CASE(  // NOLINT
    "BendersCut::elastic_filter_solve pooled - nudge consumed, re-solved "
    "without it")
{
  // The pooled member (production SDDP path) with the phase's installed
  // fcut rows passed in: D parked at emin 0, 1e-4 short of water, and an
  // installed cut vf_D >= -1 that never binds.  The 1e-3 nudge covers
  // the deficit, so the nudged clone has V = 0; the member must detect
  // the consumed nudge and re-solve at the trial (trial_nudge 0) with
  // the fcut rows still hard, giving the cut D >= 1e-4.
  constexpr double kDeficit = 1e-4;
  ElasticCostPolicy policy = kUnitPolicy;
  policy.edge_nudge = kElasticEdgeNudge;
  policy.fcut_z_factor = kElasticFcutZFactor;
  auto pool = make_solver_work_pool();
  BendersCut pooled(pool.get());
  const std::vector<RowIndex> fcut_rows {
      RowIndex {1},
  };

  OneReservoir fx(-kDeficit, 0.0, -1.0);
  auto elastic_opt = pooled.elastic_filter_solve(
      fx.li, fx.links, 1.0, SolverOptions {}, policy, fcut_rows);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);
  CHECK(elastic.link_infos[0].trial_nudge == 0.0);
  // The installed fcut rows stay hard (reachable): no z column.
  CHECK(elastic.fcut_infos.empty());
  // The fixing row holds the trial (0), not the nudged value.
  const auto row_low = elastic.clone.get_row_low_raw();
  CHECK(row_low[static_cast<std::size_t>(
            elastic.link_infos[0].fixing_row.value_of())]
        == doctest::Approx(0.0));

  auto res = build_elastic_recursive_cut(
      elastic, fx.links, LpContext {}, kEdgeFactEps);
  REQUIRE(res.status == PlpCutStatus::cuts_added);
  const auto& cut = res.cuts.front();
  const double sigma = coef_or_zero(cut, kSrcD);
  REQUIRE(sigma > 0.0);
  CHECK(cut.lowb / sigma == doctest::Approx(kDeficit).epsilon(1e-6));

  // Same LP, no nudge: identical cut (the fallback is the legacy solve).
  ElasticCostPolicy plain = policy;
  plain.edge_nudge = 0.0;
  OneReservoir plain_fx(-kDeficit, 0.0, -1.0);
  auto plain_opt = pooled.elastic_filter_solve(
      plain_fx.li, plain_fx.links, 1.0, SolverOptions {}, plain, fcut_rows);
  auto& plain_el = test_support::require_value(plain_opt);
  REQUIRE(plain_el.solved);
  auto plain_res = build_elastic_recursive_cut(
      plain_el, plain_fx.links, LpContext {}, kEdgeFactEps);
  REQUIRE(plain_res.status == PlpCutStatus::cuts_added);
  const auto& plain_cut = plain_res.cuts.front();
  CHECK(plain_cut.lowb / coef_or_zero(plain_cut, kSrcD)
        == doctest::Approx(cut.lowb / sigma).epsilon(1e-9));
}

TEST_CASE(  // NOLINT
    "BendersCut::elastic_filter_solve pooled - fcut slack priced by "
    "fcut_z_factor")
{
  // The pooled member prices the installed-fcut slack z of the
  // fallback (installed cut out of reach, vf_D >= 120 > 99) at
  // z_factor x row_scale: factor 2 costs twice factor 1.  A reachable
  // cut keeps its rows hard (no z; see the free-function tests).
  auto pool = make_solver_work_pool();
  BendersCut pooled(pool.get());
  const std::vector<RowIndex> fcut_rows {
      RowIndex {1},
  };
  const auto z_cost = [&](double factor)
  {
    ElasticCostPolicy policy = kUnitPolicy;
    policy.fcut_z_factor = factor;
    OneReservoir fx(-1.0, 50.0, 120.0, 1.0, /*reachable=*/false);
    auto elastic_opt = pooled.elastic_filter_solve(
        fx.li, fx.links, 1.0, SolverOptions {}, policy, fcut_rows);
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    REQUIRE(elastic.fcut_infos.size() == 1);
    const auto obj = elastic.clone.get_obj_coeff();
    return obj[static_cast<std::size_t>(
        elastic.fcut_infos[0].z_col.value_of())];
  };
  const double legacy = z_cost(1.0);
  REQUIRE(legacy > 0.0);
  CHECK(z_cost(kElasticFcutZFactor) == doctest::Approx(2.0 * legacy));
}

TEST_CASE(
    "sddp_options.fcut_slack_cost_factor - default, JSON, merge")  // NOLINT
{
  // Default 2 from the defaults file; 1 = legacy.
  const PlanningOptionsLP defaults;
  CHECK(defaults.sddp_fcut_slack_cost_factor() == doctest::Approx(2.0));
  CHECK(SDDPOptions {}.fcut_slack_cost_factor == doctest::Approx(2.0));
  CHECK(kElasticFcutZFactor == doctest::Approx(2.0));

  const auto parsed = daw::json::from_json<SddpOptions>(
      std::string_view {R"({"fcut_slack_cost_factor": 1.0})"});
  CHECK(parsed.fcut_slack_cost_factor.value_or(-1.0) == doctest::Approx(1.0));
  const std::string round = daw::json::to_json(parsed);
  const auto rt = daw::json::from_json<SddpOptions>(std::string_view {round});
  CHECK(rt.fcut_slack_cost_factor.value_or(-1.0) == doctest::Approx(1.0));

  PlanningOptions popts;
  popts.sddp_options.fcut_slack_cost_factor = 1.0;
  const PlanningOptionsLP legacy(popts);
  CHECK(legacy.sddp_fcut_slack_cost_factor() == doctest::Approx(1.0));

  SddpOptions merged;
  SddpOptions other;
  other.fcut_slack_cost_factor = 3.0;
  merged.merge(std::move(other));
  CHECK(merged.fcut_slack_cost_factor.value_or(-1.0) == doctest::Approx(3.0));
}

TEST_CASE(
    "sddp_options.fcut_edge_nudge_shrink - default, JSON, merge")  // NOLINT
{
  // Default 0.05 from the defaults file; 0 = legacy.
  const PlanningOptionsLP defaults;
  CHECK(defaults.sddp_fcut_edge_nudge_shrink() == doctest::Approx(0.05));
  CHECK(SDDPOptions {}.fcut_edge_nudge_shrink == doctest::Approx(0.05));
  CHECK(ElasticCostPolicy {}.edge_nudge_shrink == doctest::Approx(0.0));
  // The nudge is the default (sparse support with every algorithm).
  CHECK(defaults.sddp_fcut_edge_dual_mode() == FcutEdgeDualMode::nudge);
  CHECK(SDDPOptions {}.fcut_edge_dual_mode == FcutEdgeDualMode::nudge);
  CHECK_FALSE(ElasticCostPolicy {}.edge_free_bound);
  const auto parsed_fb = daw::json::from_json<SddpOptions>(
      std::string_view {R"({"fcut_edge_dual_mode": "free_bound"})"});
  CHECK(parsed_fb.fcut_edge_dual_mode.value_or(FcutEdgeDualMode::off)
        == FcutEdgeDualMode::free_bound);
  CHECK(daw::json::to_json(parsed_fb).contains(R"("free_bound")"));

  const auto parsed = daw::json::from_json<SddpOptions>(
      std::string_view {R"({"fcut_edge_nudge_shrink": 0.0})"});
  CHECK(parsed.fcut_edge_nudge_shrink.value_or(-1.0) == doctest::Approx(0.0));
  const std::string round = daw::json::to_json(parsed);
  const auto rt = daw::json::from_json<SddpOptions>(std::string_view {round});
  CHECK(rt.fcut_edge_nudge_shrink.value_or(-1.0) == doctest::Approx(0.0));

  PlanningOptions popts;
  popts.sddp_options.fcut_edge_nudge_shrink = 0.0;
  const PlanningOptionsLP legacy(popts);
  CHECK(legacy.sddp_fcut_edge_nudge_shrink() == doctest::Approx(0.0));

  SddpOptions merged;
  SddpOptions other;
  other.fcut_edge_nudge_shrink = 0.25;
  merged.merge(std::move(other));
  CHECK(merged.fcut_edge_nudge_shrink.value_or(-1.0) == doctest::Approx(0.25));
}

TEST_CASE(  // NOLINT
    "SDDP fcut_strip_edge_duals - one fcut repairs the starved reservoir, "
    "loop dump reports physical states")
{
  // The loop dump read below is skipped on a volume short of free room.
  const gtopt::test::DumpRoomGuard room;
  auto run = [](bool strip, ElasticFilterMode mode)
  {
    PlanningLP plp(make_edge_planning());
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 1;
    opts.elastic_filter_mode = mode;
    opts.multi_cut_threshold = -1;
    opts.forward_max_attempts = 50;
    opts.forward_fail_stop = false;  // PLP-style backtracking
    opts.forward_no_progress_stop = true;
    opts.enable_api = false;
    opts.fcut_strip_edge_duals = strip;
    const auto dir = gtopt::test::unique_test_dir("fcut_edge_duals");
    opts.log_directory = dir.string();
    opts.infeasibility_dump_after = 1;  // dump every event
    gtopt::test::LogCapture logs(65536);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    const auto& ir = results->front();
    const bool feasible = std::ranges::count(ir.scene_feasible, uint8_t {1})
        == std::ssize(ir.scene_feasible);
    const auto dump = first_loop_dump(dir / "infeasibility_loops");
    return std::tuple {
        count_fcut_events(logs), feasible, dump, forward_log(logs)};
  };

  for (const auto mode :
       {ElasticFilterMode::elastic_recursive, ElasticFilterMode::single_cut})
  {
    CAPTURE(enum_name(mode));
    const auto [n_strip, ok_strip, dump, log_strip] = run(/*strip=*/true, mode);
    const auto [n_legacy, ok_legacy, legacy_dump, log_legacy] =
        run(/*strip=*/false, mode);
    CAPTURE(log_strip);
    CAPTURE(log_legacy);
    MESSAGE("fcut events: strip=" << n_strip << " legacy=" << n_legacy);
    CHECK(ok_strip);
    // The stripped cut is x_A ≥ 40: phase 1 keeps A's water at once.
    CHECK(n_strip == 1);
    CHECK(n_legacy >= n_strip);

    // Loop dump: physical trial state (B at its emin 10, not the LP
    // value 1 = 10 / scale).
    CHECK(dump_trial_value(dump, 1) == doctest::Approx(0.0));
    CHECK(dump_trial_value(dump, 2) == doctest::Approx(10.0));
  }
}

TEST_CASE(  // NOLINT
    "elastic_mode - farkas_recursive is a deprecated alias of "
    "elastic_recursive")
{
  // The cut comes from the elastic filter's optimal duals, not from a
  // Farkas ray: the canonical name is elastic_recursive; the old
  // spelling still parses (JSON, CLI, cascade levels) with a warning.
  CHECK(enum_name(ElasticFilterMode::elastic_recursive)
        == std::string_view {"elastic_recursive"});
  CHECK(enum_from_name<ElasticFilterMode>("farkas_recursive")
            .value_or(ElasticFilterMode::chinneck)
        == ElasticFilterMode::elastic_recursive);

  {
    gtopt::test::LogCapture logs;
    CHECK(require_enum<ElasticFilterMode>("elastic_mode", "farkas_recursive")
          == ElasticFilterMode::elastic_recursive);
    CHECK(logs.contains("deprecated"));
    CHECK(logs.contains("elastic_recursive"));
  }
  {
    gtopt::test::LogCapture logs;
    CHECK(require_enum<ElasticFilterMode>("elastic_mode", "elastic_recursive")
          == ElasticFilterMode::elastic_recursive);
    CHECK_FALSE(logs.contains("deprecated"));
  }

  // JSON: the alias parses and round-trips to the canonical name.
  const auto parsed = daw::json::from_json<SddpOptions>(
      std::string_view {R"({"elastic_mode": "farkas_recursive"})"});
  CHECK(parsed.elastic_mode.value_or(ElasticFilterMode::chinneck)
        == ElasticFilterMode::elastic_recursive);
  const std::string round = daw::json::to_json(parsed);
  CHECK(round.contains("\"elastic_recursive\""));
  CHECK_FALSE(round.contains("farkas"));
}

// ─── Forward tolerance accept (internal #1029) ─────────────────────────
//
// Colombia s3 p34 (CPLEX): the original phase was infeasible while its
// elastic clone repaired it with V = 2.6e-13 in the units of the cut
// (|rhs| = 2569, roundoff), and two events had V ≈ 1e-8 (solver
// tolerance); the smallest real event was V = 4.9e-3.  A cut of V at
// roundoff cannot separate its trial (relative violation ~1e-16), so the
// forward pass accepts such a repair instead of backtracking:
// V ≤ max(c·eps·|rhs|, k·feasible_eps).

namespace
{
constexpr double kTolK = 10.0;
constexpr double kRoundoffC = 1e3;
constexpr double kFeasEps = 1e-6;
}  // namespace

TEST_CASE(  // NOLINT
    "forward tolerance accept - a real repair is outside the floor and "
    "still produces its fcut")
{
  EdgeFixture fx;  // A needs 40 hm3
  auto elastic_opt =
      elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {}, kUnitPolicy);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);

  const auto gap =
      elastic_tolerance_gap(elastic, fx.links, kRoundoffC, kTolK, kFeasEps);
  CHECK(gap.v_unit == doctest::Approx(EdgeFixture::kOutflowA));
  CHECK(elastic_unit_gap(elastic) == doctest::Approx(gap.v_unit));
  CHECK(gap.floor == doctest::Approx(kTolK * kFeasEps));
  CHECK_FALSE(gap.within);

  auto res = build_elastic_recursive_cut(
      elastic, fx.links, LpContext {}, kEdgeFactEps);
  REQUIRE(res.status == PlpCutStatus::cuts_added);
  REQUIRE(res.cuts.size() == 1);
  CHECK(fcut_trial_violation(res.cuts.front(), fx.links) > 0.0);
}

TEST_CASE(  // NOLINT
    "forward tolerance accept - a solver-tolerance repair is accepted by k, "
    "not by the roundoff floor")
{
  constexpr double kNeed = 4e-6;  // < k·feas_eps = 1e-5, >> c·eps·|rhs|
  EdgeFixture fx(EdgeFixture::kEminB, kNeed);
  auto elastic_opt =
      elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {}, kUnitPolicy);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);

  const auto gap =
      elastic_tolerance_gap(elastic, fx.links, kRoundoffC, kTolK, kFeasEps);
  CHECK(gap.v_unit > 0.0);
  CHECK(gap.v_unit <= kTolK * kFeasEps);
  CHECK(gap.within);

  // Roundoff alone (k = 0) does not cover a tolerance-sized repair.
  const auto roundoff_only =
      elastic_tolerance_gap(elastic, fx.links, kRoundoffC, 0.0, kFeasEps);
  CHECK(roundoff_only.floor < 1e-9);
  CHECK_FALSE(roundoff_only.within);

  // Both factors 0 disable the accept.
  CHECK_FALSE(
      elastic_tolerance_gap(elastic, fx.links, 0.0, 0.0, kFeasEps).within);
}

TEST_CASE(  // NOLINT
    "forward tolerance accept - a roundoff repair is accepted by c alone")
{
  constexpr double kNeed = 1e-14;  // below every solver tolerance
  EdgeFixture fx(EdgeFixture::kEminB, kNeed);
  auto elastic_opt =
      elastic_filter_solve(fx.li, fx.links, 1.0, SolverOptions {}, kUnitPolicy);
  auto& elastic = test_support::require_value(elastic_opt);
  REQUIRE(elastic.solved);

  // k = 0: only the roundoff floor c·eps·|rhs| (|rhs| is solver
  // dependent: the duals of a ~zero repair are degenerate).
  const auto gap =
      elastic_tolerance_gap(elastic, fx.links, kRoundoffC, 0.0, kFeasEps);
  CHECK(std::abs(gap.v_unit) <= 1e-12);
  CHECK(gap.floor
        == doctest::Approx(kRoundoffC * std::numeric_limits<double>::epsilon()
                           * gap.rhs_abs));
  CHECK(gap.within == within_tolerance_floor(gap.v_unit, gap.floor));
  // c = 0 as well: off.
  CHECK_FALSE(
      elastic_tolerance_gap(elastic, fx.links, 0.0, 0.0, kFeasEps).within);
}

TEST_CASE(
    "forward tolerance accept - the floor classes of Colombia s3")  // NOLINT
{
  const auto floor_of = [](double rhs, double c, double k)
  { return tolerance_accept_floor(rhs, c, k, kFeasEps); };

  // Roundoff: p34, V = 2.6e-13 at |rhs| = 2569 (relative 1e-16),
  // accepted by c alone.
  CHECK(within_tolerance_floor(2.6e-13, floor_of(2569.49, kRoundoffC, 0.0)));
  CHECK(within_tolerance_floor(2.6e-13, floor_of(2569.49, kRoundoffC, kTolK)));
  // Solver tolerance: V = 2.87e-8 at |rhs| = 19; c·eps·|rhs| = 4e-12
  // does not cover it, k·feas_eps = 1e-5 does.
  CHECK_FALSE(
      within_tolerance_floor(2.87e-8, floor_of(19.02, kRoundoffC, 0.0)));
  CHECK(within_tolerance_floor(2.87e-8, floor_of(19.02, kRoundoffC, kTolK)));
  // Real: the smallest real event, V = 4.9e-3 at |rhs| = 99, is never
  // accepted; it keeps its feasibility cut.
  CHECK_FALSE(
      within_tolerance_floor(4.9e-3, floor_of(98.99, kRoundoffC, kTolK)));
  // Off: both factors 0; a non-finite V is never accepted.
  CHECK_FALSE(within_tolerance_floor(0.0, floor_of(2569.49, 0.0, 0.0)));
  CHECK_FALSE(within_tolerance_floor(std::numeric_limits<double>::quiet_NaN(),
                                     floor_of(19.0, kRoundoffC, kTolK)));
  CHECK(floor_of(1e10, kRoundoffC, kTolK)
        == doctest::Approx(kRoundoffC * std::numeric_limits<double>::epsilon()
                           * 1e10));
}

TEST_CASE("SDDP forward tolerance accept - option plumbing")  // NOLINT
{
  const SDDPOptions defaults;
  CHECK(defaults.forward_tolerance_factor == doctest::Approx(10.0));
  CHECK(defaults.forward_roundoff_factor == doctest::Approx(1e3));

  const PlanningOptionsLP unset {PlanningOptions {}};
  CHECK(unset.sddp_forward_tolerance_factor() == doctest::Approx(10.0));
  CHECK(unset.sddp_forward_roundoff_factor() == doctest::Approx(1e3));

  PlanningOptions po;
  po.sddp_options.forward_tolerance_factor = 0.0;
  po.sddp_options.forward_roundoff_factor = 0.0;
  const PlanningOptionsLP off {std::move(po)};
  CHECK(off.sddp_forward_tolerance_factor() == doctest::Approx(0.0));
  CHECK(off.sddp_forward_roundoff_factor() == doctest::Approx(0.0));

  SddpOptions merged;
  SddpOptions other;
  other.forward_tolerance_factor = 3.0;
  other.forward_roundoff_factor = 50.0;
  merged.merge(std::move(other));
  CHECK(merged.forward_tolerance_factor.value_or(0.0) == doctest::Approx(3.0));
  CHECK(merged.forward_roundoff_factor.value_or(0.0) == doctest::Approx(50.0));

  const auto parsed = daw::json::from_json<SddpOptions>(
      R"({"forward_tolerance_factor": 20, "forward_roundoff_factor": 100})");
  CHECK(parsed.forward_tolerance_factor.value_or(0.0) == doctest::Approx(20.0));
  CHECK(parsed.forward_roundoff_factor.value_or(0.0) == doctest::Approx(100.0));
}
