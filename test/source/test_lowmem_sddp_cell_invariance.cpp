// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lowmem_sddp_cell_invariance.cpp
 * @brief     SDDP cells: live (off) vs reconstructed (compress) LP state
 * @date      2026-12-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * End-to-end guard for the replay: a hydro SDDP case whose phase LPs are
 * rewritten between solves by every `update_lp` element kind that writes
 * the matrix or a row bound (turbine production factor → coefficient,
 * reservoir discharge limit → one-sided row upper bound, piecewise
 * seepage → coefficient + equality rhs), plus α columns, cuts and the
 * forward state pins.  The same run under `low_memory = off` (live LPs,
 * never released) and `compress` (released after every solve, rebuilt
 * from the snapshot + replay) must give
 *   - the same per-iteration lower / upper bound,
 *   - and, after every iteration, the same full LP state in every
 *     (scene, phase) cell (`lp_state_dump.hpp`: bounds, objective,
 *     matrix, integrality, scales) — compress cells read back through
 *     the reconstruct path.
 *
 * The f8c097822b bug (one-sided row bounds not replayed: the discharge
 * limit intercept reverted to its construction value on the backward LP)
 * fails the cell-state check here on the first iteration.
 */

#include <algorithm>
#include <cmath>
#include <map>
#include <ranges>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "lp_state_dump.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;
using gtopt::test::diff_lp_state;
using gtopt::test::dump_lp_state;
using gtopt::test::format_lp_diff;
using gtopt::test::LpStateDump;

namespace
{

constexpr int kScenes = 2;
constexpr int kPhases = 3;

/// 2-scene, 3-phase hydro case with every volume-dependent `update_lp`
/// element on the reservoir.
auto make_update_lp_hydro_planning() -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  auto& sys = planning.system;
  // Turbine on its own junction arc (owns its flow column and conversion
  // row), volume-dependent production factor.
  auto& tur = sys.turbine_array.front();
  tur.waterway = std::nullopt;
  tur.junction_a = Uid {1};
  tur.junction_b = Uid {2};
  tur.capacity = 100.0;
  tur.main_reservoir = Uid {1};
  sys.reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "pfac1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 1.5,
          .segments =
              {
                  {.volume = 0.0, .slope = 0.01, .constant = 0.5},
                  {.volume = 200.0, .slope = 0.0, .constant = 2.5},
              },
      },
  };
  // `ww1` is now a spill path: volume-dependent discharge limit on it
  // (piecewise `<=` row, segment intercept written with `set_row_upp`).
  sys.reservoir_discharge_limit_array = {
      {
          .uid = Uid {1},
          .name = "ddl1",
          .waterway = Uid {1},
          .reservoir = Uid {1},
          .segments =
              {
                  {.volume = 0.0, .slope = 0.05, .intercept = 1.0},
                  {.volume = 100.0, .slope = 0.2, .intercept = -14.0},
              },
      },
  };
  // A seepage arc with a piecewise (volume-dependent) seepage law.
  sys.waterway_array.push_back({
      .uid = Uid {2},
      .name = "ww_seep",
      .junction_a = Uid {1},
      .junction_b = Uid {2},
      .fmin = 0.0,
      .fmax = 100.0,
  });
  sys.reservoir_seepage_array = {
      {
          .uid = Uid {1},
          .name = "seep1",
          .waterway = Uid {2},
          .reservoir = Uid {1},
          .segments =
              {
                  {.volume = 0.0, .slope = 0.002, .constant = 0.1},
                  {.volume = 120.0, .slope = 0.01, .constant = -0.86},
              },
      },
  };
  return planning;
}

using CellStates = std::map<std::pair<int, int>, LpStateDump>;

/// Dump every cell.  A compress cell is reconstructed by the dump and
/// released again, so the run continues on its normal release cycle.
CellStates dump_cells(PlanningLP& plp, bool release_after)
{
  CellStates out;
  for (int s = 0; s < kScenes; ++s) {
    for (int p = 0; p < kPhases; ++p) {
      auto& li = plp.system(SceneIndex {s}, PhaseIndex {p}).linear_interface();
      out.emplace(std::pair {s, p}, dump_lp_state(li));
      if (release_after) {
        li.release_backend();
      }
    }
  }
  return out;
}

