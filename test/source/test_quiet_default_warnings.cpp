// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_quiet_default_warnings.cpp
 * @brief     gtopt does not warn about situations its own defaults create
 * @date      2026-12-06
 *
 * One section per fixed warning:
 *   1. LP_QUALITY FREE column: `Reservoir.extraction` with fmin / fmax
 *      unset is structurally free (silent by default,
 *      `validation.warn_structural_free` reports it), and the per-cell
 *      LP_QUALITY / LP_VALIDATION findings are aggregated into one line per
 *      kind (`validation.aggregate_warnings`, `LpDiagTally`).
 *   2. `tangent_signed_flow` + unset `loss_allocation_mode`: no warning,
 *      the allocation follows the losses mode (`split`); an explicit
 *      `receiver` (per line or `model_options.loss_allocation_mode`) still
 *      warns.
 *   3. `low_memory` usage check: live-backend reuse is not a fault.
 *
 * The tiny SDDP cut coefficients themselves are dropped by
 * `lp_matrix_options.drop_tiny_cut_coeffs` (test_cut_lp_tiny_coeff.cpp);
 * any LP_VALIDATION finding left is aggregated (section 1).
 */

#include <algorithm>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_lp_runner.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/lp_validation.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_lp.hpp>

#include "log_capture.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace test_quiet_default_warnings_ns
{
namespace
{

/// True when a captured line at WARN level contains @p needle.
[[nodiscard]] bool has_warning(const test::LogCapture& logs,
                               std::string_view needle)
{
  return std::ranges::any_of(
      logs.messages(),
      [needle](const std::string& m)
      { return m.contains("[warning]") && m.contains(needle); });
}

/// The tally entry of @p kind, or a zero entry.
[[nodiscard]] LpDiagTally::Entry tally_entry(std::string_view kind)
{
  const auto entries = LpDiagTally::instance().snapshot();
  const auto it = std::ranges::find(entries, kind, &LpDiagTally::Entry::kind);
  return it != entries.end() ? *it : LpDiagTally::Entry {};
}

constexpr std::string_view kFreeKind =
    "LP_QUALITY FREE column(s) [both bounds infinite]";

/// One bounded column, one free column (structural or not), one row.
[[nodiscard]] LinearProblem make_free_col_lp(bool structural)
{
  LinearProblem lp("quiet_free");
  auto free_col = SparseCol {}.free();
  free_col.structural_free = structural;
  const auto f = lp.add_col(std::move(free_col));
  const auto x = lp.add_col(SparseCol {
      .uppb = 100.0,
      .cost = 1.0,
  });
  SparseRow row;
  row[f] = 1.0;
  row[x] = 1.0;
  row.greater_equal(1.0);
  (void)lp.add_row(std::move(row));  // NOLINT
  return lp;
}

}  // namespace
}  // namespace test_quiet_default_warnings_ns

using namespace test_quiet_default_warnings_ns;

// ── 1. Aggregation + structural free columns ────────────────────────────

TEST_CASE("LpDiagTally aggregates per-cell findings into one line per kind")
{
  auto& tally = LpDiagTally::instance();
  tally.reset();
  test::LogCapture logs;

  tally.record("K1", 3, /*new_cell=*/true, "[s0 p1] first");
  tally.record("K1", 2, /*new_cell=*/true, "[s0 p2] second");
  tally.record("K1", 1, /*new_cell=*/false, "[s0 p2] third");
  tally.record("K2", 0, /*new_cell=*/true, "ignored");  // count 0: no entry

  const auto k1 = tally_entry("K1");
  CHECK(k1.total == 6);
  CHECK(k1.cells == 2);
  CHECK(k1.first_example == "[s0 p1] first");
  CHECK(tally_entry("K2").total == 0);

  CHECK(tally.flush("build") == 1);
  CHECK(has_warning(logs, "K1: 6 in 2 cell(s) [build] — first: [s0 p1] first"));
  // Flushed: empty, a second flush emits nothing.
  CHECK(tally.snapshot().empty());
  CHECK(tally.flush("solve") == 0);
}

TEST_CASE("LpDiagTally: informational kinds are summarised at INFO")
{
  auto& tally = LpDiagTally::instance();
  tally.reset();
  test::LogCapture logs;
  tally.record("KF", 4, /*new_cell=*/true, "[s0 p0] x", /*informational=*/true);
  CHECK(tally_entry("KF").informational);
  CHECK(tally.flush("solve") == 1);
  CHECK(logs.contains("KF: 4 in 1 cell(s) [solve]"));
  CHECK_FALSE(has_warning(logs, "KF: 4"));
}

