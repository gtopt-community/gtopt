// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_reduced_levels.cpp
 * @brief     Cascade levels on reduced networks (`CascadeLevel::system_file`)
 *            and per-level output sets (`write_level_outputs`).
 * @date      2026-11-22
 *
 * A 4-bus meshed hydro case is reduced to a 2-node zonal equivalent
 * (buses {1,2} → node 1, {3,4} → node 3; inter-zone lines aggregated by
 * summing capacities; no Kirchhoff, no losses).  That equivalent is a
 * relaxation of the full network, so its Benders cuts are valid lower
 * bounds for the full problem.  The tests pin:
 *
 *  1. a reduced L0 → full L1 cascade transfers cuts (keyed by state
 *     variable class/name/uid, not by column index, even though the two
 *     LPs have different sizes) and converges to the same optimum as an
 *     SDDP run on the full network alone;
 *  2. the reduced level's bound never exceeds the full optimum
 *     (relaxation);
 *  3. `write_level_outputs` leaves a complete output set per
 *     intermediate level plus `cascade_levels.csv`;
 *  4. `lazy_base_build`: a cascade whose level 0 swaps its system never
 *     builds (nor warns about) the full base system up front, and gives
 *     the same bounds as the eager build.
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_model_options.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_lp_runner.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/sddp_cut_transfer.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_registry.hpp>
#include <unistd.h>  // ::getpid()

#include "cascade_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// 4-bus meshed variant of the 3-phase hydro case.
///   bus 1: hydro (80 MW, 5 $/MWh) — bus 2: thermal (50 $/MWh, 200 MW)
///   bus 3: 60 MW load            — bus 4: thermal (30 $/MWh, 40 MW)
/// Lines 1-2, 2-3, 1-3 (100 MW), 3-4 and 2-4 (15 MW), meshed with KVL.
/// The hydro is water-limited, so the cheap bus-4 thermal is wanted at
/// 40 MW but can only export 30 MW — the 2-node relaxation cannot see
/// that limit, the full network can.
auto make_4bus_hydro_planning() -> Planning
{
  auto planning = make_3phase_2bus_hydro_planning();
  auto& sys = planning.system;
  sys.name = "cascade_4bus_hydro";
  sys.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
      {
          .uid = Uid {2},
          .name = "b2",
      },
      {
          .uid = Uid {3},
          .name = "b3",
      },
      {
          .uid = Uid {4},
          .name = "b4",
      },
  };
  sys.generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro_gen",
          .bus = Uid {1},
          .gcost = 5.0,
          .capacity = 80.0,
      },
      {
          .uid = Uid {2},
          .name = "thermal_gen",
          .bus = Uid {2},
          .gcost = 50.0,
          .capacity = 200.0,
      },
      {
          .uid = Uid {3},
          .name = "thermal_b4",
          .bus = Uid {4},
          .gcost = 30.0,
          .capacity = 40.0,
      },
  };
  sys.demand_array = {
      {
          .uid = Uid {1},
          .name = "load1",
          .bus = Uid {3},
          .capacity = 60.0,
      },
  };
  const auto line = [](int uid, int a, int b, double x, double cap)
  {
    return Line {
        .uid = Uid {uid},
        .name = std::format("l{}_{}", a, b),
        .bus_a = Uid {a},
        .bus_b = Uid {b},
        .reactance = x,
        .tmax_ba = cap,
        .tmax_ab = cap,
    };
  };
  sys.line_array = {
      line(1, 1, 2, 0.05, 100.0),
      line(2, 2, 3, 0.05, 100.0),
      line(3, 1, 3, 0.10, 100.0),
      line(4, 3, 4, 0.05, 15.0),
      line(5, 2, 4, 0.05, 15.0),
  };
  return planning;
}

/// Zonal 2-node equivalent of `make_4bus_hydro_planning()` as
/// `gtopt-net reduce --bus-groups` writes it: representatives b1 / b3,
/// one aggregated corridor (lines 2, 3, 5 → 215 MW), components
/// re-pointed; hydro (reservoir, turbine, waterway) untouched, so the
/// state variables match the full network by uid.
auto make_4bus_two_node_system() -> System
{
  auto sys = make_4bus_hydro_planning().system;
  sys.name = "cascade_4bus_hydro_2node";
  sys.bus_array = {
      {
          .uid = Uid {1},
          .name = "b1",
      },
      {
          .uid = Uid {3},
          .name = "b3",
      },
  };
  sys.generator_array[1].bus = Uid {1};  // b2 → b1
  sys.generator_array[2].bus = Uid {3};  // b4 → b3
  sys.line_array = {
      Line {
          .uid = Uid {100001},
          .name = "eq_1_3",
          .bus_a = Uid {1},
          .bus_b = Uid {3},
          .reactance = 0.05,
          .tmax_ba = 215.0,
          .tmax_ab = 215.0,
      },
  };
  return sys;
}

/// Write a Planning carrying only @p sys to a temp JSON file.
auto write_system_file(const System& sys, std::string_view tag)
    -> std::filesystem::path
{
  const auto path = std::filesystem::temp_directory_path()
      / std::format("gtopt_cascade_reduced_{}_{}.json", tag, ::getpid());
  Planning holder {
      .system = sys,
  };
  std::ofstream ofs(path);
  ofs << daw::json::to_json(holder);
  return path;
}

auto base_sddp_opts() -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 40;
  opts.convergence_tol = 1e-5;
  opts.apertures = std::vector<Uid> {};
  return opts;
}