struct RunTrace
{
  std::vector<double> lb;
  std::vector<double> ub;
  std::vector<CellStates> cells;  ///< one entry per iteration
};

RunTrace run_trace(LowMemoryMode mode,
                   bool backward_update_lp,
                   std::optional<std::vector<Uid>> apertures,
                   int iters)
{
  auto planning = make_update_lp_hydro_planning();
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = iters;
  opts.min_iterations = iters;
  opts.convergence_tol = 0.0;
  opts.enable_api = false;
  opts.low_memory_mode = mode;
  opts.memory_codec = CompressionCodec::lz4;
  opts.backward_update_lp = backward_update_lp;
  opts.apertures = std::move(apertures);
  opts.skip_simulation_pass = true;
  opts.cut_sharing = CutSharingMode::none;

  SDDPMethod sddp(plp, opts);
  RunTrace trace;
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& r)
      {
        trace.lb.push_back(r.lower_bound);
        trace.ub.push_back(r.upper_bound);
        trace.cells.push_back(dump_cells(plp, mode == LowMemoryMode::compress));
        return false;
      });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  return trace;
}

void check_traces_equal(const RunTrace& off, const RunTrace& cmp)
{
  REQUIRE(off.lb.size() == cmp.lb.size());
  REQUIRE(off.cells.size() == cmp.cells.size());
  for (std::size_t i = 0; i < off.lb.size(); ++i) {
    CAPTURE(i);
    CHECK(cmp.lb[i] == doctest::Approx(off.lb[i]).epsilon(1e-9));
    CHECK(cmp.ub[i] == doctest::Approx(off.ub[i]).epsilon(1e-9));
    for (const auto& [cell, a] : off.cells[i]) {
      CAPTURE(cell.first);
      CAPTURE(cell.second);
      const auto it = cmp.cells[i].find(cell);
      REQUIRE(it != cmp.cells[i].end());
      // Same arithmetic on both sides (the replay re-issues the raw
      // values the live LP received), so a tight relative tolerance:
      // anything above it is a lost or stale mutation.
      const auto d = diff_lp_state(a, it->second, 1e-12);
      CHECK_MESSAGE(d.empty(), format_lp_diff(d));
    }
  }
}

}  // namespace

TEST_CASE(  // NOLINT
    "low_memory SDDP cell invariance - update_lp hydro, no apertures")
{
  const auto off = run_trace(LowMemoryMode::off,
                             /*backward_update_lp=*/false,
                             std::vector<Uid> {},
                             4);
  const auto cmp = run_trace(LowMemoryMode::compress,
                             /*backward_update_lp=*/false,
                             std::vector<Uid> {},
                             4);
  check_traces_equal(off, cmp);
}

TEST_CASE(  // NOLINT
    "low_memory SDDP cell invariance - update_lp hydro, scenario apertures")
{
  // Apertures exercise the clone_from_flat route (a replay of the source
  // buffer) on both modes.
  const auto off = run_trace(
      LowMemoryMode::off, /*backward_update_lp=*/false, std::nullopt, 3);
  const auto cmp = run_trace(LowMemoryMode::compress,
                             /*backward_update_lp=*/false,
                             std::nullopt,
                             3);
  check_traces_equal(off, cmp);
}

TEST_CASE(  // NOLINT
    "low_memory SDDP cell invariance - backward_update_lp = true")
{
  const auto off = run_trace(LowMemoryMode::off,
                             /*backward_update_lp=*/true,
                             std::vector<Uid> {},
                             3);
  const auto cmp = run_trace(LowMemoryMode::compress,
                             /*backward_update_lp=*/true,
                             std::vector<Uid> {},
                             3);
  check_traces_equal(off, cmp);
}