TEST_CASE("cut_coeff_eps drops are informational, not warnings")
{
  auto& tally = LpDiagTally::instance();
  tally.reset();
  test::LogCapture logs;
  LpValidationStats stats;
  stats.note_filtered(5e-9, 1e-8, "row 7", LpValidationOptions {});
  const auto e = tally_entry("LP_VALIDATION coefficient filtered to 0");
  CHECK(e.total == 1);
  CHECK(e.informational);
  CHECK(stats.coeff_filtered_count == 1);
  CHECK(tally.flush("solve") == 1);
  CHECK_FALSE(has_warning(logs, "filtered to 0"));
  CHECK(logs.contains("filtered to 0: 1 in 1 cell(s)"));
}

TEST_CASE("scan_bound_envelope skips structurally free columns")
{
  constexpr double inf = 1e30;
  const std::vector<double> collb = {-inf, -inf, 0.0};
  const std::vector<double> colub = {inf, inf, 1.0};
  const std::vector<double> none;

  SUBCASE("no mask: both free columns count")
  {
    const auto r = scan_bound_envelope(collb, colub, none, none, inf, 1e7);
    CHECK(r.free_cols == 2);
    CHECK(r.first_free_col == 0);
    CHECK(r.structural_free_cols == 0);
  }
  SUBCASE("column 0 structurally free")
  {
    const std::vector<std::uint8_t> mask = {1, 0, 0};
    const auto r =
        scan_bound_envelope(collb, colub, none, none, inf, 1e7, mask);
    CHECK(r.free_cols == 1);
    CHECK(r.first_free_col == 1);
    CHECK(r.structural_free_cols == 1);
  }
  SUBCASE("mask shorter than the column count")
  {
    const std::vector<std::uint8_t> mask = {0};
    const auto r =
        scan_bound_envelope(collb, colub, none, none, inf, 1e7, mask);
    CHECK(r.free_cols == 2);
  }
}

TEST_CASE("LP_QUALITY FREE column: one in no row and without cost is silent")
{
  auto& tally = LpDiagTally::instance();
  // Column 0: used in the row or not.  Column 1: an ordinary column.
  const auto free_total = [&tally](double coeff, double cost)
  {
    tally.reset();
    LinearProblem lp("unused_free");
    auto free_col = SparseCol {}.free();
    free_col.cost = cost;
    const auto f = lp.add_col(std::move(free_col));
    const auto x = lp.add_col(SparseCol {
        .uppb = 100.0,
        .cost = 1.0,
    });
    SparseRow row;
    if (coeff != 0.0) {
      row[f] = coeff;
    }
    row[x] = 1.0;
    row.greater_equal(1.0);
    (void)lp.add_row(std::move(row));  // NOLINT
    LpMatrixOptions opts;
    opts.compute_stats = true;
    (void)lp.flatten(opts);
    const auto total = tally_entry(kFreeKind).total;
    tally.reset();
    return total;
  };
  CHECK(free_total(/*coeff=*/0.0, /*cost=*/0.0) == 0);
  CHECK(free_total(/*coeff=*/1.0, /*cost=*/0.0) == 1);
  // In no row but with a cost: the LP is unbounded, so it is reported.
  CHECK(free_total(/*coeff=*/0.0, /*cost=*/2.0) == 1);
}