auto level_method(int max_iters) -> CascadeLevelMethod
{
  return CascadeLevelMethod {
      .max_iterations = OptInt {max_iters},
      .apertures = Array<Uid> {},
      .convergence_tol = OptReal {1e-5},
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "Cascade reduced L0 (2-node) -> full L1 reaches the full-network optimum")
{
  // ── Reference: single-level SDDP on the full 4-bus network ──
  double ref_obj = 0.0;
  {
    PlanningLP ref_lp(make_4bus_hydro_planning());
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"full_only"},
            .sddp_options = level_method(30),
        },
    };
    CascadePlanningMethod ref(base_sddp_opts(), std::move(cascade));
    const SolverOptions lp_opts;
    REQUIRE(ref.solve(ref_lp, lp_opts).has_value());
    REQUIRE(ref.level_stats().size() == 1);
    REQUIRE(ref.level_stats()[0].converged);
    ref_obj = ref.level_stats()[0].upper_bound;
  }

  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node");

  PlanningLP planning_lp(make_4bus_hydro_planning());
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0_2node"},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {false},
              },
          .system_file = OptName {reduced_path.string()},
          .sddp_options = level_method(30),
      },
      CascadeLevel {
          .name = OptName {"L1_full"},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {true},
              },
          .sddp_options = level_method(30),
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };

  CascadePlanningMethod solver(base_sddp_opts(), std::move(cascade));
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
  REQUIRE(solver.level_stats().size() == 2);
  const auto& s0 = solver.level_stats()[0];
  const auto& s1 = solver.level_stats()[1];

  // Reduced level built cuts and is a relaxation of the full network.
  CHECK(s0.cuts_added > 0);
  CHECK(s0.converged);
  CHECK(s0.lower_bound <= (ref_obj * (1.0 + 1e-6)) + 1e-6);

  // Full level, seeded with the reduced cuts, lands on the full optimum.
  CHECK(s1.converged);
  CHECK(s1.upper_bound == doctest::Approx(ref_obj).epsilon(1e-4));
  CHECK(s1.lower_bound == doctest::Approx(ref_obj).epsilon(1e-4));
  // The full network is genuinely more expensive than its 2-node
  // relaxation here (the 15 MW lines out of bus 4 bind) —
  // otherwise this test would not exercise a real topology change.
  CHECK(ref_obj > s0.upper_bound * (1.0 + 1e-6));

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
}

TEST_CASE("Cascade level names must be one safe path component")  // NOLINT
{
  // An intermediate level writes into `<output>/<level name>/`: an
  // absolute or `..` name escaped the output directory.
  for (const auto* const bad : {"../escape", "/tmp/abs", "a/b", ".", ".."}) {
    CAPTURE(bad);
    const CascadeLevel lvl {.name = OptName {bad}};
    const auto err = cascade_level_name_error(lvl, 3);
    REQUIRE(err.has_value());
    CHECK(err.value_or("").contains("level_array[3].name"));
  }
  // Characters a file system forbids are not an error on any platform:
  // the level directory replaces them (#988, cascade_level_dir_name).
  for (const auto* const ok : {"L0 \"q\"",
                               "a:b",
                               "a*",
                               "a?",
                               "a|b",
                               "a<b",
                               "a>b",
                               "lvl.",
                               "lvl ",
                               "CON",
                               "LPT9.txt"})
  {
    CAPTURE(ok);
    const CascadeLevel lvl {.name = OptName {ok}};
    CHECK_FALSE(cascade_level_name_error(lvl, 0).has_value());
  }
  CHECK_FALSE(cascade_level_name_error(CascadeLevel {}, 0).has_value());
  CHECK_FALSE(
      cascade_level_name_error(CascadeLevel {.name = OptName {"L0 2node"}}, 0)
          .has_value());

  // The cascade refuses the level before anything is solved or written.
  const auto out_dir = std::filesystem::temp_directory_path()
      / std::format("gtopt_cascade_bad_name_{}", ::getpid());
  auto planning = make_4bus_hydro_planning();
  planning.options.output_directory = out_dir.string();
  PlanningLP planning_lp(std::move(planning));
  CascadeOptions cascade;
  cascade.write_level_outputs = OptBool {true};
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"../escape"},
          .sddp_options = level_method(10),
      },
      CascadeLevel {
          .name = OptName {"L1_full"},
          .sddp_options = level_method(10),
      },
  };
  CascadePlanningMethod solver(base_sddp_opts(), std::move(cascade));
  const SolverOptions lp_opts;
  bool failed = false;
  try {
    failed = !solver.solve(planning_lp, lp_opts).has_value();
  } catch (const std::invalid_argument&) {
    failed = true;
  }
  CHECK(failed);
  CHECK_FALSE(std::filesystem::exists(out_dir.parent_path() / "escape"));
  std::error_code ec;
  std::filesystem::remove_all(out_dir, ec);
}

namespace
{
/// Level name of the write_level_outputs test, its JSON form and its
/// portable sub-directory (#988: the quotes become `_` on every
/// platform, Windows forbids them in a file name).
constexpr std::string_view k_quoted_level = R"(L0_2node "q")";
constexpr std::string_view k_quoted_level_json = R"("name": "L0_2node \"q\"",)";
constexpr std::string_view k_quoted_level_dir = "L0_2node _q_";
}  // namespace