namespace
{

/// Run `iters` SDDP iterations, then forget the cuts of the first
/// `forget_iters` iterations (the cascade forget path: rows deleted in
/// front of and between kept cuts) and dump every cell.
struct ForgetTrace
{
  CellStates after_forget;
  RunTrace resolve;  ///< the re-solve on the kept cuts
};

ForgetTrace run_then_forget(LowMemoryMode mode, int iters, int forget_iters)
{
  auto planning = make_update_lp_hydro_planning();
  PlanningLP plp(std::move(planning));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = iters;
  opts.min_iterations = iters;
  opts.convergence_tol = 0.0;
  opts.enable_api = false;
  opts.low_memory_mode = mode;
  opts.memory_codec = CompressionCodec::lz4;
  opts.apertures = std::vector<Uid> {};
  opts.skip_simulation_pass = true;
  opts.cut_sharing = CutSharingMode::none;

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  const auto cuts = sddp.stored_cuts();
  REQUIRE_FALSE(cuts.empty());
  const auto iter_of = [](const StoredCut& c)
  { return static_cast<int>(c.iteration_index.value_of()); };
  const auto first = std::ranges::min(cuts | std::views::transform(iter_of));
  std::set<CutKey> keys;
  for (const auto& c : cuts) {
    if (iter_of(c) < first + forget_iters) {
      keys.insert(c.key());
    }
  }
  REQUIRE_FALSE(keys.empty());
  REQUIRE(std::ssize(keys) < std::ssize(cuts));
  CHECK(sddp.forget_cuts(keys) == std::ssize(keys));

  ForgetTrace out;
  out.after_forget = dump_cells(plp, mode == LowMemoryMode::compress);

  // Re-solve on the kept cuts, as the cascade's phase 2 does.
  sddp.mutable_options().max_iterations = 2;
  sddp.mutable_options().min_iterations = 2;
  sddp.clear_stop();
  sddp.bump_iteration_offset(next(results->back().iteration_index));
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& r)
      {
        out.resolve.lb.push_back(r.lower_bound);
        out.resolve.ub.push_back(r.upper_bound);
        out.resolve.cells.push_back(
            dump_cells(plp, mode == LowMemoryMode::compress));
        return false;
      });
  const auto again = sddp.solve();
  REQUIRE(again.has_value());
  return out;
}

}  // namespace

TEST_CASE(  // NOLINT
    "low_memory SDDP cell invariance - forget the first iteration's cuts")
{
  const auto off = run_then_forget(LowMemoryMode::off, 3, 1);
  const auto cmp = run_then_forget(LowMemoryMode::compress, 3, 1);
  REQUIRE(off.after_forget.size() == cmp.after_forget.size());
  for (const auto& [cell, a] : off.after_forget) {
    CAPTURE(cell.first);
    CAPTURE(cell.second);
    const auto d = diff_lp_state(a, cmp.after_forget.at(cell), 1e-12);
    CHECK_MESSAGE(d.empty(), format_lp_diff(d));
  }
  check_traces_equal(off.resolve, cmp.resolve);
}

namespace
{

SDDPOptions forget_opts(LowMemoryMode mode, int iters)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = iters;
  opts.min_iterations = iters;
  opts.convergence_tol = 0.0;
  opts.enable_api = false;
  opts.low_memory_mode = mode;
  opts.memory_codec = CompressionCodec::lz4;
  opts.apertures = std::vector<Uid> {};
  opts.skip_simulation_pass = true;
  opts.cut_sharing = CutSharingMode::none;
  return opts;
}

/// The cascade's inherit + forget sequence on one SDDPMethod: load the
/// cuts of a previous run from file, train 2 iterations on them, forget
/// them, re-train 2 iterations on the kept (own) cuts.
ForgetTrace inherit_then_forget(LowMemoryMode mode, const std::string& file)
{
  auto planning = make_update_lp_hydro_planning();
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, forget_opts(mode, 2));
  REQUIRE(sddp.ensure_initialized().has_value());
  const auto before = sddp.cut_manager().stored_cut_counts();
  const auto loaded = sddp.load_cuts(file);
  REQUIRE(loaded.has_value());
  const auto keys = sddp.cut_manager().stored_cut_keys_since(before);
  REQUIRE_FALSE(keys.empty());

  ForgetTrace out;
  const auto record = [&](const SDDPIterationResult& r)
  {
    out.resolve.lb.push_back(r.lower_bound);
    out.resolve.ub.push_back(r.upper_bound);
    out.resolve.cells.push_back(
        dump_cells(plp, mode == LowMemoryMode::compress));
    return false;
  };
  sddp.set_iteration_callback(record);
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  CHECK(sddp.forget_cuts(keys) == std::ssize(keys));
  out.after_forget = dump_cells(plp, mode == LowMemoryMode::compress);

  sddp.clear_stop();
  sddp.bump_iteration_offset(next(results->back().iteration_index));
  const auto again = sddp.solve();
  REQUIRE(again.has_value());
  return out;
}

}  // namespace

