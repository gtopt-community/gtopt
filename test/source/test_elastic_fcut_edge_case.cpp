// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_elastic_fcut_edge_case.cpp
 * @brief     Small reproducible case of the box-edge feasibility-cut
 *            pathology of internal #1029 (Colombia XM s3 p43/p44), and
 *            the comparison of the `fcut_edge_dual_mode` variants.
 *
 * Fixture `test/fixtures/elastic_fcut_edge/planning.json` (6 phases × 2
 * one-hour blocks, one bus, 60 MW load, thermal 100 $/MWh):
 *
 * - basin A: `rsv_a` (emin 0, eini 60), inflow 2/h, a hard irrigation
 *   withdrawal of 30/h in the last phase only (the Muña / Bogotá
 *   shape: it exceeds the inflow, so water must be kept from phase 1);
 * - basin B: cascade `rsv_b1` → `rsv_b2` (emin 10 / 5);
 * - basins C, D: `rsv_c` (emin 20), `rsv_d` (emin 3, energy scale 10);
 * - dry hydrology: no inflow outside basin A.
 *
 * Iteration 1 has no future cost: phase 1 turbines the cheapest water
 * first (A at 1.0 $/MWh) and every reservoir sits exactly at its emin
 * from phase 3 on.  Phase 6 cannot meet the withdrawal; its elastic
 * feasibility cut must travel back to phase 1 and keep water in A.
 *
 * Legacy (`off`): every state parked at emin has a degenerate fixing-row
 * dual (any value in [0, c] is optimal, solvers return c), so the cut
 * prices all five reservoirs; phase 1 then keeps the water whose hydro
 * is dearest (D), which repairs nothing, and the forward pass loops.
 */

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/fcut_log.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>

#include "json_parse_helpers.hpp"
#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] std::string read_text(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char> {in}, {}};
}

/// One elastic_recursive event of `gtopt_fcut.log`.
struct FcutEvent
{
  std::string mode {};
  int phase {};
  double v_gap {};  ///< V of the elastic clone (`mode:` line)
  double violation {};  ///< cut violation at the trial (`trial:` line)
  double t1 {};  ///< pass-1 clone solve time [s] (`mode:` line)
  std::set<std::string> support {};  ///< reservoir names with a coefficient
  /// (reservoir name, coefficient) per row, and each row's lower bound.
  std::vector<std::vector<std::pair<std::string, double>>> rows {};
  std::vector<double> rhs {};
};

[[nodiscard]] double field(std::string_view line, std::string_view key)
{
  const auto pos = line.find(key);
  REQUIRE(pos != std::string_view::npos);
  return std::stod(std::string {line.substr(pos + key.size())});
}

[[nodiscard]] std::vector<FcutEvent> parse_fcut_log(const std::string& text)
{
  std::vector<FcutEvent> events;
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (line.starts_with("mode: ")) {
      const auto sp = line.find(' ', 6);
      events.push_back(FcutEvent {
          .mode = line.substr(6, sp - 6),
          .phase = static_cast<int>(field(line, " phase=")),
          .v_gap = line.contains(" V=") ? field(line, " V=") : 0.0,
          .t1 = line.contains(" t1=") ? field(line, " t1=") : 0.0,
      });
      events.back().rows.emplace_back();
    } else if (line.starts_with("cut: ") && !events.empty()) {
      // cut: Reservoir:<uid>:<name> efin col=… coef=…
      const auto id = line.substr(5, line.find(' ', 5) - 5);
      const auto name = id.substr(id.rfind(':') + 1);
      events.back().support.insert(name);
      events.back().rows.back().emplace_back(name, field(line, " coef="));
    } else if (line.starts_with("rhs: >= ") && !events.empty()) {
      events.back().rhs.push_back(field(line, "rhs: >= "));
      events.back().rows.emplace_back();
    } else if (line.starts_with("trial: ") && !events.empty()) {
      events.back().violation = field(line, " viol=");
    }
  }
  return events;
}

struct CaseRun
{
  std::vector<FcutEvent> events;
  bool feasible {false};
  double seconds {0.0};
  double upper_bound {0.0};
  /// Every outgoing state of the last training forward solves lies in
  /// its physical box (1e-6 relative tolerance).
  bool states_in_box {true};
  /// Σ `PhaseState::forward_accept_penalty` (the UB part of accepted
  /// elastic repairs).
  double accept_penalty {0.0};
  std::string log {};  ///< gtopt_fcut.log
};

/// Physical boxes [emin, emax] of the fixture reservoirs.
[[nodiscard]] std::pair<double, double> fixture_box(std::string_view name)
{
  if (name == "rsv_a") {
    return {0.0, 100.0};
  }
  if (name == "rsv_b1") {
    return {10.0, 100.0};
  }
  if (name == "rsv_b2") {
    return {5.0, 80.0};
  }
  if (name == "rsv_c") {
    return {20.0, 120.0};
  }
  return {3.0, 60.0};  // rsv_d
}

/// True when every installed `≥` row of @p r is satisfiable inside the
/// fixture box (coordinate-wise box maximum ≥ bound).
[[nodiscard]] bool all_rows_box_satisfiable(const CaseRun& r)
{
  for (const auto& e : r.events) {
    for (std::size_t k = 0; k < e.rhs.size(); ++k) {
      double box_max = 0.0;
      for (const auto& [name, coef] : e.rows[k]) {
        const auto [lo, hi] = fixture_box(name);
        box_max += coef * (coef > 0.0 ? hi : lo);
      }
      if (box_max < e.rhs[k] - (1e-9 * std::max(1.0, std::abs(e.rhs[k])))) {
        return false;
      }
    }
  }
  return true;
}