TEST_CASE("Cascade write_level_outputs: one output set per level")  // NOLINT
{
  const auto out_dir = std::filesystem::temp_directory_path()
      / std::format("gtopt_cascade_level_out_{}", ::getpid());
  std::filesystem::remove_all(out_dir);

  auto planning = make_4bus_hydro_planning();
  planning.options.output_directory = out_dir.string();
  PlanningLP planning_lp(std::move(planning));

  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node_out");

  auto sddp_opts = base_sddp_opts();
  sddp_opts.cuts_output_file =
      (out_dir / "cuts" / "sddp_cuts.parquet").string();
  sddp_opts.enable_api = true;
  sddp_opts.api_status_file = (out_dir / "solver_status.json").string();

  CascadeOptions cascade;
  cascade.write_level_outputs = OptBool {true};
  cascade.level_array = {
      CascadeLevel {
          // A quote in the name: level_summary.json must escape it, and
          // the level's sub-directory replaces it (#988).
          .name = OptName {k_quoted_level},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {false},
              },
          .system_file = OptName {reduced_path.string()},
          .sddp_options = level_method(10),
      },
      CascadeLevel {
          .name = OptName {"L1_full"},
          .sddp_options = level_method(10),
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };

  CascadePlanningMethod solver(std::move(sddp_opts), std::move(cascade));
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
  REQUIRE(solver.level_stats().size() == 2);
  planning_lp.write_out();

  const auto l0 = out_dir / k_quoted_level_dir;
  CHECK_FALSE(std::filesystem::exists(out_dir / k_quoted_level));
  CHECK(std::filesystem::exists(l0 / "solution.csv"));
  CHECK(std::filesystem::exists(l0 / "level_summary.json"));
  CHECK(std::filesystem::exists(l0 / "solver_status.json"));
  CHECK(std::filesystem::is_directory(l0 / "Generator"));
  CHECK(std::filesystem::is_directory(l0 / "cuts"));
  CHECK_FALSE(std::filesystem::is_empty(l0 / "cuts"));
  // The reduced level's line output carries the aggregated corridor.
  CHECK(std::filesystem::is_directory(l0 / "Line"));

  // Final level writes to the base directory, as without the option.
  CHECK(std::filesystem::exists(out_dir / "solution.csv"));
  CHECK(std::filesystem::is_directory(out_dir / "Generator"));
  CHECK_FALSE(std::filesystem::exists(out_dir / "L1_full" / "solution.csv"));
  CHECK(planning_lp.options().output_directory() == out_dir.string());

  // Cascade-wide summary: header + one row per level.
  std::ifstream csv(out_dir / "cascade_levels.csv");
  REQUIRE(csv.is_open());
  int n_lines = 0;
  std::string last_row;
  for (std::string row; std::getline(csv, row);) {
    if (n_lines == 0) {
      CHECK(row.contains("inherited_installed,inherited_lost"));
    }
    last_row = row;
    ++n_lines;
  }
  CHECK(n_lines == 3);
  // L1 inherited every cut by uid (identity): no loss, check passed.
  CHECK(last_row.ends_with(",0,0,0"));

  // The first level inherited nothing: `inherited_cuts` is null.
  std::ifstream l0_summary(l0 / "level_summary.json");
  const std::string l0_json {std::istreambuf_iterator<char> {l0_summary}, {}};
  CHECK(l0_json.contains("\"inherited_cuts\": null"));
  CHECK(l0_json.contains(k_quoted_level_json));

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
  std::filesystem::remove_all(out_dir, ec);
}

TEST_CASE(  // NOLINT
    "Cascade write_level_outputs: a failed level_summary.json is recorded")
{
  // level_summary.json goes through write_file_atomic: when it cannot be
  // written (here its path is an occupied directory) the failure is
  // recorded for the run result, the solve and the other outputs carry
  // on, and no temporary is left behind.
  const auto out_dir = std::filesystem::temp_directory_path()
      / std::format("gtopt_cascade_level_summary_fail_{}", ::getpid());
  std::filesystem::remove_all(out_dir);
  const auto l0 = out_dir / "L0_2node";
  std::filesystem::create_directories(l0 / "level_summary.json" / "occupied");

  auto planning = make_4bus_hydro_planning();
  planning.options.output_directory = out_dir.string();
  PlanningLP planning_lp(std::move(planning));
  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node_sumfail");

  CascadeOptions cascade;
  cascade.write_level_outputs = OptBool {true};
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0_2node"},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {false},
              },
          .system_file = OptName {reduced_path.string()},
          .sddp_options = level_method(10),
      },
      CascadeLevel {
          .name = OptName {"L1_full"},
          .sddp_options = level_method(10),
      },
  };

  reset_output_write_failures();
  CascadePlanningMethod solver(base_sddp_opts(), std::move(cascade));
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(planning_lp, lp_opts).has_value());

  CHECK(std::filesystem::exists(l0 / "solution.csv"));
  CHECK(std::filesystem::is_directory(l0 / "level_summary.json" / "occupied"));
  REQUIRE(output_write_failure_count() >= 1);
  const auto failures = output_write_failures();
  CHECK(std::ranges::any_of(failures,
                            [](const std::string& f)
                            {
                              return f.starts_with("level_summary.json")
                                  && f.contains("cannot rename");
                            }));
  for (const auto& e : std::filesystem::directory_iterator(l0)) {
    CHECK(e.path().extension() != ".tmp");
  }
  reset_output_write_failures();

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
  std::filesystem::remove_all(out_dir, ec);
}

// ── Per-level cut input file (`CascadeLevel.sddp_options.cuts_input_file`)
//
// Cuts of a full-network SDDP run are valid lower bounds for the full
// final level but over-tighten the reduced (2-node) relaxation.  The
// per-level file loads into its own level only, next to the inherited
// cuts; the base `cuts_input_file` keeps going to every level (and
// warns at a reduced level), unless the level overrides it.

namespace
{

/// Train SDDP on the full 4-bus network and save its cuts.  Returns the
/// cut file and the full-network optimum.
auto train_full_network_cuts(const std::filesystem::path& dir)
    -> std::pair<std::filesystem::path, double>
{
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto file = dir / "full_cuts.parquet";
  PlanningLP plp(make_4bus_hydro_planning());
  auto opts = base_sddp_opts();
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  auto res = sddp.solve();
  REQUIRE(res.has_value());
  REQUIRE_FALSE(res->empty());
  REQUIRE(res->back().converged);
  REQUIRE(sddp.num_stored_cuts() > 0);
  REQUIRE(sddp.save_cuts(file.string()).has_value());
  REQUIRE(std::filesystem::exists(file));
  return {file, res->back().upper_bound};
}

/// Reduced L0 (2-node, `system_file`) → full L1 inheriting every cut.
auto reduced_then_full(const std::filesystem::path& reduced_path,
                       std::optional<std::string> l0_file,
                       std::optional<std::string> l1_file) -> CascadeOptions
{
  auto l0 = level_method(30);
  l0.cuts_input_file = std::move(l0_file);
  auto l1 = level_method(30);
  l1.cuts_input_file = std::move(l1_file);
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0_2node"},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {false},
              },
          .system_file = OptName {reduced_path.string()},
          .sddp_options = std::move(l0),
      },
      CascadeLevel {
          .name = OptName {"L1_full"},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {true},
              },
          .sddp_options = std::move(l1),
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };
  return cascade;
}

}  // namespace

