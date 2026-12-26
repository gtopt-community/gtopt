/**
 * @file      test_feasibility_cut_transfer.cpp
 * @brief     Feasibility-cut transfer: cascade inherit_feasibility_cuts,
 *            typed cut files (CSV / Parquet), boundary feasibility rows,
 * and directory hot-start cut persistence
 * @date      2026-12-09
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

#include <arrow/table.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/future_cost.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_future_cost.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto count_type(std::span<const StoredCut> cuts, CutType type)
    -> int
{
  return static_cast<int>(std::ranges::count_if(
      cuts, [type](const StoredCut& c) { return c.type == type; }));
}

/// Feasibility cuts the forward passes had to build (the elastic filter
/// met a violated hard rule), summed over every iteration.
[[nodiscard]] auto count_feasibility_issues(
    std::span<const SDDPIterationResult> results) -> int
{
  int n = 0;
  for (const auto& r : results) {
    n += r.infeasible_cuts_added;
  }
  return n;
}

[[nodiscard]] auto fcut_base_options() -> SDDPOptions
{
  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 4;
  base.convergence_tol = 1e-6;
  base.apertures = std::vector<Uid> {};
  base.enable_api = false;
  return base;
}

[[nodiscard]] auto fcut_level(std::string name,
                              std::optional<CascadeTransition> tr)
    -> CascadeLevel
{
  return CascadeLevel {
      .name = OptName {std::move(name)},
      .model_options =
          ModelOptions {
              .use_single_bus = OptBool {true},
          },
      .sddp_options =
          CascadeLevelMethod {
              .max_iterations = OptInt {4},
              .apertures = Array<Uid> {},
          },
      .transition = std::move(tr),
  };
}

/// Feasibility issues of a cascade over the forced-infeasibility fixture.
/// @p levels: the level array; the result counts every level.
[[nodiscard]] auto run_fcut_cascade(std::vector<CascadeLevel> levels)
    -> std::pair<int, std::vector<CascadeLevelStats>>
{
  PlanningLP planning_lp(make_forced_infeasibility_planning());
  CascadeOptions cascade;
  cascade.level_array = std::move(levels);
  CascadePlanningMethod solver(fcut_base_options(), std::move(cascade));
  const SolverOptions lp_opts;
  auto result = solver.solve(planning_lp, lp_opts);
  REQUIRE(result.has_value());
  return {
      count_feasibility_issues(solver.all_results()),
      solver.level_stats(),
  };
}

}  // namespace

TEST_CASE("inherit_feasibility_cuts and friends JSON round trip")  // NOLINT
{
  SUBCASE("CascadeTransition")
  {
    const auto tr = daw::json::from_json<CascadeTransition>(
        R"({"inherit_optimality_cuts": 0, "inherit_feasibility_cuts": -1})");
    CHECK(tr.inherit_feasibility_cuts.value_or(0) == -1);
    const auto back =
        daw::json::from_json<CascadeTransition>(daw::json::to_json(tr));
    CHECK(back.inherit_feasibility_cuts.value_or(0) == -1);
    CHECK(back.inherit_optimality_cuts.value_or(9) == 0);

    const auto unset = daw::json::from_json<CascadeTransition>("{}");
    CHECK_FALSE(unset.inherit_feasibility_cuts.has_value());
  }

  SUBCASE("CascadeTransition merge keeps the feasibility mode")
  {
    CascadeTransition a {.inherit_feasibility_cuts = OptInt {3}};
    const CascadeTransition b {.inherit_optimality_cuts = OptInt {-1}};
    a.merge(b);
    CHECK(a.inherit_feasibility_cuts.value_or(0) == 3);
    CHECK(a.inherit_optimality_cuts.value_or(0) == -1);
  }

  SUBCASE("FutureCost.load_feasibility_cuts")
  {
    const auto fc = daw::json::from_json<FutureCost>(
        R"({"uid": 1, "name": "fcf", "load_feasibility_cuts": true})");
    CHECK(fc.load_feasibility_cuts.value_or(false));
    const auto back = daw::json::from_json<FutureCost>(daw::json::to_json(fc));
    CHECK(back.load_feasibility_cuts.value_or(false));
  }

  SUBCASE("sddp_options.hot_start_cuts_persist")
  {
    const auto so = daw::json::from_json<SddpOptions>(
        R"({"hot_start_cuts_persist": false})");
    CHECK_FALSE(so.hot_start_cuts_persist.value_or(true));
    const auto back = daw::json::from_json<SddpOptions>(daw::json::to_json(so));
    CHECK_FALSE(back.hot_start_cuts_persist.value_or(true));
  }
}

TEST_CASE(  // NOLINT
    "Cascade inherit_feasibility_cuts: L1 starts from L0's fcuts")
{
  // Reference: L0 alone (the fixture's fmin forces fcuts on iteration 1).
  const auto [issues_l0, stats_l0] =
      run_fcut_cascade({fcut_level("l0", std::nullopt)});
  CAPTURE(issues_l0);
  REQUIRE(issues_l0 > 0);

  // Control: L1 inherits nothing → its forward pass meets the hard rule
  // again and needs the elastic filter.
  const auto [issues_ctrl, stats_ctrl] = run_fcut_cascade({
      fcut_level("l0", std::nullopt),
      fcut_level("l1",
                 CascadeTransition {
                     .inherit_optimality_cuts = OptInt {0},
                     .inherit_feasibility_cuts = OptInt {0},
                 }),
  });
  CAPTURE(issues_ctrl);
  CHECK(issues_ctrl > issues_l0);

  // Feasibility cuts only: L1 never violates the rule (no elastic slack).
  const auto [issues_feas, stats_feas] = run_fcut_cascade({
      fcut_level("l0", std::nullopt),
      fcut_level("l1",
                 CascadeTransition {
                     .inherit_optimality_cuts = OptInt {0},
                     .inherit_feasibility_cuts = OptInt {-1},
                 }),
  });
  CAPTURE(issues_feas);
  CHECK(issues_feas == issues_l0);
  REQUIRE(stats_feas.size() == 2);
  CHECK(stats_feas[1].inherited.loaded);
  CHECK(stats_feas[1].inherited.installed > 0);

  // Optimality-only inheritance is unchanged: fcuts are not handed over.
  const auto [issues_opt, stats_opt] = run_fcut_cascade({
      fcut_level("l0", std::nullopt),
      fcut_level("l1",
                 CascadeTransition {
                     .inherit_optimality_cuts = OptInt {-1},
                 }),
  });
  REQUIRE(stats_opt.size() == 2);
  CAPTURE(issues_opt);

  // Both types: the hand-off is the disjoint union of the two sets.
  const auto [issues_both, stats_both] = run_fcut_cascade({
      fcut_level("l0", std::nullopt),
      fcut_level("l1",
                 CascadeTransition {
                     .inherit_optimality_cuts = OptInt {-1},
                     .inherit_feasibility_cuts = OptInt {-1},
                 }),
  });
  REQUIRE(stats_both.size() == 2);
  CHECK(stats_both[1].inherited.installed
        == stats_opt[1].inherited.installed
            + stats_feas[1].inherited.installed);
  CHECK(issues_both == issues_l0);
}

TEST_CASE(  // NOLINT
    "Cascade rejects different positive forget counts per cut type")
{
  PlanningLP planning_lp(make_forced_infeasibility_planning());
  CascadeOptions cascade;
  cascade.level_array = {
      fcut_level("l0", std::nullopt),
      fcut_level("l1",
                 CascadeTransition {
                     .inherit_optimality_cuts = OptInt {2},
                     .inherit_feasibility_cuts = OptInt {3},
                 }),
  };
  CascadePlanningMethod solver(fcut_base_options(), std::move(cascade));
  const SolverOptions lp_opts;
  const auto result = solver.solve(planning_lp, lp_opts);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().message.contains("inherit_feasibility_cuts"));
}

TEST_CASE("SDDP cut Parquet round trip keeps both cut types")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("fcut_roundtrip");
  const auto file = (dir / "cuts.parquet").string();

  int n_opt = 0;
  int n_feas = 0;
  {
    PlanningLP plp(make_forced_infeasibility_planning());
    SDDPMethod sddp(plp, fcut_base_options());
    [[maybe_unused]] auto results = sddp.solve();
    const auto cuts = sddp.stored_cuts();
    n_opt = count_type(cuts, CutType::Optimality);
    n_feas = count_type(cuts, CutType::Feasibility);
    REQUIRE(n_feas > 0);
    REQUIRE(save_cuts_parquet(cuts, plp, file).has_value());
  }
  {
    PlanningLP plp(make_forced_infeasibility_planning());
    SDDPMethod sddp(plp, fcut_base_options());
    REQUIRE(sddp.ensure_initialized().has_value());
    const auto loaded = sddp.load_cuts(file);
    REQUIRE(loaded.has_value());
    CHECK(loaded->count == n_opt + n_feas);
    const auto cuts = sddp.stored_cuts();
    CHECK(count_type(cuts, CutType::Optimality) == n_opt);
    CHECK(count_type(cuts, CutType::Feasibility) == n_feas);
    // A feasibility cut carries no α coefficient.
    for (const auto& c : cuts) {
      if (c.type != CutType::Feasibility) {
        continue;
      }
      const auto* alpha = find_alpha_state_var(
          plp.simulation(), first_scene_index(), PhaseIndex {0});
      if (alpha != nullptr) {
        CHECK(std::ranges::none_of(c.coefficients,
                                   [&](const auto& kv)
                                   { return kv.first == alpha->col(); }));
      }
    }
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "Directory hot start stores the loaded cuts ")
{
  const auto dir = gtopt::test::unique_test_dir("hot_start_768");
  const auto file = (dir / sddp_file::combined_cuts).string();
  std::size_t n_saved = 0;
  {
    PlanningLP plp(make_forced_infeasibility_planning());
    SDDPMethod sddp(plp, fcut_base_options());
    [[maybe_unused]] auto results = sddp.solve();
    const auto cuts = sddp.stored_cuts();
    n_saved = cuts.size();
    REQUIRE(n_saved > 0);
    REQUIRE(save_cuts_parquet(cuts, plp, file).has_value());
  }
  // The hot start runs inside `ensure_initialized` (cut_recovery_mode !=
  // none, no cuts_input_file: the directory of the saved files).
  for (const bool persist : {true, false}) {
    CAPTURE(persist);
    PlanningLP plp(make_forced_infeasibility_planning());
    auto opts = fcut_base_options();
    opts.cut_recovery_mode = HotStartMode::replace;
    opts.hot_start_cut_directory = dir.string();
    opts.hot_start_cuts_persist = persist;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.ensure_initialized().has_value());
    const auto stored = sddp.stored_cuts();
    if (persist) {
      CHECK(stored.size() == n_saved);
      CHECK(count_type(stored, CutType::Feasibility) > 0);
    } else {
      CHECK(stored.empty());
    }
  }
  // `append` never stores them: the combined file already holds them.
  {
    PlanningLP plp(make_forced_infeasibility_planning());
    auto opts = fcut_base_options();
    opts.cut_recovery_mode = HotStartMode::append;
    opts.hot_start_cut_directory = dir.string();
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.ensure_initialized().has_value());
    CHECK(sddp.stored_cuts().empty());
  }
  std::filesystem::remove_all(dir);
}

TEST_CASE("Cut CSV type column")  // NOLINT
{
  SUBCASE("parse, write and hash")
  {
    const auto t = cuts::parse_cut_csv(
        "scene,type,rhs,rsv1\n"
        "1,optimality,10,-2\n"
        "1,feasibility,250,-1\n"
        "1,1,5,-1\n"
        "1,,7,-3\n");
    REQUIRE(t.has_value());
    CHECK(t->has_type);
    REQUIRE(t->rows.size() == 4);
    CHECK(t->rows[0].type.value_or(-1) == 0);
    CHECK(t->rows[1].type.value_or(-1) == cuts::cut_row_feasibility);
    CHECK(t->rows[2].type.value_or(-1) == cuts::cut_row_feasibility);
    CHECK_FALSE(t->rows[3].type.has_value());
    CHECK(t->states == std::vector<std::string> {"rsv1"});

    const auto back = cuts::parse_cut_csv(cuts::write_cut_csv(*t));
    REQUIRE(back.has_value());
    CHECK(back->has_type);
    CHECK(cuts::payload_sha256(*back) == cuts::payload_sha256(*t));
  }

  SUBCASE("optimality rows hash as before")
  {
    const auto plain = cuts::parse_cut_csv("scene,rhs,rsv1\n1,10,-2\n");
    const auto typed =
        cuts::parse_cut_csv("scene,type,rhs,rsv1\n1,optimality,10,-2\n");
    REQUIRE(plain.has_value());
    REQUIRE(typed.has_value());
    CHECK(cuts::payload_sha256(*plain) == cuts::payload_sha256(*typed));
    const auto feas =
        cuts::parse_cut_csv("scene,type,rhs,rsv1\n1,feasibility,10,-2\n");
    REQUIRE(feas.has_value());
    CHECK(cuts::payload_sha256(*feas) != cuts::payload_sha256(*plain));
  }

  SUBCASE("bad type is an error")
  {
    const auto t = cuts::parse_cut_csv("scene,type,rhs,rsv1\n1,maybe,10,-2\n");
    CHECK_FALSE(t.has_value());
  }

  SUBCASE("boundary table helpers")
  {
    const auto dir = gtopt::test::unique_test_dir("fcut_csv");
    const auto path = (dir / "cuts.csv").string();
    {
      std::ofstream ofs(path);
      ofs << "iteration,scene,type,rhs,rsv1\n"
             "1,1,optimality,0,0\n"
             "1,1,feasibility,250,-1\n";
    }
    const auto table = read_boundary_cuts_table(path);
    REQUIRE(table.has_value());
    CHECK(boundary_cut_state_start(*(*table)->schema()) == 4);
    const auto flags = boundary_cut_feasibility_flags(**table);
    REQUIRE(flags.has_value());
    CHECK(*flags == std::vector<bool> {false, true});
    // The feasibility row does not count as a plane cut of a scene.
    CHECK(boundary_cut_scene_count(path) == 1);
    const auto stats = boundary_cut_coeff_stats(path);
    CHECK(stats.contains("rsv1"));
    CHECK_FALSE(stats.contains("rhs"));
    std::filesystem::remove_all(dir);
  }

  SUBCASE("leading name column is metadata, not a state variable")
  {
    const auto dir = gtopt::test::unique_test_dir("fcut_csv_name");
    const auto path = (dir / "cuts.csv").string();
    {
      std::ofstream ofs(path);
      ofs << "name,iteration,scene,rhs,rsv\n"
             "bc_1,1,1,200000.0,-150.0\n";
    }
    const auto table = read_boundary_cuts_table(path);
    REQUIRE(table.has_value());
    CHECK(boundary_cut_state_start(*(*table)->schema()) == 4);
    CHECK(boundary_cut_scene_count(path) == 1);
    const auto stats = boundary_cut_coeff_stats(path);
    CHECK(stats.contains("rsv"));
    CHECK_FALSE(stats.contains("name"));
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE(  // NOLINT
    "Boundary feasibility row binds only under load_feasibility_cuts")
{
  const auto dir = gtopt::test::unique_test_dir("boundary_fcut");
  const auto path = (dir / "cuts.csv").string();
  // The phases solve in sequence and the myopic dispatch empties the
  // reservoir; the last phase (24 h, inflow 10/h) can still reach 100.
  constexpr double efin_min = 100.0;
  {
    // α ≥ 0 (optimality, state independent) and efin(rsv1) ≥ 100
    // (feasibility: −(−1)·efin ≥ 100).
    std::ofstream ofs(path);
    ofs << "iteration,scene,type,rhs,rsv1\n"
           "1,1,optimality,0,0\n"
           "1,1,feasibility,"
        << efin_min << ",-1\n";
  }
  const auto solve = [&](std::optional<bool> load_feas)
  {
    auto planning = make_3phase_hydro_planning();
    planning.system.future_cost_array = {
        FutureCost {
            .uid = Uid {1},
            .name = "fcf",
            .cuts_file = path,
            .mean_shift = OptBool {false},
            .mode = BoundaryCutsMode::combined,
            .load_feasibility_cuts = load_feas,
        },
    };
    PlanningLP planning_lp(std::move(planning));
    MonolithicMethod solver;
    auto result = solver.solve(planning_lp, {});
    REQUIRE(result.has_value());
    const auto last_phase = planning_lp.simulation().last_phase_index();
    const auto& li =
        planning_lp.system(first_scene_index(), last_phase).linear_interface();
    return std::pair {li.active_cuts_size(), li.get_obj_value()};
  };

  const auto [n_default, obj_default] = solve(std::nullopt);
  const auto [n_off, obj_off] = solve(false);
  const auto [n_on, obj_on] = solve(true);
  CAPTURE(obj_default);
  CAPTURE(obj_on);
  // Default = off: the feasibility row is skipped, the LP as before.
  CHECK(n_default == 1);
  CHECK(n_off == 1);
  CHECK(obj_off == doctest::Approx(obj_default));
  // On: the row lands without α and keeps water in the reservoir, which
  // the myopic dispatch would otherwise turbine (costlier thermal now).
  CHECK(n_on == 2);
  CHECK(obj_on > obj_default + 1e-6);
  std::filesystem::remove_all(dir);
}