struct CaseConfig
{
  FcutEdgeDualMode mode {FcutEdgeDualMode::nudge};  ///< the default
  double kappa {0.05};  ///< the default
  ElasticFilterMode elastic_mode {ElasticFilterMode::elastic_recursive};
  int multi_cut_threshold {-1};
  FcutBoxMode box_check {FcutBoxMode::clip};
  ElasticAlgorithm algorithm {ElasticAlgorithm::dual};  ///< the default
  ElasticSecondPass second_pass {ElasticSecondPass::dual};
  /// Irrigation withdrawal of basin A in phases 2..5 (per hour); the
  /// fixture has none.  15/h (with A starting full) makes the
  /// requirement climb back past A's emax: the case is physically
  /// infeasible.
  double mid_withdrawal {0.0};
  /// `forward_accept_elastic`; `never` keeps the scene-infeasible
  /// outcome the other tests compare against.
  ForwardAcceptElastic accept {ForwardAcceptElastic::never};
  /// > 0: `demand_fail_cost: 0` and every demand carries this `fcost`
  /// [USD/MWh] (the plp2gtopt-era cases); 0 = the fixture's global
  /// `demand_fail_cost` of 1000 USD/MWh.
  double demand_fcost {0.0};
  /// Take `forward_accept_price` from `make_planning_method` (the price
  /// the planning options give a real run) instead of the fixed
  /// 1000 USD/MWh.
  bool accept_price_from_planning {false};
};

[[nodiscard]] CaseRun run_case(const CaseConfig& cfg);

[[nodiscard]] CaseRun run_case(FcutEdgeDualMode mode, double kappa = 0.05)
{
  return run_case(CaseConfig {
      .mode = mode,
      .kappa = kappa,
  });
}

[[nodiscard]] CaseRun run_case(const CaseConfig& cfg)
{
  const auto mode = cfg.mode;
  const auto kappa = cfg.kappa;
  const auto path = std::filesystem::path {GTOPT_TEST_FIXTURES_DIR}
      / "elastic_fcut_edge" / "planning.json";
  auto planning = test_json::planning_from_json(read_text(path));
  if (cfg.mid_withdrawal > 0.0) {
    const double w = cfg.mid_withdrawal;
    // A starts full, so phase 1 is never the binding limit: the
    // requirement must outgrow A's box, not its initial volume.
    planning.system.reservoir_array.at(0).eini = 100.0;
    planning.system.flow_array.at(1).discharge =
        STBRealFieldSched {std::vector<std::vector<std::vector<double>>> {
            {
                {0.0, 0.0},
                {w, w},
                {w, w},
                {w, w},
                {w, w},
                {30.0, 30.0},
            },
        }};
  }
  if (cfg.demand_fcost > 0.0) {
    planning.options.model_options.demand_fail_cost = 0.0;
    for (auto& dem : planning.system.demand_array) {
      dem.fcost = cfg.demand_fcost;
    }
  }
  PlanningLP plp(std::move(planning));

  double accept_price = 1000.0;  // the fixture's demand_fail_cost
  if (cfg.accept_price_from_planning) {
    const auto method =
        make_planning_method(plp.options(), plp.simulation().phases().size());
    const auto* sddp_method =
        dynamic_cast<const SDDPPlanningMethod*>(method.get());
    REQUIRE(sddp_method != nullptr);
    accept_price = sddp_method->sddp_options().forward_accept_price;
  }

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.elastic_filter_mode = cfg.elastic_mode;
  opts.multi_cut_threshold = cfg.multi_cut_threshold;
  opts.fcut_box_check = cfg.box_check;
  opts.elastic_algorithm = cfg.algorithm;
  opts.elastic_second_pass = cfg.second_pass;
  opts.forward_accept_elastic = cfg.accept;
  opts.forward_accept_price = accept_price;
  opts.forward_max_attempts = 60;
  opts.forward_fail_stop = false;  // PLP-style backtracking
  opts.forward_no_progress_stop = true;
  opts.enable_api = false;
  opts.fcut_strip_edge_duals = true;
  opts.fcut_edge_dual_mode = mode;
  opts.fcut_edge_nudge_shrink = kappa;
  opts.fcut_log = true;
  const auto dir = gtopt::test::unique_test_dir("fcut_edge_case");
  opts.log_directory = dir.string();

  const auto t0 = std::chrono::steady_clock::now();
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  CaseRun out;
  out.seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  out.log = read_text(dir / std::string {FcutLogWriter::filename});
  out.events = parse_fcut_log(out.log);
  // Every scene infeasible: the solve returns an error (legacy
  // `never` / `off` on the physically infeasible dry case).
  if (!results.has_value() || results->empty()) {
    return out;
  }
  const auto& ir = results->front();
  out.feasible = !ir.scene_feasible.empty()
      && std::ranges::all_of(ir.scene_feasible,
                             [](auto f) { return f == uint8_t {1}; });
  out.upper_bound = ir.upper_bound;
  for (const auto& st : sddp.phase_states()) {
    out.accept_penalty += st.forward_accept_penalty;
    for (const auto& [link, v] :
         std::views::zip(st.outgoing_links, st.training_state_values))
    {
      const double tol = 1e-6 * std::max(1.0, link.source_upp);
      out.states_in_box = out.states_in_box && v >= link.source_low - tol
          && v <= link.source_upp + tol;
    }
  }
  return out;
}