TEST_CASE(  // NOLINT
    "Cascade per-level cuts_input_file loads into its level only")
{
  const auto dir =
      gtopt::test::unique_test_dir("cascade_level_cuts_input_final");
  const auto [cuts_file, ref_obj] = train_full_network_cuts(dir);
  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node_cutsin");

  // Same cascade without any cut file: the relaxed optimum of L0.
  double relaxed_obj = 0.0;
  {
    PlanningLP plp(make_4bus_hydro_planning());
    CascadePlanningMethod plain(
        base_sddp_opts(),
        reduced_then_full(reduced_path, std::nullopt, std::nullopt));
    REQUIRE(plain.solve(plp, SolverOptions {}).has_value());
    REQUIRE(plain.level_stats().size() == 2);
    CHECK(plain.level_stats()[0].input_cuts == 0);
    CHECK(plain.level_stats()[1].input_cuts == 0);
    relaxed_obj = plain.level_stats()[0].upper_bound;
  }
  REQUIRE(ref_obj > relaxed_obj * (1.0 + 1e-6));

  PlanningLP planning_lp(make_4bus_hydro_planning());
  CascadePlanningMethod solver(
      base_sddp_opts(),
      reduced_then_full(reduced_path, std::nullopt, cuts_file.string()));
  REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
  REQUIRE(solver.level_stats().size() == 2);
  const auto& s0 = solver.level_stats()[0];
  const auto& s1 = solver.level_stats()[1];

  // L0 never saw the full-network cuts: still a relaxation.
  CHECK(s0.input_cuts == 0);
  CHECK(s0.lower_bound <= (relaxed_obj * (1.0 + 1e-6)) + 1e-6);

  // L1 holds both sets: inherited from L0 AND its own file, installed
  // under distinct cut keys (no duplicate rows / labels), and its bound
  // is the full optimum (neither set over-tightens the full network).
  CHECK(s1.input_cuts > 0);
  CHECK(s1.inherited.loaded);
  CHECK(s1.inherited.installed > 0);
  CHECK(s1.converged);
  CHECK(s1.lower_bound == doctest::Approx(ref_obj).epsilon(1e-4));
  CHECK(s1.upper_bound == doctest::Approx(ref_obj).epsilon(1e-4));

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "Cascade base cuts_input_file still loads at every level")
{
  const auto dir =
      gtopt::test::unique_test_dir("cascade_level_cuts_input_base");
  const auto [cuts_file, ref_obj] = train_full_network_cuts(dir);
  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node_cutsin_base");

  double relaxed_obj = 0.0;
  {
    PlanningLP plp(make_4bus_hydro_planning());
    CascadePlanningMethod plain(
        base_sddp_opts(),
        reduced_then_full(reduced_path, std::nullopt, std::nullopt));
    REQUIRE(plain.solve(plp, SolverOptions {}).has_value());
    relaxed_obj = plain.level_stats().front().upper_bound;
  }

  // Cuts in the file (all of them install on this case).
  int n_file_cuts = 0;
  {
    PlanningLP plp(make_4bus_hydro_planning());
    SDDPMethod probe(plp, base_sddp_opts());
    REQUIRE(probe.ensure_initialized().has_value());
    auto loaded = probe.load_cuts(cuts_file.string());
    REQUIRE(loaded.has_value());
    n_file_cuts = loaded->count;
    REQUIRE(n_file_cuts > 0);
  }

  // The base hot-start file loads under recovery_mode >= cuts (the CLI
  // `--recover`), exactly as for a single SDDP run.
  auto base = base_sddp_opts();
  base.cuts_input_file = cuts_file.string();
  base.recovery_mode = RecoveryMode::cuts;

  SUBCASE("copied into the reduced L0 too (warned): over-tightens it")
  {
    PlanningLP plp(make_4bus_hydro_planning());
    auto cascade = reduced_then_full(reduced_path, std::nullopt, std::nullopt);
    CascadePlanningMethod solver(base, std::move(cascade));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    REQUIRE(solver.level_stats().size() == 2);
    const auto& s0 = solver.level_stats()[0];
    // Not a per-level load, but the full-network cuts lift the
    // relaxation's bound above its own optimum (why the warning exists).
    CHECK(s0.input_cuts == 0);
    CHECK(s0.lower_bound > relaxed_obj * (1.0 + 1e-6));

    // L1 (full) reloads the base file through its hot start AND inherits
    // L0's copies of the same cuts under the same keys: those are skipped,
    // not installed twice.
    const auto& s1 = solver.level_stats()[1];
    REQUIRE(s1.inherited.loaded);
    CHECK(s1.inherited.duplicates_skipped == n_file_cuts);
    CHECK(s1.inherited.installed > 0);  // L0's own cuts still transfer
  }

  SUBCASE("a level's own cuts_input_file = \"\" keeps the base file out")
  {
    PlanningLP plp(make_4bus_hydro_planning());
    CascadePlanningMethod solver(
        base, reduced_then_full(reduced_path, std::string {}, std::nullopt));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    REQUIRE(solver.level_stats().size() == 2);
    const auto& s0 = solver.level_stats()[0];
    const auto& s1 = solver.level_stats()[1];
    CHECK(s0.input_cuts == 0);
    CHECK(s0.lower_bound <= (relaxed_obj * (1.0 + 1e-6)) + 1e-6);
    // L1 still gets the base file (through the SDDP hot start).
    CHECK(s1.converged);
    CHECK(s1.lower_bound == doctest::Approx(ref_obj).epsilon(1e-4));
  }

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "Cascade per-level cuts_input_file: a missing file fails before L0")
{
  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node_cutsin_bad");
  const auto missing =
      gtopt::test::unique_test_path("no_such_cuts") / "cuts.parquet";

  PlanningLP planning_lp(make_4bus_hydro_planning());
  CascadePlanningMethod solver(
      base_sddp_opts(),
      reduced_then_full(reduced_path, std::nullopt, missing.string()));
  auto res = solver.solve(planning_lp, SolverOptions {});
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().code == ErrorCode::FileIOError);
  CHECK(res.error().message.contains("level_array[1]"));
  CHECK(res.error().message.contains("cuts_input_file"));
  CHECK(res.error().message.contains(missing.string()));
  // Refused up front: no level ran.
  CHECK(solver.level_stats().empty());

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
}

