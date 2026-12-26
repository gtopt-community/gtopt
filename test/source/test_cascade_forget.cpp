// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_forget.cpp
 * @brief     Cascade cut forgetting (`inherit_optimality_cuts = N > 0`)
 *            on the last level, under every low_memory mode
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression for the forget-pass crash: phase 1 of a forget pass on
 * the LAST cascade level used to run the simulation pass, which under
 * low_memory != off drops every cell's flat-LP snapshot
 * (`PlanningLP::drop_sim_snapshots`).  The forget then deleted the
 * inherited cut rows on released cells with no snapshot left, and
 * `LinearInterface::ensure_backend` threw "snapshot reconstruct
 * returned without restoring the backend".  `--memory-saving off`
 * crashed too: `release_backends` (default true) runs `off` as
 * `compress` with an uncompressed snapshot.
 */

#include <cmath>
#include <cstddef>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_registry.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Memory configuration of one run.
struct ForgetMemoryMode
{
  LowMemoryMode mode {LowMemoryMode::off};
  CompressionCodec codec {CompressionCodec::auto_select};
};

[[nodiscard]] bool forget_highs_available()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver("highs");
}

struct ForgetRunResult
{
  bool solved {false};
  double lower_bound {0.0};
  double upper_bound {0.0};
  std::size_t num_levels {0};
  int forget_logs {0};
  int sim_pass_logs {0};
};

/// Two-level cascade on the 2-scene / 3-phase hydro fixture: L0 trains
/// on a single bus, L1 (the last level, own LP) inherits L0's
/// optimality cuts with `inherit_optimality_cuts = inherit`.
[[nodiscard]] auto run_forget_cascade(int inherit, ForgetMemoryMode mem)
    -> ForgetRunResult
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  if (forget_highs_available()) {
    planning.options.lp_matrix_options.solver_name = "highs";
  }
  PlanningLP planning_lp(std::move(planning));

  SDDPOptions base = gtopt::test::engine_sddp_options();
  base.max_iterations = 40;
  base.min_iterations = 1;
  base.convergence_tol = 1e-5;
  base.apertures = std::vector<Uid> {};
  base.low_memory_mode = mem.mode;
  base.memory_codec = mem.codec;

  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"train"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {true},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {8},
                  .apertures = Array<Uid> {},
              },
      },
      CascadeLevel {
          .name = OptName {"final"},
          .model_options =
              ModelOptions {
                  .use_single_bus = OptBool {false},
              },
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {20},
                  .apertures = Array<Uid> {},
                  .convergence_tol = OptReal {1e-5},
              },
          .transition =
              CascadeTransition {
                  .inherit_optimality_cuts = OptInt {inherit},
              },
      },
  };

  const gtopt::test::LogCapture logs(4096);
  CascadePlanningMethod solver(std::move(base), std::move(cascade));
  const SolverOptions lp_opts;
  const auto result = solver.solve(planning_lp, lp_opts);

  ForgetRunResult out;
  out.solved = result.has_value();
  out.num_levels = solver.level_stats().size();
  if (!solver.level_stats().empty()) {
    out.lower_bound = solver.level_stats().back().lower_bound;
    out.upper_bound = solver.level_stats().back().upper_bound;
  }
  for (const auto& m : logs.messages()) {
    if (m.contains("forgetting") && m.contains("inherited cuts")) {
      ++out.forget_logs;
    }
    if (m.contains("=== simulation pass ===")) {
      ++out.sim_pass_logs;
    }
  }
  return out;
}

void check_forget_run(int inherit, ForgetMemoryMode mem)
{
  const auto keep = run_forget_cascade(-1, mem);
  REQUIRE(keep.solved);
  REQUIRE(keep.num_levels == 2);
  CHECK(keep.forget_logs == 0);

  const auto forget = run_forget_cascade(inherit, mem);
  // The bug: the forget pass threw from `ensure_backend`.
  REQUIRE(forget.solved);
  REQUIRE(forget.num_levels == 2);
  CHECK(forget.forget_logs == 1);
  // Exactly one simulation pass: the last level's phase 2.  Phase 1 of
  // the forget pass skips it (and L0, an intermediate level, too).
  CHECK(forget.sim_pass_logs == 1);

  CHECK(std::isfinite(forget.lower_bound));
  CHECK(std::isfinite(forget.upper_bound));
  CHECK(forget.lower_bound <= forget.upper_bound + 1e-6);
  // Both runs converge on the same model: the forgotten cuts are valid
  // L0 cuts, the self-generated ones rebuild the same value function.
  CHECK(forget.lower_bound == doctest::Approx(keep.lower_bound).epsilon(1e-3));
  CHECK(forget.upper_bound == doctest::Approx(keep.upper_bound).epsilon(1e-3));
}

}  // namespace

TEST_CASE(  // NOLINT
    "Cascade forget - last level forgets inherited cuts, low_memory off")
{
  check_forget_run(2, ForgetMemoryMode {.mode = LowMemoryMode::off});
}

TEST_CASE(  // NOLINT
    "Cascade forget - last level forgets inherited cuts, low_memory compress")
{
  check_forget_run(2, ForgetMemoryMode {.mode = LowMemoryMode::compress});
}

TEST_CASE(  // NOLINT
    "Cascade forget - uncompressed snapshot (memory-saving off + "
    "release_backends)")
{
  // `--memory-saving off` with the default `release_backends = true`
  // resolves to compress with an uncompressed flat-LP snapshot.
  check_forget_run(2,
                   ForgetMemoryMode {
                       .mode = LowMemoryMode::compress,
                       .codec = CompressionCodec::uncompressed,
                   });
}

TEST_CASE(  // NOLINT
    "Cascade forget - threshold above the level cap, compress")
{
  // N above the level's max_iterations: phase 1 runs the whole level
  // cap, phase 2 gets the remaining (possibly zero) budget and must
  // still run the simulation pass on live (re-built) cells.
  check_forget_run(25, ForgetMemoryMode {.mode = LowMemoryMode::compress});
}