[[nodiscard]] std::string table_row(std::string_view name, const CaseRun& r)
{
  std::string supp;
  double worst = 1.0;
  double t1 = 0.0;
  for (const auto& e : r.events) {
    t1 += e.t1;
    supp += std::format("p{}:{} ", e.phase, e.support.size());
    if (e.v_gap > 0.0) {
      worst = std::min(worst, e.violation / e.v_gap);
    }
  }
  return std::format(
      "| {:<14} | {:>3} | {:<5} | {:>8.3f} | clone t1 mean {:.2e} s | "
      "min viol/V {:.4f} | {}|",
      name,
      r.events.size(),
      r.feasible ? "pass" : "FAIL",
      r.seconds,
      r.events.empty() ? 0.0 : t1 / static_cast<double>(r.events.size()),
      worst,
      supp);
}

}  // namespace

TEST_CASE(  // NOLINT
    "elastic fcut edge case - edge duals off/nudge/rc_strip/free_bound "
    "(internal #1029)")
{
  using enum FcutEdgeDualMode;
  const std::set<std::string> deficit_basin {"rsv_a"};

  // Exact modes: every cut cuts its trial by V (plus the fact_eps·V
  // margin).  The support is solver-dependent: HiGHS dual simplex prices
  // basin A alone (one cut per phase boundary), CPLEX dual simplex can
  // land on the degenerate bus-balance duals and price every basin, so
  // the support and the cut count are only reported here.
  for (const auto mode : {free_bound, rc_strip}) {
    CAPTURE(enum_name(mode));
    const auto r = run_case(mode);
    MESSAGE(table_row(enum_name(mode), r));
    CHECK(r.feasible);
    REQUIRE_FALSE(r.events.empty());
    WARN(r.events.size() <= 6);
    for (const auto& e : r.events) {
      CAPTURE(e.phase);
      WARN(e.support == deficit_basin);
      CHECK(e.v_gap > 0.0);
      CHECK(e.violation >= e.v_gap * (1.0 - 1e-6));
      CHECK(e.violation <= (e.v_gap * (1.0 + 1e-6)) + 1e-12);
    }
  }

  // Nudge (the default, κ = 0.05): support limited to basin A with every
  // solver, separation ≥ (1 − 2κ)·V.
  for (const double kappa : {0.01, 0.05, 0.1}) {
    for (const auto mode : {nudge, both}) {
      if (mode == both && kappa != 0.05) {
        continue;
      }
      CAPTURE(kappa);
      CAPTURE(enum_name(mode));
      const auto r = run_case(mode, kappa);
      MESSAGE(table_row(std::format("{} k={}", enum_name(mode), kappa), r));
      CHECK(r.feasible);
      REQUIRE_FALSE(r.events.empty());
      for (const auto& e : r.events) {
        CAPTURE(e.phase);
        CHECK(e.support == deficit_basin);
        CHECK(e.violation >= (1.0 - (2.0 * kappa)) * e.v_gap * (1.0 - 1e-6));
      }
    }
  }

  // Legacy: the first cut prices every reservoir parked at emin, and the
  // forward pass needs many more cuts (or stops without progress).  A
  // simplex clone happens to land on the sparse vertex here; the
  // degenerate edge duals show with barrier + crossover (the Colombia
  // forward algorithm), so compare both there.
  const auto legacy = run_case(CaseConfig {
      .mode = off,
      .algorithm = ElasticAlgorithm::barrier,
      .second_pass = ElasticSecondPass::none,
  });
  MESSAGE(table_row("off (barrier)", legacy));
  REQUIRE_FALSE(legacy.events.empty());
  CHECK(legacy.events.front().support.size() >= 4);
  const auto exact = run_case(CaseConfig {
      .mode = free_bound,
      .algorithm = ElasticAlgorithm::barrier,
      .second_pass = ElasticSecondPass::none,
  });
  MESSAGE(table_row("free_bound (barrier)", exact));
  // HiGHS: 47 vs 14 cuts.  CPLEX barrier lands free_bound on the dense
  // bus-balance duals too, so only report it.
  WARN((legacy.events.size() > exact.events.size() || !legacy.feasible));
}

namespace
{

/// T4 of the review: the infeasible phase carries an installed dense
/// feasibility cut Σ x_i ≥ 5 on three states, all parked at emin 0.
/// V depends on every state there, so the dense support is legitimate:
/// the exact modes must keep it (and stay valid), not strip it.
[[nodiscard]] FlatLinearProblem make_t4_lp()
{
  LinearProblem lp("fcut_edge_t4");
  std::vector<ColIndex> deps;
  deps.reserve(3);
  for (int i = 0; i < 3; ++i) {
    deps.push_back(lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 100.0,
        .class_name = "Reservoir",
        .variable_name = "eini",
        .variable_uid = i + 1,
    }));
  }
  SparseRow row {
      .lowb = 5.0,
      .uppb = LinearProblem::DblMax,
      .class_name = "Reservoir",
      .constraint_name = "installed_fcut",
      .variable_uid = 1,
  };
  for (const auto dep : deps) {
    row[dep] = 1.0;
  }
  std::ignore = lp.add_row(std::move(row));
  LpMatrixOptions mopts;
  mopts.scale_objective = 1000.0;
  mopts.equilibration_method = LpEquilibrationMethod::none;
  return lp.flatten(mopts);
}

}  // namespace