TEST_CASE(  // NOLINT
    "CutLoadOptions::iteration_shift gives a second load distinct cut keys")
{
  const auto dir = gtopt::test::unique_test_dir("cascade_cuts_shift");
  const auto [cuts_file, ref_obj] = train_full_network_cuts(dir);
  CHECK(ref_obj > 0.0);

  PlanningLP plp(make_4bus_hydro_planning());
  auto opts = base_sddp_opts();
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  REQUIRE(sddp.ensure_initialized().has_value());

  auto first = sddp.load_cuts(cuts_file.string());
  REQUIRE(first.has_value());
  REQUIRE(first->count > 0);
  const auto n_first = sddp.num_stored_cuts();
  const auto shift = sddp.iteration_offset();
  CHECK(shift > first->max_iteration);

  // The same file again, shifted past the first load: every cut lands
  // under a new iteration index (no CutKey / row-label collision).
  auto second = sddp.load_cuts(cuts_file.string(),
                               CutLoadOptions {
                                   .iteration_shift = shift,
                               });
  REQUIRE(second.has_value());
  CHECK(second->count == first->count);
  CHECK(second->max_iteration == first->max_iteration + shift);
  CHECK(sddp.num_stored_cuts() == 2 * n_first);
  CHECK(sddp.iteration_offset() > second->max_iteration);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "Cascade per-level cuts_input_file is not reloaded when inherited")
{
  const auto dir = gtopt::test::unique_test_dir("cascade_cuts_inherited");
  const auto [cuts_file, ref_obj] = train_full_network_cuts(dir);

  // Two full-network levels naming the same file.
  const auto run = [&](OptInt inherit) -> std::vector<CascadeLevelStats>
  {
    auto l0 = level_method(10);
    l0.cuts_input_file = cuts_file.string();
    auto l1 = level_method(10);
    l1.cuts_input_file = cuts_file.string();
    CascadeOptions cascade;
    cascade.level_array = {
        CascadeLevel {
            .name = OptName {"L0"},
            .sddp_options = std::move(l0),
        },
        CascadeLevel {
            .name = OptName {"L1"},
            .sddp_options = std::move(l1),
            .transition =
                CascadeTransition {
                    .inherit_optimality_cuts = inherit,
                },
        },
    };
    PlanningLP plp(make_4bus_hydro_planning());
    CascadePlanningMethod solver(base_sddp_opts(), std::move(cascade));
    REQUIRE(solver.solve(plp, SolverOptions {}).has_value());
    return solver.level_stats();
  };

  SUBCASE("kept inherited cuts (-1): L1 does not install the file twice")
  {
    const auto stats = run(OptInt {-1});
    REQUIRE(stats.size() == 2);
    CHECK(stats[0].input_cuts > 0);
    CHECK(stats[1].input_cuts == 0);
    CHECK(stats[1].inherited.installed >= stats[0].input_cuts);
    CHECK(stats[1].lower_bound == doctest::Approx(ref_obj).epsilon(1e-4));
  }

  SUBCASE("no inheritance (0): L1 loads the file itself")
  {
    const auto stats = run(OptInt {0});
    REQUIRE(stats.size() == 2);
    CHECK(stats[0].input_cuts > 0);
    CHECK(stats[1].input_cuts == stats[0].input_cuts);
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "CutLoadOptions::skip_keys does not install an already-installed cut")
{
  const auto dir = gtopt::test::unique_test_dir("cascade_cuts_skip_keys");
  const auto [cuts_file, ref_obj] = train_full_network_cuts(dir);
  CHECK(ref_obj > 0.0);

  PlanningLP plp(make_4bus_hydro_planning());
  SDDPMethod sddp(plp, base_sddp_opts());
  REQUIRE(sddp.ensure_initialized().has_value());
  const auto lp_rows = [&]
  {
    std::size_t rows = 0;
    const auto& sim = plp.simulation();
    const auto num_phases = static_cast<Index>(sim.phases().size());
    for (Index pi = 0; pi < num_phases; ++pi) {
      rows += plp.system(SceneIndex {0}, PhaseIndex {pi})
                  .linear_interface()
                  .get_numrows();
    }
    return rows;
  };

  auto first = sddp.load_cuts(cuts_file.string());
  REQUIRE(first.has_value());
  REQUIRE(first->count > 0);
  const auto n_stored = sddp.num_stored_cuts();
  const auto rows_after_first = lp_rows();

  // The same file again, skipping the keys already installed: no row
  // is added, every row is counted as a skipped duplicate (not lost).
  const auto installed = sddp.cut_manager().stored_cut_keys_since({});
  auto second = sddp.load_cuts(cuts_file.string(),
                               CutLoadOptions {
                                   .skip_keys = &installed,
                               });
  REQUIRE(second.has_value());
  CHECK(second->count == 0);
  CHECK(second->duplicates_skipped == first->count);
  CHECK(second->cuts_lost() == 0);
  CHECK(sddp.num_stored_cuts() == n_stored);
  CHECK(lp_rows() == rows_after_first);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// ─── Lazy base build (cascade_options.lazy_base_build) ──────────────────────

namespace
{

/// Two-level cascade: reduced L0 (2-node `system_file`, no Kirchhoff) →
/// full L1 inheriting every cut.
auto lazy_two_level_cascade(const std::filesystem::path& reduced_path)
    -> CascadeOptions
{
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0_2node"},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {false},
              },
          .system_file = OptName {reduced_path.string()},
          .sddp_options = level_method(30),
      },
      CascadeLevel {
          .name = OptName {"L1_full"},
          .model_options =
              ModelOptions {
                  .use_kirchhoff = OptBool {true},
              },
          .sddp_options = level_method(30),
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {-1},
              },
      },
  };
  return cascade;
}

/// The 4-bus case plus a zero-reactance b1-b2 line: validating the full
/// system logs one `zero-impedance tie` warning per build, so the log
/// counts how often the full system was built.
auto make_4bus_hydro_planning_with_tie() -> Planning
{
  auto planning = make_4bus_hydro_planning();
  planning.system.line_array.push_back(Line {
      .uid = Uid {6},
      .name = "tie_1_2",
      .bus_a = Uid {1},
      .bus_b = Uid {2},
      .reactance = 0.0,
      .tmax_ba = 100.0,
      .tmax_ab = 100.0,
  });
  return planning;
}

auto count_containing(const std::vector<std::string>& msgs,
                      std::string_view needle) -> std::size_t
{
  return static_cast<std::size_t>(std::ranges::count_if(
      msgs, [needle](const std::string& m) { return m.contains(needle); }));
}

/// Index of the first message containing @p needle (msgs.size() if none).
auto first_containing(const std::vector<std::string>& msgs,
                      std::string_view needle) -> std::size_t
{
  const auto it = std::ranges::find_if(
      msgs, [needle](const std::string& m) { return m.contains(needle); });
  return static_cast<std::size_t>(std::distance(msgs.begin(), it));
}