TEST_CASE("LP_QUALITY tiny matrix entries: one summary with count and names")
{
  auto& tally = LpDiagTally::instance();
  constexpr std::string_view kind =
      "LP_QUALITY tiny matrix entries |a| < 1e-10 at build";
  const auto make_lp = [](double small)
  {
    LinearProblem lp("tiny");
    for (int r = 0; r < 5; ++r) {
      const auto x = lp.add_col(SparseCol {
          .uppb = 10.0,
          .cost = 1.0,
          .class_name = "Line",
          .variable_name = "flowp",
          .variable_uid = Uid {r + 1},
      });
      const auto y = lp.add_col(SparseCol {
          .uppb = 10.0,
          .cost = 1.0,
          .class_name = "Generator",
          .variable_name = "generation",
          .variable_uid = Uid {r + 1},
      });
      SparseRow row {
          .class_name = "Bus",
          .constraint_name = "balance",
          .variable_uid = Uid {r + 1},
      };
      row[x] = r == 4 ? 0.5 : small;
      row[y] = 2.0;
      row.greater_equal(1.0);
      (void)lp.add_row(std::move(row));  // NOLINT
    }
    return lp;
  };
  LpMatrixOptions opts;
  opts.compute_stats = true;
  opts.equilibration_method = LpEquilibrationMethod::none;

  SUBCASE("rounding differences are counted and named")
  {
    tally.reset();
    test::LogCapture logs;
    const auto flat = make_lp(1.1e-20).flatten(opts);
    CHECK(flat.stats_tiny == 4);
    CHECK(flat.stats_min_abs / 1.1e-20 == doctest::Approx(1.0));
    const auto e = tally_entry(kind);
    CHECK(e.total == 4);
    CHECK(e.cells == 1);
    CHECK(e.first_example
          == "Line[1].flowp in Bus[1].balance = 1.1e-20, "
             "Line[2].flowp in Bus[2].balance = 1.1e-20, "
             "Line[3].flowp in Bus[3].balance = 1.1e-20; "
             "smallest 1.1e-20, smallest of the others 5.0e-01");
    // The ratio is that of the other entries: no second warning.
    CHECK(tally_entry("LP_QUALITY coefficient ratio EXCEEDS threshold").total
          == 0);
    CHECK_FALSE(has_warning(logs, "tiny matrix entries"));
    (void)tally.flush("build");
    CHECK(has_warning(logs, kind));
  }

  SUBCASE("the check looks at the matrix after the row scaling")
  {
    tally.reset();
    opts.equilibration_method = LpEquilibrationMethod::row_max;
    CHECK(make_lp(1.1e-20).flatten(opts).stats_tiny == 4);
    CHECK(tally_entry(kind).total == 4);
  }

  SUBCASE("small but meaningful entries stay silent")
  {
    tally.reset();
    const auto flat = make_lp(1e-6).flatten(opts);
    CHECK(flat.stats_tiny == 0);
    CHECK(tally_entry(kind).total == 0);
  }

  SUBCASE("validation off: counted, not reported")
  {
    tally.reset();
    opts.validation.enable = false;
    CHECK(make_lp(1.1e-20).flatten(opts).stats_tiny == 4);
    CHECK(tally_entry(kind).total == 0);
  }
  tally.reset();
}

TEST_CASE("LP_QUALITY FREE column: structural silent, real one aggregated")
{
  auto& tally = LpDiagTally::instance();

  SUBCASE("structural free column, defaults: not reported at all")
  {
    tally.reset();
    test::LogCapture logs;
    auto lp = make_free_col_lp(/*structural=*/true);
    LpMatrixOptions opts;
    opts.compute_stats = true;
    (void)lp.flatten(opts);
    CHECK(tally_entry(kFreeKind).total == 0);
    CHECK_FALSE(logs.contains("FREE column"));
  }

  SUBCASE("structural free column, warn_structural_free = true: reported")
  {
    tally.reset();
    auto lp = make_free_col_lp(/*structural=*/true);
    LpMatrixOptions opts;
    opts.compute_stats = true;
    opts.validation.warn_structural_free = true;
    (void)lp.flatten(opts);
    CHECK(tally_entry(kFreeKind).total == 1);
  }

  SUBCASE("ordinary free column, defaults: DEBUG per cell + one summary")
  {
    tally.reset();
    test::LogCapture logs;
    auto lp = make_free_col_lp(/*structural=*/false);
    LpMatrixOptions opts;
    opts.compute_stats = true;
    (void)lp.flatten(opts);
    (void)lp.flatten(opts);  // a second cell with the same finding
    CHECK_FALSE(has_warning(logs, "FREE column"));
    const auto e = tally_entry(kFreeKind);
    CHECK(e.total == 2);
    CHECK(e.cells == 2);
    CHECK(tally.flush("build") == 1);
    CHECK(has_warning(logs, "FREE column(s) [both bounds infinite]: 2 in 2"));
  }

  SUBCASE("aggregate_warnings = false: the old per-cell WARN")
  {
    tally.reset();
    test::LogCapture logs;
    auto lp = make_free_col_lp(/*structural=*/false);
    LpMatrixOptions opts;
    opts.compute_stats = true;
    opts.validation.aggregate_warnings = false;
    (void)lp.flatten(opts);
    CHECK(has_warning(logs, "FREE column"));
    CHECK(tally_entry(kFreeKind).total == 0);
  }
  tally.reset();
}