TEST_CASE(  // NOLINT
    "elastic fcut edge case - T4 installed dense cut keeps its support")
{
  for (const bool free_bound : {false, true}) {
    for (const bool rc_strip : {false, true}) {
      CAPTURE(free_bound);
      CAPTURE(rc_strip);
      LinearInterface li("", make_t4_lp());
      std::ignore = li.initial_solve();
      REQUIRE(li.is_optimal());
      std::vector<StateVariable> svars;
      svars.reserve(3);
      std::vector<StateVarLink> links;
      for (int i = 0; i < 3; ++i) {
        const auto dep = ColIndex {i};
        li.set_col(dep, 0.0);
        svars.emplace_back(
            StateVariable::LPKey {}, ColIndex {300 + i}, 1.0, LpContext {});
        svars.back().set_col_sol(0.0);
        links.push_back(StateVarLink {
            .source_col = ColIndex {300 + i},
            .dependent_col = dep,
            .target_phase_index = PhaseIndex {1},
            .trial_value = 0.0,
            .source_low = 0.0,
            .source_upp = 100.0,
            .state_var = &svars.back(),
            .uid = Uid {i + 1},
        });
      }
      ElasticCostPolicy policy {
          .model = ElasticCostPolicy::Model::unit,
      };
      policy.uncapped_slacks = true;
      policy.fcut_z_factor = 2.0;
      policy.edge_free_bound = free_bound;
      policy.edge_rc_strip = rc_strip;
      const std::vector<RowIndex> fcut_rows {RowIndex {0}};
      auto elastic_opt = elastic_filter_solve(
          li, links, 1.0, SolverOptions {}, policy, fcut_rows);
      auto& elastic = test_support::require_value(elastic_opt);
      REQUIRE(elastic.solved);
      const double v_gap = elastic.clone.get_obj_value();
      auto res =
          build_elastic_recursive_cut(elastic, links, LpContext {}, 1e-8);
      REQUIRE(res.status == PlpCutStatus::cuts_added);
      const auto& cut = res.cuts.front();
      // Legitimately dense: all three states priced.
      CHECK(cut.cmap.size() == 3);
      for (const double coef : std::views::values(cut.cmap)) {
        CHECK(coef > 0.0);
      }
      // Trial at 0: the violation is the whole intercept.
      CHECK(cut.lowb >= v_gap * (1.0 - 1e-6));
      // Valid on the feasible states x_1 + x_2 + x_3 = 5.
      for (int k = 0; k < 3; ++k) {
        const double lhs = cut.cmap.at(ColIndex {300 + k}) * 5.0;
        CHECK(lhs >= cut.lowb * (1.0 - 1e-6));
      }
    }
  }
}

namespace
{

/// Review G1: F = {x2 − 50·x1 ≥ 5} on a box [0, 10]², trial (0, 4.999).
/// x1 sits on its lower edge and is nudged inside by δ = 1e-4; the
/// repair lowers x1 back to the edge.  With trial-capped slacks
/// (sup ≤ δ) the cap binds and its multiplier can enter σ1 (|σ1| up to
/// 50·c), so the cut may fail to cut its own trial; uncapped slacks keep
/// |σ| ≤ c and the violation at the trial equals V(trial).
[[nodiscard]] FlatLinearProblem make_g1_lp()
{
  LinearProblem lp("fcut_edge_g1");
  const auto x1 = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 10.0,
      .class_name = "Reservoir",
      .variable_name = "eini",
      .variable_uid = 1,
  });
  const auto x2 = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 10.0,
      .class_name = "Reservoir",
      .variable_name = "eini",
      .variable_uid = 2,
  });
  SparseRow row {
      .lowb = 5.0,
      .uppb = LinearProblem::DblMax,
      .class_name = "Reservoir",
      .constraint_name = "coupling",
      .variable_uid = 1,
  };
  row[x1] = -50.0;
  row[x2] = 1.0;
  std::ignore = lp.add_row(std::move(row));
  LpMatrixOptions mopts;
  mopts.scale_objective = 1000.0;
  mopts.equilibration_method = LpEquilibrationMethod::none;
  return lp.flatten(mopts);
}

}  // namespace