/// Runner-level cascade case on the tie-line 4-bus system, written to
/// @p out_dir; @p eager sets `lazy_base_build = false` (else unset: the
/// default, lazy).
auto lazy_runner_planning(const std::filesystem::path& out_dir,
                          CascadeOptions cascade,
                          bool eager) -> Planning
{
  std::filesystem::create_directories(out_dir);
  auto planning = make_4bus_hydro_planning_with_tie();
  planning.options.method = MethodType::cascade;
  planning.options.output_directory = out_dir.string();
  planning.options.sddp_options.max_iterations = OptInt {80};
  planning.options.sddp_options.convergence_tol = OptReal {1e-5};
  planning.options.sddp_options.apertures = Array<Uid> {};
  if (eager) {
    cascade.lazy_base_build = OptBool {false};
  }
  planning.options.cascade_options = std::move(cascade);
  return planning;
}

/// One-phase cascade case (a cascade with one phase crashed): 1 bus, 1
/// stage of 2 blocks (1 h + 2 h), one phase.  g1 10 USD/MWh (30 MW) and
/// g2 40 USD/MWh (200 MW) serve a 50 MW load: per hour
/// 30 MW * 10 USD/MWh + 20 MW * 40 USD/MWh = 1100 USD/h, over 3 h
/// = 3300 USD.
constexpr double kC1pObjectiveUsd = 3300.0;

constexpr std::string_view kC1pSystemJson = R"({
    "name": "c1p",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": "b1", "pmax": 30, "gcost": 10},
      {"uid": 2, "name": "g2", "bus": "b1", "pmax": 200, "gcost": 40}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}]
  })";

/// The planning: @p method, one phase, 2 cascade levels, level 0 on its
/// own `system_file` (a copy of the system).  Before the fix the runner
/// deferred the base cells and the monolithic fallback crashed on them.
[[nodiscard]] std::string c1p_planning_json(
    const std::filesystem::path& input_dir,
    const std::filesystem::path& output_dir,
    std::string_view method)
{
  return std::format(R"({{
  "options": {{
    "input_directory": "{}",
    "output_directory": "{}",
    "output_format": "csv",
    "output_compression": "uncompressed",
    "method": "{}",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000,
      "scale_objective": 1
    }},
    "cascade_options": {{"level_array": [
      {{"uid": 1, "name": "L0", "system_file": "L0.json",
       "sddp_options": {{"max_iterations": 3}}}},
      {{"uid": 2, "name": "L1", "sddp_options": {{"max_iterations": 3}}}}
    ]}}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 2}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1}}],
    "phase_array": [{{"uid": 1, "first_stage": 0, "count_stage": 1}}]
  }},
  "system": {}
}})",
                     input_dir.generic_string(),
                     output_dir.generic_string(),
                     method,
                     kC1pSystemJson);
}

void c1p_write_text(const std::filesystem::path& path, std::string_view text)
{
  std::ofstream ofs(path);
  ofs << text;
  REQUIRE(ofs.good());
}

/// `obj_value` of the first row of `solution.csv` in @p out_dir.
[[nodiscard]] double c1p_solution_obj(const std::filesystem::path& out_dir)
{
  auto table = read_csv_table_file(out_dir / "solution.csv");
  REQUIRE(table.has_value());
  const auto tbl = table.value_or(nullptr);
  REQUIRE(tbl != nullptr);
  REQUIRE(tbl->num_rows() >= 1);
  const auto obj = tbl->GetColumnByName("obj_value");
  REQUIRE(obj != nullptr);
  return test_helpers::chunk_value_at(obj->chunk(0), 0);
}

}  // namespace

TEST_CASE(  // NOLINT
    "cascade_deferred_base_reason: when level 0 never reuses the base")
{
  PlanningOptions opts;
  opts.method = MethodType::cascade;

  SUBCASE("no levels, or level 0 on the base system: the base is reused")
  {
    CHECK_FALSE(cascade_deferred_base_reason(opts, 2).has_value());
    opts.cascade_options.level_array = {
        CascadeLevel {.name = OptName {"L0"}},
        CascadeLevel {.system_file = OptName {"L1.json"}},
    };
    CHECK_FALSE(cascade_deferred_base_reason(opts, 2).has_value());
    // an empty system_file is no swap
    opts.cascade_options.level_array[0].system_file = OptName {""};
    CHECK_FALSE(cascade_deferred_base_reason(opts, 2).has_value());
  }

  SUBCASE("level 0 swaps in its own system_file")
  {
    opts.cascade_options.level_array = {
        CascadeLevel {
            .name = OptName {"L0_2node"},
            .system_file = OptName {"L0.json"},
        },
    };
    const auto reason = cascade_deferred_base_reason(opts, 2).value_or("");
    CHECK(reason.contains("L0_2node"));
    CHECK(reason.contains("L0.json"));

    // the option off, or not a cascade: the eager build
    opts.cascade_options.lazy_base_build = OptBool {false};
    CHECK_FALSE(cascade_deferred_base_reason(opts, 2).has_value());
    opts.cascade_options.lazy_base_build = OptBool {true};
    CHECK(cascade_deferred_base_reason(opts, 2).has_value());
    opts.method = MethodType::sddp;
    CHECK_FALSE(cascade_deferred_base_reason(opts, 2).has_value());
    opts.method.reset();
    CHECK_FALSE(cascade_deferred_base_reason(opts, 2).has_value());
  }

  SUBCASE("level 0 inactive (unnamed: default label)")
  {
    opts.cascade_options.level_array = {
        CascadeLevel {.active = OptBool {false}},
        CascadeLevel {.name = OptName {"L1"}},
    };
    const auto reason = cascade_deferred_base_reason(opts, 2).value_or("");
    CHECK(reason.contains("inactive"));
    CHECK(reason.contains("level"));
  }
}