TEST_CASE("LP_VALIDATION tiny coefficient: aggregated by default")
{
  auto& tally = LpDiagTally::instance();
  constexpr std::string_view kind = "LP_VALIDATION tiny coefficient";

  const auto add_tiny = [](LinearInterface& li)
  {
    const auto x = li.add_col(SparseCol {
        .uppb = 100.0,
        .cost = 1.0,
    });
    SparseRow row;
    row[x] = 1e-13;
    row.greater_equal(0.0);
    (void)li.add_row(row);  // NOLINT
  };

  SUBCASE("default: DEBUG line + tally entry, no WARN")
  {
    tally.reset();
    test::LogCapture logs;
    LinearInterface li;
    li.set_validation_options(LpValidationOptions {.enable = true});
    add_tiny(li);
    CHECK(li.lp_validation_stats().coeff_tiny_count == 1);
    CHECK(logs.contains("LP_VALIDATION tiny coefficient"));
    CHECK_FALSE(has_warning(logs, "LP_VALIDATION tiny coefficient"));
    const auto e = tally_entry(kind);
    CHECK(e.total == 1);
    CHECK(e.cells == 1);
  }

  SUBCASE("aggregate_warnings = false: WARN per entry, no tally")
  {
    tally.reset();
    test::LogCapture logs;
    LinearInterface li;
    li.set_validation_options(LpValidationOptions {
        .enable = true,
        .aggregate_warnings = false,
    });
    add_tiny(li);
    CHECK(has_warning(logs, "LP_VALIDATION tiny coefficient"));
    CHECK(tally_entry(kind).total == 0);
  }
  tally.reset();
}

TEST_CASE("Reservoir extraction without fmin/fmax is structurally free")
{
  auto& tally = LpDiagTally::instance();
  const auto build = [](bool warn_structural_free)
  {
    auto planning = make_3phase_hydro_planning();
    for (auto& rsv : planning.system.reservoir_array) {
      rsv.fmin.reset();
      rsv.fmax.reset();
    }
    if (warn_structural_free) {
      planning.options.lp_matrix_options.validation.warn_structural_free = true;
    }
    const PlanningLP plp(std::move(planning));
    return plp.systems().size();
  };

  SUBCASE("defaults: no FREE-column finding")
  {
    tally.reset();
    test::LogCapture logs;
    CHECK(build(false) > 0);
    CHECK(tally_entry(kFreeKind).total == 0);
    CHECK_FALSE(logs.contains("FREE column"));
  }
  SUBCASE("warn_structural_free: the extraction is reported")
  {
    tally.reset();
    CHECK(build(true) > 0);
    const auto e = tally_entry(kFreeKind);
    CHECK(e.total > 0);
    CHECK(e.first_example.contains("Reservoir"));
    CHECK(e.first_example.contains("extraction"));
  }
  tally.reset();
}

// ── 2. Loss allocation follows the losses mode ──────────────────────────

namespace test_quiet_default_warnings_ns
{
namespace
{

/// 2-bus tangent_signed_flow system: builds the LP and returns.
void build_tsf_two_bus(std::string_view line_name,
                       OptName line_allocation,
                       OptName global_allocation)
{
  const System system {
      .name = "QuietTsf2Bus",
      .bus_array =
          {
              {
                  .uid = Uid {1},
                  .name = "b1",
              },
              {
                  .uid = Uid {2},
                  .name = "b2",
              },
          },
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "d1",
                  .bus = Uid {2},
                  .capacity = 100.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = 10.0,
                  .capacity = 500.0,
              },
          },
      .line_array =
          {
              {
                  .uid = Uid {1},
                  .name = std::string(line_name),
                  .bus_a = Uid {1},
                  .bus_b = Uid {2},
                  .voltage = 100.0,
                  .resistance = 0.01,
                  .line_losses_mode = OptName {"tangent_signed_flow"},
                  .loss_segments = 5,
                  .loss_allocation_mode = std::move(line_allocation),
                  .tmax_ba = 200.0,
                  .tmax_ab = 200.0,
                  .capacity = 200.0,
              },
          },
  };
  const Simulation simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
  PlanningOptions opts;
  opts.model_options.use_single_bus = false;
  opts.model_options.use_kirchhoff = false;
  opts.model_options.demand_fail_cost = 1000.0;
  opts.model_options.loss_allocation_mode = std::move(global_allocation);
  PlanningOptionsLP options {opts};
  SimulationLP sim_lp {simulation, options};
  const SystemLP sys_lp {system, sim_lp};
  CHECK(sys_lp.linear_interface().get_numcols() > 0);
}

}  // namespace
}  // namespace test_quiet_default_warnings_ns