TEST_CASE(  // NOLINT
    "elastic fcut edge case - G1 uncapped slacks keep |sigma| <= c")
{
  constexpr double kTrial2 = 4.999;
  LinearInterface li("", make_g1_lp());
  std::ignore = li.initial_solve();
  REQUIRE(li.is_optimal());
  li.set_col(ColIndex {0}, 0.0);
  li.set_col(ColIndex {1}, kTrial2);
  std::vector<StateVariable> svars;
  svars.reserve(2);
  svars.emplace_back(
      StateVariable::LPKey {}, ColIndex {401}, 1.0, LpContext {});
  svars.emplace_back(
      StateVariable::LPKey {}, ColIndex {402}, 1.0, LpContext {});
  svars[0].set_col_sol(0.0);
  svars[1].set_col_sol(kTrial2);
  const std::vector<StateVarLink> links {
      {
          .source_col = ColIndex {401},
          .dependent_col = ColIndex {0},
          .target_phase_index = PhaseIndex {1},
          .trial_value = 0.0,
          .source_low = 0.0,
          .source_upp = 10.0,
          .state_var = svars.data(),
          .uid = Uid {1},
      },
      {
          .source_col = ColIndex {402},
          .dependent_col = ColIndex {1},
          .target_phase_index = PhaseIndex {1},
          .trial_value = kTrial2,
          .source_low = 0.0,
          .source_upp = 10.0,
          .state_var = &svars[1],
          .uid = Uid {2},
      },
  };

  for (const bool rc_strip : {false, true}) {
    CAPTURE(rc_strip);
    ElasticCostPolicy policy {
        .model = ElasticCostPolicy::Model::unit,
    };
    policy.edge_nudge = kElasticEdgeNudge;  // δ = 1e-5 × width 10 = 1e-4
    policy.uncapped_slacks = true;
    policy.edge_rc_strip = rc_strip;
    auto elastic_opt =
        elastic_filter_solve(li, links, 1.0, SolverOptions {}, policy);
    auto& elastic = test_support::require_value(elastic_opt);
    REQUIRE(elastic.solved);
    CHECK(elastic.link_infos[0].trial_nudge == doctest::Approx(1e-4));
    auto res = build_elastic_recursive_cut(elastic, links, LpContext {}, 1e-8);
    REQUIRE(res.status == PlpCutStatus::cuts_added);
    const auto& cut = res.cuts.front();
    const auto coef = [&](int c)
    {
      const auto it = cut.cmap.find(ColIndex {c});
      return it == cut.cmap.end() ? 0.0 : it->second;
    };
    const double c2 = coef(402);  // x2 is raised: σ2 = c
    REQUIRE(c2 > 0.0);
    if (rc_strip) {
      // The stripped cut is the phase row itself: x2 − 50·x1 ≥ 5.
      CHECK(coef(401) == doctest::Approx(-50.0 * c2));
    } else {
      CHECK(std::abs(coef(401)) <= c2 * (1.0 + 1e-6));
    }
    // V(trial) = 1e-3 (raise x2 to 5).  The cut cuts the trial by it.
    const double viol = cut.lowb - (coef(402) * kTrial2);
    CHECK(viol / c2 == doctest::Approx(1e-3).epsilon(1e-3));
  }
}

TEST_CASE(  // NOLINT
    "fcut_box_clip - box maximum per row, minimal joint shift "
    "(internal #1029)")
{
  // Two states, box [0, 10] each.
  std::vector<StateVariable> svars;
  svars.reserve(2);
  std::vector<StateVarLink> links;
  for (int i = 0; i < 2; ++i) {
    svars.emplace_back(
        StateVariable::LPKey {}, ColIndex {500 + i}, 1.0, LpContext {});
    links.push_back(StateVarLink {
        .source_col = ColIndex {500 + i},
        .dependent_col = ColIndex {i},
        .target_phase_index = PhaseIndex {1},
        .source_low = 0.0,
        .source_upp = 10.0,
        .state_var = &svars.back(),
        .uid = Uid {i + 1},
    });
  }
  const auto row = [](double a1, double a2, double low)
  {
    SparseRow r {
        .lowb = low,
        .uppb = LinearProblem::DblMax,
    };
    if (a1 != 0.0) {
      r[ColIndex {500}] = a1;
    }
    if (a2 != 0.0) {
      r[ColIndex {501}] = a2;
    }
    return r;
  };
  const SolverOptions opts {};
  // Feasible over the box [0, 10]²: scan x1 on a fine grid and
  // intersect the x2 intervals the rows leave (the feasible points need
  // not be box vertices once a row is shifted).
  const auto box_feasible = [](std::span<const SparseRow> rows)
  {
    constexpr int kSteps = 10000;
    for (int k = 0; k <= kSteps; ++k) {
      const double x1 = 10.0 * k / kSteps;
      double lo = 0.0;
      double hi = 10.0;
      for (const auto& r : rows) {
        double a1 = 0.0;
        double a2 = 0.0;
        for (const auto& [col, coef] : r.cmap) {
          (col == ColIndex {500} ? a1 : a2) = coef;
        }
        const double need = r.lowb - (a1 * x1);
        if (a2 > 0.0) {
          lo = std::max(lo, need / a2);
        } else if (a2 < 0.0) {
          hi = std::min(hi, need / a2);
        } else if (need > 1e-9) {
          lo = 11.0;  // row unmet at this x1
        }
      }
      if (lo <= hi + 1e-9) {
        return true;
      }
    }
    return false;
  };

  SUBCASE("normal install: rows inside the box are unchanged")
  {
    std::vector rows {row(1.0, 0.0, 5.0), row(0.0, 1.0, 5.0)};
    const auto clip = fcut_box_clip(rows, {}, links, opts);
    CHECK(clip.n_clipped == 0);
    CHECK(clip.n_shifted == 0);
    CHECK(rows[0].lowb == doctest::Approx(5.0));
    CHECK(rows[1].lowb == doctest::Approx(5.0));
  }
  SUBCASE("single row above the box maximum is clipped to it (M < r)")
  {
    std::vector rows {row(1.0, 1.0, 25.0)};
    const auto clip = fcut_box_clip(rows, {}, links, opts);
    CHECK(clip.n_clipped == 1);
    CHECK(rows[0].lowb == doctest::Approx(20.0));
    CHECK(rows[0].cmap.size() == 2);  // the information is kept
    CHECK(clip.residual == doctest::Approx(5.0));
    CHECK(clip.residual_phys == doctest::Approx(2.5));
    CHECK(clip.residual_energy == doctest::Approx(2.5));  // f = 1
  }
  SUBCASE("state_repair per-link bound past emax is clamped to emax")
  {
    std::vector rows {row(1.0, 0.0, 3.0), row(0.0, 2.0, 22.0)};
    const auto clip = fcut_box_clip(rows, {}, links, opts);
    CHECK(clip.n_clipped == 1);
    CHECK(rows[0].lowb == doctest::Approx(3.0));
    CHECK(rows[1].lowb == doctest::Approx(20.0));  // 2·x2 ≥ 2·emax
    CHECK(clip.residual_phys == doctest::Approx(1.0));
  }
  SUBCASE("multi_cut rows box-satisfiable alone, jointly infeasible")
  {
    // x1 + x2 ≥ 15 and x1 − x2 ≥ 8 imply x1 ≥ 11.5 > 10.
    std::vector rows {row(1.0, 1.0, 15.0), row(1.0, -1.0, 8.0)};
    REQUIRE_FALSE(box_feasible(rows));
    const auto clip = fcut_box_clip(rows, {}, links, opts);
    CHECK(clip.n_clipped == 0);
    CHECK(clip.n_shifted >= 1);
    CHECK(clip.joint_shift > 0.0);
    // Both rows kept, now jointly feasible over the box.
    CHECK(rows.size() == 2);
    CHECK(box_feasible(rows));
    // Minimal: x = (10, 5) / (10, 2): weighted shift 1.5 / 2 = 0.75.
    CHECK(clip.joint_shift <= 3.0 + 1e-6);
  }
  SUBCASE("new row shifted against an installed fcut (kept hard)")
  {
    const std::vector installed {row(1.0, 1.0, 15.0)};
    std::vector rows {row(1.0, -1.0, 8.0)};
    const auto clip = fcut_box_clip(rows, installed, links, opts);
    CHECK(clip.n_shifted == 1);
    CHECK(rows[0].lowb == doctest::Approx(5.0));  // x = (10, 5)
    std::vector fine {row(1.0, -1.0, 2.0)};
    const auto none = fcut_box_clip(fine, installed, links, opts);
    CHECK(none.n_shifted == 0);
    CHECK(fine[0].lowb == doctest::Approx(2.0));
  }
}