TEST_CASE(  // NOLINT
    "cascade_deferred_base_reason: a one-phase cascade runs monolithic")
{
  PlanningOptions opts;
  opts.method = MethodType::cascade;
  opts.cascade_options.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .system_file = OptName {"L0.json"},
      },
      CascadeLevel {.name = OptName {"L1"}},
  };

  // the shared rule: fewer than 2 phases -> monolithic; 0 = unknown
  CHECK(multi_phase_method_runs_monolithic(1));
  CHECK_FALSE(multi_phase_method_runs_monolithic(2));
  CHECK_FALSE(multi_phase_method_runs_monolithic(0));
  // an empty phase_array is one default phase
  CHECK(effective_num_phases(0) == 1);
  CHECK(effective_num_phases(1) == 1);
  CHECK(effective_num_phases(3) == 3);

  // one phase: the monolithic fallback needs the base cells, no defer
  CHECK_FALSE(cascade_deferred_base_reason(opts, 1).has_value());
  CHECK_FALSE(
      cascade_deferred_base_reason(opts, effective_num_phases(0)).has_value());
  // two phases: a real cascade, level 0 swaps its system -> defer
  CHECK(cascade_deferred_base_reason(opts, 2).value_or("").contains("L0"));
  // inactive level 0 under one phase: still no defer
  opts.cascade_options.level_array[0].active = OptBool {false};
  CHECK_FALSE(cascade_deferred_base_reason(opts, 1).has_value());
  CHECK(cascade_deferred_base_reason(opts, 2).has_value());
}