TEST_CASE("loss_allocation_mode resolution: options accessors")
{
  PlanningOptions opts;
  CHECK_FALSE(PlanningOptionsLP {opts}.loss_allocation_mode().has_value());
  opts.model_options.loss_allocation_mode = "sender";
  CHECK(PlanningOptionsLP {opts}.loss_allocation_mode().value_or(
            LossAllocationMode::split)
        == LossAllocationMode::sender);

  Line line;
  CHECK_FALSE(line.loss_allocation_mode_opt().has_value());
  CHECK(line.loss_allocation_mode_enum() == LossAllocationMode::receiver);
  line.loss_allocation_mode = "split";
  CHECK(line.loss_allocation_mode_opt().value_or(LossAllocationMode::receiver)
        == LossAllocationMode::split);
}

TEST_CASE("tangent_signed_flow: no allocation warning on defaults")
{
  constexpr std::string_view needle = "direction-blind for signed flow";

  SUBCASE("unset everywhere: silent")
  {
    test::LogCapture logs;
    build_tsf_two_bus("quiet_tsf_default", {}, {});
    CHECK_FALSE(logs.contains(needle));
  }
  SUBCASE("explicit split: silent")
  {
    test::LogCapture logs;
    build_tsf_two_bus("quiet_tsf_split", OptName {"split"}, {});
    CHECK_FALSE(logs.contains(needle));
  }
  SUBCASE("explicit per-line receiver: warns, naming the line")
  {
    test::LogCapture logs;
    build_tsf_two_bus("quiet_tsf_line_receiver", OptName {"receiver"}, {});
    CHECK(has_warning(logs, needle));
    CHECK(logs.contains("quiet_tsf_line_receiver"));
    CHECK(logs.contains("Line.loss_allocation_mode"));
  }
  SUBCASE("explicit global receiver: warns once for the option")
  {
    test::LogCapture logs;
    build_tsf_two_bus("quiet_tsf_global_receiver", {}, OptName {"receiver"});
    CHECK(has_warning(logs, needle));
    CHECK(logs.contains("model_options.loss_allocation_mode"));
  }
}

// ── 3. low_memory usage check ───────────────────────────────────────────

TEST_CASE("classify_low_memory_usage: live-backend reuse is not a fault")
{
  SUBCASE("compress, synchronized backward reuse (Bolivia shape)")
  {
    // 1 scene × 12 phases, 12 iterations, cut_sharing_mode = multicut.
    const auto c =
        classify_low_memory_usage(LowMemoryMode::compress, 12, 323, 420);
    CHECK(c.verdict == LowMemoryUsageVerdict::ok);
    CHECK(c.reused_solves == 97);
  }
  SUBCASE("compress, never reconstructed: still a WARN verdict")
  {
    const auto c =
        classify_low_memory_usage(LowMemoryMode::compress, 12, 12, 420);
    CHECK(c.verdict == LowMemoryUsageVerdict::not_effective);
  }
  SUBCASE("off, rebuilt: still a WARN verdict")
  {
    const auto c = classify_low_memory_usage(LowMemoryMode::off, 12, 13, 40);
    CHECK(c.verdict == LowMemoryUsageVerdict::unexpected_rebuild);
  }
  SUBCASE("compress, nothing solved in the window: no verdict")
  {
    // Cascade L_full write-out LP (rcmo2n_S2): 192 cells, 0 loads, 0 solves.
    const auto c =
        classify_low_memory_usage(LowMemoryMode::compress, 192, 0, 0);
    CHECK(c.verdict == LowMemoryUsageVerdict::ok);
    CHECK(c.reused_solves == 0);
  }
  SUBCASE("off, nothing solved: no verdict")
  {
    const auto c = classify_low_memory_usage(LowMemoryMode::off, 192, 400, 0);
    CHECK(c.verdict == LowMemoryUsageVerdict::ok);
  }
  SUBCASE("off, one load per cell: ok")
  {
    const auto c = classify_low_memory_usage(LowMemoryMode::off, 12, 12, 40);
    CHECK(c.verdict == LowMemoryUsageVerdict::ok);
    CHECK(c.reused_solves == 28);
  }
}