TEST_CASE(  // NOLINT
    "elastic fcut edge case - box clip: the cut beyond the box is limited "
    "to it, multi_cut installs normally (internal #1029)")
{
  // Basin A also withdraws 15/h in phases 2..5: the requirement climbs
  // back past A's emax (100).  With the box clip every installed row is
  // satisfiable inside its box, a clipped row sits exactly at its box
  // maximum (A at emax), and the residual is logged; without it
  // (legacy `off`) a row above A's box maximum is installed.
  {
    const auto r = run_case(CaseConfig {.mid_withdrawal = 15.0});
    MESSAGE(table_row("clip: dry 15/h", r));
    CHECK(r.log.contains("BOX_CLIPPED"));
    CHECK(all_rows_box_satisfiable(r));
    bool at_box_max = false;
    for (const auto& e : r.events) {
      for (std::size_t k = 0; k < e.rhs.size(); ++k) {
        if (e.rows[k].size() == 1 && e.rows[k][0].first == "rsv_a") {
          at_box_max = at_box_max
              || std::abs(e.rhs[k] - (e.rows[k][0].second * 100.0))
                  <= 1e-9 * std::max(1.0, std::abs(e.rhs[k]));
        }
      }
    }
    CHECK(at_box_max);
    const auto pos = r.log.find("BOX_CLIPPED");
    REQUIRE(pos != std::string::npos);
    const auto line = r.log.substr(pos, r.log.find('\n', pos) - pos);
    MESSAGE(line);
    CHECK(field(line, " residual_phys=") > 0.0);
    CHECK(field(line, " residual_mwh=") > 0.0);
  }
  {
    const auto r = run_case(CaseConfig {
        .box_check = FcutBoxMode::off,
        .mid_withdrawal = 15.0,
    });
    MESSAGE(table_row("off: dry 15/h", r));
    CHECK_FALSE(r.log.contains("BOX_CLIPPED"));
    CHECK_FALSE(all_rows_box_satisfiable(r));
  }
  // multi_cut on the feasible fixture: normal install, forward passes.
  {
    const auto r = run_case(CaseConfig {
        .elastic_mode = ElasticFilterMode::multi_cut,
        .multi_cut_threshold = 0,
    });
    MESSAGE(table_row("multi_cut", r));
    CHECK(r.feasible);
    CHECK(all_rows_box_satisfiable(r));
  }
}