TEST_CASE(  // NOLINT
    "gtopt_main: one-phase cascade with L0 system_file solves monolithic")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("HiGHS plugin not available; skipped");
    return;
  }
  const auto dir = test::unique_test_dir("cascade_one_phase");
  c1p_write_text(
      dir / "L0.json",
      std::format(R"({{"options": {{}}, "system": {}}})", kC1pSystemJson));
  const auto out = dir / "out";
  c1p_write_text(dir / "case.json", c1p_planning_json(dir, out, "cascade"));

  const test::LogCapture logs {200000};
  const auto rc = gtopt_main(MainOptions {
      .planning_files = {(dir / "case").string()},
      .solver = "highs",
  });
  REQUIRE(rc.has_value());
  CHECK(rc.value_or(-1) == 0);
  CHECK(logs.contains("only 1 phase(s); using monolithic solver"));
  CHECK_FALSE(logs.contains("base LP build deferred"));
  REQUIRE(std::filesystem::exists(out / "solution.csv"));
  CHECK(c1p_solution_obj(out) == doctest::Approx(kC1pObjectiveUsd));
  CHECK(std::filesystem::is_directory(out / "Generator"));
  CHECK(std::filesystem::is_directory(out / "Demand"));

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "PlanningLP::resolve: a DeferCells shell that is not a cascade fails")
{
  const auto dir = test::unique_test_dir("cascade_one_phase_shell");
  for (const std::string_view method : {"cascade", "monolithic", "sddp"}) {
    CAPTURE(method);
    auto planning =
        parse_planning_json(c1p_planning_json(dir, dir / "out", method));
    PlanningLP shell {PlanningLP::DeferCells {}, std::move(planning)};
    REQUIRE(shell.cells_deferred());
    REQUIRE(shell.systems().empty());
    REQUIRE(shell.simulation().phases().size() == 1);
    // no cells to read: no FutureCost element, no dereference
    CHECK(active_future_cost(shell) == nullptr);
    const SolverOptions lp_opts;
    const auto result = shell.resolve(lp_opts);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().code == ErrorCode::InternalError);
    CHECK(result.error().message.contains("DeferCells"));
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE(  // NOLINT
    "PlanningLP DeferCells shell: no cells, planning and simulation kept")
{
  auto planning = make_4bus_hydro_planning_with_tie();
  planning.simulation.scenario_array.front().probability_factor = 4.0;
  const test::LogCapture logs {4096};
  const PlanningLP shell {PlanningLP::DeferCells {}, std::move(planning)};
  CHECK(shell.cells_deferred());
  CHECK(shell.systems().empty());
  CHECK(shell.output_delegate() == nullptr);
  CHECK(shell.planning().system.line_array.size() == 6);
  CHECK_FALSE(shell.simulation().scenes().empty());
  CHECK_FALSE(shell.simulation().phases().empty());
  // scenario probabilities renormalised, as by the eager constructor
  double total = 0.0;
  for (const auto& sc : shell.planning().simulation.scenario_array) {
    total += sc.probability_factor.value_or(0.0);
  }
  CHECK(total == doctest::Approx(1.0));
  // no system validation: the tie line is not reported
  CHECK_FALSE(logs.contains("zero-impedance tie"));

  const PlanningLP eager {make_4bus_hydro_planning()};
  CHECK_FALSE(eager.cells_deferred());
  CHECK_FALSE(eager.systems().empty());
}

TEST_CASE(  // NOLINT
    "Cascade lazy base build: deferred shell gives the eager bounds")
{
  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node_lazy");

  const auto run = [&](bool deferred)
  {
    auto planning = make_4bus_hydro_planning();
    PlanningLP planning_lp = [&]
    {
      if (deferred) {
        return PlanningLP {PlanningLP::DeferCells {}, std::move(planning)};
      }
      return PlanningLP {std::move(planning)};
    }();
    CascadePlanningMethod solver(base_sddp_opts(),
                                 lazy_two_level_cascade(reduced_path));
    const SolverOptions lp_opts;
    REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
    // the final level's LP is the caller's write-out delegate either way
    CHECK(planning_lp.output_delegate() != nullptr);
    CHECK(planning_lp.cells_deferred() == deferred);
    if (deferred) {
      CHECK(planning_lp.systems().empty());
    }
    return solver.level_stats();
  };

  const auto eager = run(false);
  const auto lazy = run(true);
  REQUIRE(eager.size() == 2);
  REQUIRE(lazy.size() == 2);
  for (std::size_t i = 0; i < eager.size(); ++i) {
    CAPTURE(i);
    CHECK(lazy[i].converged == eager[i].converged);
    CHECK(lazy[i].iterations == eager[i].iterations);
    CHECK(lazy[i].cuts_added == eager[i].cuts_added);
    CHECK(lazy[i].lower_bound
          == doctest::Approx(eager[i].lower_bound).epsilon(1e-12));
    CHECK(lazy[i].upper_bound
          == doctest::Approx(eager[i].upper_bound).epsilon(1e-12));
  }

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
}

TEST_CASE(  // NOLINT
    "build_solve_and_output: cascade L0 system_file skips the base build")
{
  const auto dir = test::unique_test_dir("cascade_lazy_base");
  const auto reduced_path =
      write_system_file(make_4bus_two_node_system(), "2node_lazy_runner");
  // One line per validation of the full system: its b1-b2 line has
  // `reactance: 0`, a declared tie (logged once at info).
  constexpr std::string_view tie_warning = "declared zero-impedance tie";
  constexpr std::string_view deferred_msg = "base LP build deferred";

  SUBCASE("L0 (system_file) alone: the full system is never built")
  {
    CascadeOptions one_level;
    one_level.level_array = {
        lazy_two_level_cascade(reduced_path).level_array.front(),
    };
    for (const bool eager : {false, true}) {
      CAPTURE(eager);
      const auto out = dir / (eager ? "eager1" : "lazy1");
      const test::LogCapture logs {200000};
      const auto rc = build_solve_and_output(
          lazy_runner_planning(out, one_level, eager), MainOptions {});
      REQUIRE(rc.has_value());
      CHECK(rc.value_or(-1) == 0);
      CHECK(std::filesystem::exists(out / "solution.csv"));
      const auto msgs = logs.messages();
      if (eager) {
        // the eager path validates (and warns about) the unsolved base
        CHECK(count_containing(msgs, tie_warning) == 1);
        CHECK(count_containing(msgs, deferred_msg) == 0);
      } else {
        CHECK(count_containing(msgs, tie_warning) == 0);
        CHECK(count_containing(msgs, deferred_msg) == 1);
      }
    }
  }

  SUBCASE("L0 (system_file) -> L1 full: the full system is built at L1")
  {
    for (const bool eager : {false, true}) {
      CAPTURE(eager);
      const auto out = dir / (eager ? "eager2" : "lazy2");
      const test::LogCapture logs {200000};
      const auto rc = build_solve_and_output(
          lazy_runner_planning(
              out, lazy_two_level_cascade(reduced_path), eager),
          MainOptions {});
      REQUIRE(rc.has_value());
      CHECK(rc.value_or(-1) == 0);
      CHECK(std::filesystem::exists(out / "solution.csv"));
      const auto msgs = logs.messages();
      CHECK(count_containing(msgs, "reusing caller PlanningLP") == 0);
      CHECK(count_containing(msgs, "built new PlanningLP") == 2);
      if (eager) {
        // eager: once for the discarded base, once for L1
        CHECK(count_containing(msgs, tie_warning) == 2);
      } else {
        // lazy: once, and only after L0 is done
        CHECK(count_containing(msgs, tie_warning) == 1);
        CHECK(first_containing(msgs, tie_warning)
              > first_containing(msgs, "Cascade [L0_2node]: released solver"));
      }
    }
  }

  SUBCASE("--lp-only keeps the eager base build (it dumps the base LP)")
  {
    const auto out = dir / "lp_only";
    const test::LogCapture logs {200000};
    const auto rc = build_solve_and_output(
        lazy_runner_planning(
            out, lazy_two_level_cascade(reduced_path), /*eager=*/false),
        MainOptions {.lp_only = true});
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    CHECK(logs.contains("but the base LP is built"));
    CHECK(count_containing(logs.messages(), tie_warning) == 1);
  }

  std::error_code ec;
  std::filesystem::remove(reduced_path, ec);
  std::filesystem::remove_all(dir, ec);
}

TEST_CASE("cascade_level_dir_name gives a portable directory name")  // NOLINT
{
  // A valid name is kept as is.
  CHECK(cascade_level_dir_name("L0_2node", 0) == "L0_2node");
  CHECK(cascade_level_dir_name("L0 2node (lossless)", 0)
        == "L0 2node (lossless)");
  // Characters Windows forbids, separators and control bytes become '_'.
  CHECK(cascade_level_dir_name(R"(L0_2node "q")", 0) == "L0_2node _q_");
  CHECK(cascade_level_dir_name("a:b*c?d|e<f>g", 0) == "a_b_c_d_e_f_g");
  CHECK(cascade_level_dir_name("a/b\\c", 0) == "a_b_c");
  CHECK(cascade_level_dir_name("tab\there", 0) == "tab_here");
  // Non-ASCII bytes too (one '_' per UTF-8 byte): same name everywhere.
  CHECK(cascade_level_dir_name("a\xc3\xb1o", 0) == "a__o");
  // Trailing dots / spaces and leading spaces are dropped.
  CHECK(cascade_level_dir_name("  lvl. .", 0) == "lvl");
  // Reserved Windows device stems get a leading '_'.
  CHECK(cascade_level_dir_name("CON", 0) == "_CON");
  CHECK(cascade_level_dir_name("nul.txt", 0) == "_nul.txt");
  CHECK(cascade_level_dir_name("com1", 0) == "_com1");
  CHECK(cascade_level_dir_name("COM10", 0) == "COM10");
  CHECK(cascade_level_dir_name("console", 0) == "console");
  // Nothing usable left: the level index.
  CHECK(cascade_level_dir_name("", 3) == "level_3");
  CHECK(cascade_level_dir_name("..", 4) == "level_4");
  CHECK(cascade_level_dir_name("   ", 5) == "level_5");
  // At most 64 bytes.
  CHECK(cascade_level_dir_name(std::string(100, 'x'), 0).size() == 64);
}

TEST_CASE("cascade_level_dir_names keeps level directories unique")  // NOLINT
{
  const std::vector<CascadeLevel> levels {
      CascadeLevel {.name = OptName {"a:b"}},
      CascadeLevel {.name = OptName {"a?b"}},
      CascadeLevel {},
      CascadeLevel {.name = OptName {"A_B"}},
      CascadeLevel {.name = OptName {"L1_full"}},
  };
  const auto dirs = cascade_level_dir_names(levels);
  REQUIRE(dirs.size() == levels.size());
  CHECK(dirs[0] == "a_b");
  CHECK(dirs[1] == "a_b_1");  // clash: the level index is appended
  CHECK(dirs[2] == "level_2");  // unnamed: as before
  CHECK(dirs[3] == "A_B_3");  // clash ignoring case (Windows, macOS)
  CHECK(dirs[4] == "L1_full");
}