TEST_CASE(  // NOLINT
    "low_memory SDDP cell invariance - inherited cuts loaded, then forgotten")
{
  const auto file = gtopt::test::unique_test_path("lowmem_inherit_cuts")
                        .replace_extension(".csv")
                        .string();
  {
    auto planning = make_update_lp_hydro_planning();
    PlanningLP plp(std::move(planning));
    SDDPMethod sddp(plp, forget_opts(LowMemoryMode::off, 3));
    REQUIRE(sddp.solve().has_value());
    REQUIRE(sddp.save_cuts(file).has_value());
  }
  const auto off = inherit_then_forget(LowMemoryMode::off, file);
  const auto cmp = inherit_then_forget(LowMemoryMode::compress, file);
  REQUIRE(off.after_forget.size() == cmp.after_forget.size());
  for (const auto& [cell, a] : off.after_forget) {
    CAPTURE(cell.first);
    CAPTURE(cell.second);
    const auto d = diff_lp_state(a, cmp.after_forget.at(cell), 1e-12);
    CHECK_MESSAGE(d.empty(), format_lp_diff(d));
  }
  check_traces_equal(off.resolve, cmp.resolve);
}

namespace
{

std::vector<CascadeLevelStats> run_cascade(LowMemoryMode mode)
{
  auto planning = make_update_lp_hydro_planning();
  PlanningLP plp(std::move(planning));

  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 6;
  base.min_iterations = 1;
  base.convergence_tol = 1e-6;
  base.apertures = std::vector<Uid> {};
  base.low_memory_mode = mode;
  base.memory_codec = CompressionCodec::lz4;

  const auto level = [](const char* name, std::optional<int> inherit)
  {
    CascadeLevel lvl {
        .name = OptName {name},
        .model_options =
            ModelOptions {
                .use_single_bus = OptBool {true},
            },
        .sddp_options =
            CascadeLevelMethod {
                .max_iterations = OptInt {4},
                .apertures = Array<Uid> {},
            },
    };
    if (inherit) {
      lvl.transition = CascadeTransition {
          .inherit_optimality_cuts = inherit,
      };
    }
    return lvl;
  };
  CascadeOptions cascade;
  // level 1 inherits every cut; level 2 inherits and forgets them after
  // 2 iterations (the cut-deletion replay path).
  cascade.level_array = {
      level("l0", std::nullopt),
      level("l1_inherit", -1),
      level("l2_forget", 2),
  };

  CascadePlanningMethod solver(std::move(base), std::move(cascade));
  const SolverOptions lp_opts;
  auto result = solver.solve(plp, lp_opts);
  REQUIRE(result.has_value());
  return solver.level_stats();
}

}  // namespace

TEST_CASE(  // NOLINT
    "low_memory cascade invariance - update_lp hydro, inherit + forget")
{
  const auto off = run_cascade(LowMemoryMode::off);
  const auto cmp = run_cascade(LowMemoryMode::compress);
  REQUIRE(off.size() == 3);
  REQUIRE(cmp.size() == off.size());
  for (std::size_t i = 0; i < off.size(); ++i) {
    CAPTURE(off[i].name);
    CHECK(cmp[i].iterations == off[i].iterations);
    CHECK(cmp[i].cuts_added == off[i].cuts_added);
    CHECK(cmp[i].lower_bound
          == doctest::Approx(off[i].lower_bound).epsilon(1e-9));
    CHECK(cmp[i].upper_bound
          == doctest::Approx(off[i].upper_bound).epsilon(1e-9));
  }
}