TEST_CASE(  // NOLINT
    "elastic fcut edge case - forward_accept_elastic on the physically "
    "infeasible dry case (internal #1029)")
{
  // Dry 15/h: no state of A's box repairs the late phases, the clipped
  // cut stops making progress.  `never` declares the scene infeasible;
  // `box_clipped` accepts the elastic repair priced at demand_fail_cost
  // x energy factor (1000 $/MWh, no discount, probability 1), the
  // forward pass completes and the penalty is inside the UB.
  const auto never = run_case(CaseConfig {.mid_withdrawal = 15.0});
  MESSAGE(table_row("never: dry", never));
  CHECK_FALSE(never.feasible);
  CHECK_FALSE(never.log.contains("ELASTIC_ACCEPT"));

  for (const auto accept :
       {ForwardAcceptElastic::box_clipped, ForwardAcceptElastic::always})
  {
    CAPTURE(enum_name(accept));
    const auto r = run_case(CaseConfig {
        .mid_withdrawal = 15.0,
        .accept = accept,
    });
    MESSAGE(table_row(enum_name(accept), r));
    CHECK(r.feasible);
    // Physical states only: the repair never stores water above emax.
    CHECK(r.states_in_box);
    double total = 0.0;
    double short_total = 0.0;
    bool box_clipped_seen = false;
    std::size_t pos = 0;
    int n_accept = 0;
    while ((pos = r.log.find("ELASTIC_ACCEPT", pos)) != std::string::npos) {
      const auto line = r.log.substr(pos, r.log.find('\n', pos) - pos);
      pos += line.size();
      ++n_accept;
      MESSAGE(line);
      const double state_pen = field(line, " state_penalty=");
      const double short_pen = field(line, " short_penalty=");
      // penalty = residual (MWh) x price (1000 $/MWh), on each part.
      CHECK(state_pen
            == doctest::Approx(field(line, " moved_mwh=") * 1000.0)
                   .epsilon(1e-6));
      CHECK(short_pen
            == doctest::Approx(field(line, " short_mwh=") * 1000.0)
                   .epsilon(1e-6));
      total += field(line, " penalty=");
      short_total += short_pen;
      if (line.contains("reason=box_clipped")) {
        box_clipped_seen = true;
        // The box cannot hold the requirement: the shortfall sits on
        // the requirement row (an fcut on basin A), named in the log.
        CHECK(short_pen > 0.0);
        CHECK(line.contains("short_rows=fcut["));
        CHECK(line.contains("rsv_a"));
      }
    }
    REQUIRE(n_accept > 0);
    CHECK(short_total > 0.0);
    if (accept == ForwardAcceptElastic::box_clipped) {
      CHECK(box_clipped_seen);
    }
    // The accepted penalties are inside the UB (the LB is untouched).
    CHECK(r.accept_penalty > 0.0);
    CHECK(r.upper_bound >= r.accept_penalty * (1.0 - 1e-9));
    MESSAGE(std::format("UB {:.6g} accepted penalty {:.6g} (log {:.6g})",
                        r.upper_bound,
                        r.accept_penalty,
                        total));
  }
}

TEST_CASE(  // NOLINT
    "elastic fcut edge case - elastic clone: barrier pass 1, second pass "
    "none / crossover / dual (internal #1029)")
{
  using enum FcutEdgeDualMode;
  const std::set<std::string> deficit_basin {"rsv_a"};
  for (const auto pass2 : {ElasticSecondPass::none,
                           ElasticSecondPass::crossover,
                           ElasticSecondPass::dual})
  {
    for (const auto mode : {off, free_bound, rc_strip}) {
      CAPTURE(enum_name(pass2));
      CAPTURE(enum_name(mode));
      const auto r = run_case(CaseConfig {
          .mode = mode,
          .algorithm = ElasticAlgorithm::barrier,
          .second_pass = pass2,
      });
      MESSAGE(table_row(
          std::format("barrier+{}/{}", enum_name(pass2), enum_name(mode)), r));
      REQUIRE_FALSE(r.events.empty());
      CHECK(r.log.contains("algo=barrier"));
      // The forward elastic clone runs barrier + primal crossover: pass 1
      // already ends on a vertex, so no configured pass 2 runs
      // (`elastic_first_pass_is_barrier_crossover`, owner 2026-12-20).
      CHECK_FALSE(r.log.contains("pass2="));
      if (mode != off) {
        CHECK(r.feasible);
        // Known gap (internal #1029): with barrier + crossover the clone's
        // dual vertex can still price the electrically coupled basins
        // (a degenerate bus-balance dual, not a box edge); no pass 2 runs
        // after barrier + crossover.  Recorded, not asserted.
        for (const auto& e : r.events) {
          WARN(e.support == deficit_basin);
        }
      }
    }
  }
}

namespace
{

/// 3-phase chain (internal #1029): reservoir A (eini 50, box [0, 100]),
/// load 25 MW served by A's turbine (1 $/MWh) or a thermal unit
/// (100 $/MWh), 1-hour phases.  Phase 2 has an inflow of 30, phase 3 a
/// mandatory outflow of 70.  The myopic first forward pass draws A to
/// 25 after p1 and 30 after p2, so p3 is infeasible and installs
/// vf_A(p2) >= 70 on p2.  Phase 2 alone is feasible from any state; it
/// becomes infeasible only through that installed cut (25 + 30 < 70),
/// so the elastic clone of p2 must price the incoming state and cut
/// p1's trial with vf_A(p1) >= 40.
constexpr std::string_view kChainJson = R"({
  "options": {
    "method": "sddp",
    "annual_discount_rate": 0.0,
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {
      "use_single_bus": true,
      "scale_objective": 1000.0,
      "demand_fail_cost": 1000.0
    }
  },
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1.0},
      {"uid": 2, "duration": 1.0},
      {"uid": 3, "duration": 1.0}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1},
      {"uid": 2, "first_block": 1, "count_block": 1},
      {"uid": 3, "first_block": 2, "count_block": 1}
    ],
    "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 1},
      {"uid": 2, "first_stage": 1, "count_stage": 1},
      {"uid": 3, "first_stage": 2, "count_stage": 1}
    ]
  },
  "system": {
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [
      {"uid": 1, "name": "load", "bus": "b1", "capacity": 25.0}
    ],
    "generator_array": [
      {"uid": 1, "name": "g_a", "bus": "b1", "gcost": 1.0, "capacity": 100.0},
      {"uid": 2, "name": "thermal", "bus": "b1", "gcost": 100.0,
       "capacity": 100.0}
    ],
    "junction_array": [
      {"uid": 1, "name": "j_a"},
      {"uid": 2, "name": "j_sink", "drain": true}
    ],
    "waterway_array": [
      {"uid": 1, "name": "ww_a", "junction_a": "j_a", "junction_b": "j_sink",
       "fmin": 0.0, "fmax": 100.0}
    ],
    "flow_array": [
      {"uid": 1, "name": "inflow_a", "direction": 1, "junction": "j_a",
       "discharge": [[[0.0], [30.0], [0.0]]]},
      {"uid": 2, "name": "outflow_a", "direction": -1, "junction": "j_a",
       "discharge": [[[0.0], [0.0], [70.0]]]}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv_a", "junction": "j_a", "capacity": 100.0,
       "emin": 0.0, "emax": 100.0, "eini": 50.0, "fmin": -1000.0,
       "fmax": 1000.0, "flow_conversion_rate": 1.0}
    ],
    "turbine_array": [
      {"uid": 1, "name": "tur_a", "waterway": "ww_a", "generator": "g_a",
       "production_factor": 1.0}
    ]
  }
})";

}  // namespace

TEST_CASE(  // NOLINT
    "elastic fcut chain - p2 infeasible only by its installed fcut cuts p1 "
    "(internal #1029)")
{
  PlanningLP plp(test_json::planning_from_json(kChainJson));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.elastic_filter_mode = ElasticFilterMode::elastic_recursive;
  opts.multi_cut_threshold = -1;
  opts.forward_max_attempts = 20;
  opts.forward_fail_stop = false;
  opts.forward_no_progress_stop = true;
  opts.enable_api = false;
  opts.fcut_log = true;
  const auto dir = gtopt::test::unique_test_dir("fcut_chain");
  opts.log_directory = dir.string();
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  const auto log = read_text(dir / std::string {FcutLogWriter::filename});
  CAPTURE(log);
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& ir = results->front();
  CHECK(std::ranges::all_of(ir.scene_feasible,
                            [](auto f) { return f == uint8_t {1}; }));

  const auto events = parse_fcut_log(log);
  // p3 → p2 (the requirement 70), then p2 → p1 through that cut alone.
  const auto p2 = std::ranges::find(events, 2, &FcutEvent::phase);
  REQUIRE(p2 != events.end());
  CHECK(p2->support == std::set<std::string> {"rsv_a"});
  CHECK(p2->v_gap > 0.0);
  CHECK(p2->violation > 0.0);  // the p1 cut cuts p1's trial
  REQUIRE_FALSE(p2->rows.empty());
  REQUIRE_FALSE(p2->rows.front().empty());
  const double coef = p2->rows.front().front().second;
  REQUIRE(coef > 0.0);
  REQUIRE_FALSE(p2->rhs.empty());
  // vf_A(p1) >= 70 − 30 = 40 (plus the fact_eps·V margin).
  CHECK(p2->rhs.front() / coef == doctest::Approx(40.0).epsilon(1e-6));
}

TEST_CASE(  // NOLINT
    "elastic fcut edge case - demand_fail_cost 0 with per-demand fcost: "
    "the accepted repair and the elastic slacks use the demand VOLL")
{
  // Cases converted by an older plp2gtopt carry `demand_fail_cost: 0`
  // and the VOLL on every `Demand.fcost`.  The accept price used to be
  // the raw `demand_fail_cost` (0: every repair free, every fcut relax
  // row skipped) and the elastic slacks fell to the 1 USD/MWh fallback.
  // With the system VOLL both are priced at the per-demand fcost, so the
  // run is the run of the global `demand_fail_cost` of the same value.
  const auto global = run_case(CaseConfig {
      .mid_withdrawal = 15.0,
      .accept = ForwardAcceptElastic::box_clipped,
      .accept_price_from_planning = true,
  });
  const auto per_demand = run_case(CaseConfig {
      .mid_withdrawal = 15.0,
      .accept = ForwardAcceptElastic::box_clipped,
      .demand_fcost = 1000.0,
      .accept_price_from_planning = true,
  });
  MESSAGE(table_row("dfc 1000", global));
  MESSAGE(table_row("fcost 1000", per_demand));

  SUBCASE("global demand_fail_cost 1000: unchanged accept price")
  {
    // Same run as the fixed-price one of the test above.
    const auto fixed = run_case(CaseConfig {
        .mid_withdrawal = 15.0,
        .accept = ForwardAcceptElastic::box_clipped,
    });
    CHECK(global.feasible);
    CHECK(global.accept_penalty > 0.0);
    CHECK(global.upper_bound == doctest::Approx(fixed.upper_bound));
    CHECK(global.accept_penalty == doctest::Approx(fixed.accept_penalty));
  }
  SUBCASE("per-demand fcost: the repair is priced at 1000 USD/MWh")
  {
    CHECK(per_demand.feasible);
    REQUIRE(per_demand.log.contains("ELASTIC_ACCEPT"));
    CHECK(per_demand.accept_penalty > 0.0);
    std::size_t pos = 0;
    while ((pos = per_demand.log.find("ELASTIC_ACCEPT", pos))
           != std::string::npos)
    {
      const auto line =
          per_demand.log.substr(pos, per_demand.log.find('\n', pos) - pos);
      pos += line.size();
      CHECK(field(line, " state_penalty=")
            == doctest::Approx(field(line, " moved_mwh=") * 1000.0)
                   .epsilon(1e-6));
      CHECK(field(line, " short_penalty=")
            == doctest::Approx(field(line, " short_mwh=") * 1000.0)
                   .epsilon(1e-6));
    }
    // Same VOLL, same run: the per-demand case is the global one.
    CHECK(per_demand.upper_bound == doctest::Approx(global.upper_bound));
    CHECK(per_demand.accept_penalty == doctest::Approx(global.accept_penalty));
  }
}
