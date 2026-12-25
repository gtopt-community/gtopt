// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_losses_labels.cpp
 * @brief     Label metadata of the line-loss and LinDistFlow LP builders
 *
 * The loss emitters (`line_losses::add_block`) and the LinDistFlow rows
 * label every column / row with string_view constants plus an integer
 * context tuple; no name string is built while the LP is assembled.
 * These tests pin the contract the labels serve:
 *
 *   * every loss column / row label is unique (the per-segment context
 *     index `k` is what separates the segments, tangents and λ points
 *     of one block), so the duplicate check passes on a real build;
 *   * a forced duplicate of a loss column is still caught, deferred
 *     (at flatten) and eager (at add_col);
 *   * at lp_names_level none no name string is materialised, neither by
 *     flatten nor in the LinearInterface name storage;
 *   * the LP and its fingerprints (structural, value Merkle and flat
 *     hash) are the same at every names level, for a system that mixes
 *     every loss mode and for a LinDistFlow feeder.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>

#include <doctest/doctest.h>
#include <gtopt/line.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_fingerprint.hpp>
#include <gtopt/lp_label_check.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

/// One `line_losses::add_block` configuration under test.
struct LossCase
{
  std::string_view name;
  LineLossesMode mode {LineLossesMode::none};
  std::string_view layout {};  ///< Line.loss_pwl_layout ("" = default)
  double loss_envelope {0.0};
  double loss_overflow_cost {0.0};
  int nseg_secant {1};
};

constexpr auto loss_cases = std::to_array<LossCase>({
    {
        .name = "linear",
        .mode = LineLossesMode::linear,
    },
    {
        .name = "piecewise",
        .mode = LineLossesMode::piecewise,
    },
    {
        .name = "bidirectional",
        .mode = LineLossesMode::bidirectional,
    },
    {
        .name = "piecewise_direct",
        .mode = LineLossesMode::piecewise_direct,
    },
    {
        .name = "tangent_signed_flow",
        .mode = LineLossesMode::tangent_signed_flow,
    },
    {
        .name = "tsf_secant_l4",
        .mode = LineLossesMode::tangent_signed_flow,
        .nseg_secant = 4,
    },
    {
        .name = "piecewise_tangent_layout",
        .mode = LineLossesMode::piecewise,
        .layout = "tangent",
    },
    {
        .name = "piecewise_equal_error",
        .mode = LineLossesMode::piecewise,
        .layout = "equal_error",
    },
    {
        .name = "bidirectional_overflow",
        .mode = LineLossesMode::bidirectional,
        .loss_envelope = 10.0,
        .loss_overflow_cost = 1.0,
    },
    {
        .name = "tangent_layout_overflow",
        .mode = LineLossesMode::piecewise,
        .layout = "tangent",
        .loss_envelope = 10.0,
        .loss_overflow_cost = 1.0,
    },
});

/// Two-block, one-stage simulation for the direct `add_block` tests.
auto make_planning() -> Planning
{
  return gtopt::test_json::planning_from_json_strict(R"({
    "options": {"model_options": {"use_single_bus": false}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]
    },
    "system": {"name": "s", "bus_array": [{"uid": 1, "name": "a"}]}
  })");
}

/// Emit the loss model of line @p uid for every block into @p lp.
void emit_line(LinearProblem& lp,
               const SimulationLP& sim,
               const LossCase& lc,
               Uid uid)
{
  Line line {};
  if (!lc.layout.empty()) {
    line.loss_pwl_layout = std::string {lc.layout};
  }
  const auto config = line_losses::make_config(lc.mode,
                                               line,
                                               LossAllocationMode::receiver,
                                               /*lossfactor=*/0.0,
                                               /*resistance=*/0.1,
                                               /*voltage=*/10.0,
                                               /*loss_segments=*/4,
                                               /*fmax=*/20.0,
                                               /*loss_row_scale=*/1.0,
                                               lc.loss_envelope,
                                               /*loss_thermal_cost=*/0.0,
                                               lc.nseg_secant,
                                               /*use_sos2=*/false,
                                               lc.loss_overflow_cost);
  const auto& scenario = sim.scenarios().front();
  const auto& stage = sim.stages().front();
  for (const auto& block : stage.blocks()) {
    // Anonymous balance rows: their labels are not under test.
    const auto ra = lp.add_row(SparseRow {}.equal(0));
    const auto rb = lp.add_row(SparseRow {}.equal(0));
    auto& brow_a = lp.row_at(ra);
    auto& brow_b = lp.row_at(rb);
    std::ignore = line_losses::add_block(config,
                                         scenario,
                                         stage,
                                         block,
                                         lp,
                                         brow_a,
                                         brow_b,
                                         /*block_tmax_ab=*/20.0,
                                         /*block_tmax_ba=*/20.0,
                                         /*block_tcost=*/0.0,
                                         /*capacity_col=*/std::nullopt,
                                         uid);
  }
}

/// Copy of the label of column @p c, as a fresh unbounded column.
auto label_copy(const SparseCol& c) -> SparseCol
{
  return SparseCol {
      .class_name = c.class_name,
      .variable_name = c.variable_name,
      .variable_uid = c.variable_uid,
      .context = c.context,
  };
}

/// Index of the last labelled column with a per-segment (`BlockExContext`)
/// context, else the last labelled column.
auto pick_loss_col(const LinearProblem& lp) -> std::size_t
{
  const auto& cols = lp.get_cols();
  std::optional<std::size_t> any;
  std::optional<std::size_t> seg;
  for (std::size_t i = 0; i < cols.size(); ++i) {
    if (cols[i].class_name.empty()) {
      continue;
    }
    any = i;
    if (std::holds_alternative<BlockExContext>(cols[i].context)) {
      seg = i;
    }
  }
  REQUIRE(any.has_value());
  return seg.value_or(any.value_or(0));
}

}  // namespace

TEST_CASE("line_losses labels - every loss column and row is unique")  // NOLINT
{
  auto planning = make_planning();
  const PlanningOptionsLP options_lp(planning.options);
  const SimulationLP sim(planning.simulation, options_lp);

  for (const auto& lc : loss_cases) {
    CAPTURE(std::string {lc.name});
    LinearProblem lp;
    lp.set_defer_label_check(/*defer=*/true);
    // Two lines x two blocks: uid and block context separate them, the
    // per-segment index `k` separates the segments within one block.
    emit_line(lp, sim, lc, Uid {1});
    emit_line(lp, sim, lc, Uid {2});
    REQUIRE(lp.get_numcols() > 0);

    CHECK_FALSE(find_duplicate_col_label(lp.get_cols()).has_value());
    CHECK_FALSE(find_duplicate_row_label(lp.get_rows()).has_value());
    CHECK_NOTHROW(std::ignore = lp.flatten());

    // Every loss column is labelled (nothing anonymous to escape the
    // duplicate check) and carries a Line identity.
    for (const auto& col : lp.get_cols()) {
      CHECK(col.class_name == Line::class_name.full_name());
      CHECK_FALSE(col.variable_name.empty());
      CHECK(col.variable_uid != unknown_uid);
    }
  }
}

TEST_CASE(
    "line_losses labels - a forced duplicate loss column is caught")  // NOLINT
{
  auto planning = make_planning();
  const PlanningOptionsLP options_lp(planning.options);
  const SimulationLP sim(planning.simulation, options_lp);

  for (const auto& lc : loss_cases) {
    CAPTURE(std::string {lc.name});

    // Deferred: caught at flatten.
    {
      LinearProblem lp;
      lp.set_defer_label_check(/*defer=*/true);
      emit_line(lp, sim, lc, Uid {1});
      const auto first = pick_loss_col(lp);
      const auto dup = lp.get_numcols();
      CHECK_NOTHROW(std::ignore = lp.add_col(label_copy(lp.get_cols()[first])));
      CHECK(find_duplicate_col_label(lp.get_cols())
            == std::optional {DuplicateLabel {
                .first = first,
                .duplicate = static_cast<std::size_t>(dup),
            }});
      CHECK_THROWS_WITH_AS(
          std::ignore = lp.flatten(),
          doctest::Contains("Duplicate LP column metadata: class='Line'"),
          std::runtime_error);
    }

    // Eager: caught at add_col.
    {
      LinearProblem lp;
      lp.set_defer_label_check(/*defer=*/false);
      emit_line(lp, sim, lc, Uid {1});
      const auto first = pick_loss_col(lp);
      CHECK_THROWS_WITH_AS(
          std::ignore = lp.add_col(label_copy(lp.get_cols()[first])),
          doctest::Contains("Duplicate LP column metadata: class='Line'"),
          std::runtime_error);
    }

    // The same line emitted twice in a block.
    {
      LinearProblem lp;
      lp.set_defer_label_check(/*defer=*/true);
      emit_line(lp, sim, lc, Uid {1});
      emit_line(lp, sim, lc, Uid {1});
      CHECK(find_duplicate_col_label(lp.get_cols()).has_value());
      CHECK_THROWS_AS(std::ignore = lp.flatten(), std::runtime_error);
    }
  }
}

TEST_CASE(
    "line_losses labels - no name strings at lp_names_level none")  // NOLINT
{
  auto planning = make_planning();
  const PlanningOptionsLP options_lp(planning.options);
  const SimulationLP sim(planning.simulation, options_lp);

  for (const auto& lc : loss_cases) {
    CAPTURE(std::string {lc.name});
    const auto build = [&]
    {
      LinearProblem lp;
      emit_line(lp, sim, lc, Uid {1});
      emit_line(lp, sim, lc, Uid {2});
      return lp;
    };

    // Names off (lp_names_level none): flatten builds no name vector.
    auto lp_none = build();
    const auto flat_none = lp_none.flatten(LpMatrixOptions {});
    CHECK(flat_none.colnm.empty());
    CHECK(flat_none.rownm.empty());
    CHECK(flat_none.colmp.empty());
    CHECK(flat_none.rowmp.empty());

    // Names on: one non-empty, distinct name per loss column, generated
    // from the same metadata at flatten.
    auto lp_all = build();
    const auto flat_all = lp_all.flatten(LpMatrixOptions {
        .col_with_names = true,
        .row_with_names = true,
        .col_with_name_map = true,
        .row_with_name_map = true,
    });
    REQUIRE(flat_all.colnm.size() == lp_all.get_cols().size());
    const std::set<std::string> distinct(flat_all.colnm.begin(),
                                         flat_all.colnm.end());
    CHECK(distinct.size() == flat_all.colnm.size());
    for (const auto& n : flat_all.colnm) {
      CHECK_FALSE(n.empty());
    }

    // The LP itself does not depend on the names level.
    CHECK(flat_lp_hash(flat_none) == flat_lp_hash(flat_all));
  }
}

namespace
{

/// One system mixing every loss mode (one line per mode, parallel
/// between two buses), three blocks.
constexpr std::string_view multi_mode_json = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1}, {"uid": 2, "duration": 2},
      {"uid": 3, "duration": 3}
    ],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 3}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "loss_modes",
    "bus_array": [
      {"uid": 1, "name": "a", "reference_theta": 0},
      {"uid": 2, "name": "b"}
    ],
    "generator_array": [
      {"uid": 1, "name": "g", "bus": 1, "gcost": 10, "pmax": 500}
    ],
    "demand_array": [{"uid": 1, "name": "d", "bus": 2, "lmax": 120}],
    "line_array": [
      {"uid": 1, "name": "l_linear", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100, "line_losses_mode": "linear"},
      {"uid": 2, "name": "l_pw", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100, "line_losses_mode": "piecewise",
       "loss_segments": 4},
      {"uid": 3, "name": "l_bidir", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100,
       "line_losses_mode": "bidirectional", "loss_segments": 4},
      {"uid": 4, "name": "l_direct", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100,
       "line_losses_mode": "piecewise_direct", "loss_segments": 4},
      {"uid": 5, "name": "l_tsf", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100,
       "line_losses_mode": "tangent_signed_flow", "loss_segments": 4},
      {"uid": 6, "name": "l_tsf_l4", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100,
       "line_losses_mode": "tangent_signed_flow", "loss_segments": 4,
       "loss_secant_segments": 4},
      {"uid": 7, "name": "l_tangent", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100, "line_losses_mode": "piecewise",
       "loss_segments": 4, "loss_pwl_layout": "tangent",
       "loss_envelope": 50, "loss_overflow_cost": 1},
      {"uid": 8, "name": "l_overflow", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100,
       "line_losses_mode": "bidirectional", "loss_segments": 4,
       "loss_envelope": 50, "loss_overflow_cost": 1},
      {"uid": 9, "name": "l_adaptive", "bus_a": 1, "bus_b": 2,
       "voltage": 100, "resistance": 1, "reactance": 5,
       "tmax_ab": 100, "tmax_ba": 100, "line_losses_mode": "adaptive",
       "loss_segments": 4, "loss_pwl_layout": "equal_error"}
    ]
  }
})";

/// Two-feeder LinDistFlow case (slack - b - c, reactive load).
constexpr std::string_view ldf_json = R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "ldf3",
    "bus_array": [
      {"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0},
      {"uid": 2, "name": "b", "voltage": 10},
      {"uid": 3, "name": "c", "voltage": 10}
    ],
    "generator_array": [
      {"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
       "qmin": -100, "qmax": 100}
    ],
    "demand_array": [
      {"uid": 1, "name": "db", "bus": 2, "lmax": 1, "power_factor": 0.8},
      {"uid": 2, "name": "dc", "bus": 3, "lmax": 2, "power_factor": 0.9}
    ],
    "line_array": [
      {"uid": 1, "name": "sb", "bus_a": 1, "bus_b": 2, "voltage": 10,
       "resistance": 1.0, "reactance": 2.0, "tmax_ab": 10, "tmax_ba": 10},
      {"uid": 2, "name": "bc", "bus_a": 2, "bus_b": 3, "voltage": 10,
       "resistance": 0.5, "reactance": 1.0, "tmax_ab": 10, "tmax_ba": 10}
    ]
  }
})";

struct BuildResult
{
  LpFingerprint fingerprint;
  std::size_t col_names {};
  std::size_t row_names {};
  std::size_t nonempty_index_names {};
  bool has_flowp_seg_name {};
};

auto build_system(std::string_view json, bool names) -> BuildResult
{
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP sim(planning.simulation, options_lp);
  LpMatrixOptions bo;
  bo.compute_fingerprint = true;
  bo.fingerprint_level = 3;
  bo.col_with_names = names;
  bo.row_with_names = names;
  bo.col_with_name_map = names;
  bo.row_with_name_map = names;
  const SystemLP sys(planning.system, sim, bo);
  const auto& li = sys.linear_interface();

  BuildResult r {
      .fingerprint = sys.fingerprint(),
  };
  r.col_names = li.col_name_map().size();
  r.row_names = li.row_name_map().size();
  for (const auto& n : li.col_index_to_name()) {
    if (!n.empty()) {
      ++r.nonempty_index_names;
    }
  }
  for (const auto& [n, _idx] : li.col_name_map()) {
    if (n.contains("flowp_seg")) {
      r.has_flowp_seg_name = true;
    }
  }
  return r;
}

void check_same_lp(const BuildResult& a, const BuildResult& b)
{
  REQUIRE(a.fingerprint.structural_hash.size() == 64);
  REQUIRE_FALSE(a.fingerprint.flat_hash.empty());
  CHECK(a.fingerprint.structural_hash == b.fingerprint.structural_hash);
  CHECK(a.fingerprint.col_hash == b.fingerprint.col_hash);
  CHECK(a.fingerprint.row_hash == b.fingerprint.row_hash);
  CHECK(a.fingerprint.values_exact == b.fingerprint.values_exact);
  CHECK(a.fingerprint.values_rounded == b.fingerprint.values_rounded);
  CHECK(a.fingerprint.flat_hash == b.fingerprint.flat_hash);
  CHECK(a.fingerprint.flat_nnz == b.fingerprint.flat_nnz);
  CHECK(a.fingerprint.untracked_cols == b.fingerprint.untracked_cols);
  CHECK(a.fingerprint.untracked_rows == b.fingerprint.untracked_rows);
}

[[nodiscard]] bool has_col_entry(const LpFingerprint& fp,
                                 std::string_view var,
                                 std::string_view ctx)
{
  return std::ranges::any_of(fp.col_template,
                             [&](const FingerprintEntry& e)
                             {
                               return e.class_name == "Line"
                                   && e.variable_name == var
                                   && e.context_type == ctx;
                             });
}

}  // namespace

TEST_CASE(  // NOLINT
    "line_losses labels - multi-mode system: same LP at every names level")
{
  const auto none = build_system(multi_mode_json, /*names=*/false);
  const auto all = build_system(multi_mode_json, /*names=*/true);
  check_same_lp(none, all);

  // lp_names_level none: no name string stored.
  CHECK(none.col_names == 0);
  CHECK(none.row_names == 0);
  CHECK(none.nonempty_index_names == 0);

  // lp_names_level all: the per-segment loss columns are named.
  CHECK(all.col_names > 0);
  CHECK(all.row_names > 0);
  CHECK(all.has_flowp_seg_name);

  // The per-segment loss columns keep their per-segment context.
  CHECK(has_col_entry(none.fingerprint, "flowp_seg", "BlockExContext"));
  CHECK(has_col_entry(none.fingerprint, "flown_seg", "BlockExContext"));
  CHECK(has_col_entry(none.fingerprint, "lossp", "BlockContext"));
}

TEST_CASE(  // NOLINT
    "line_losses labels - LinDistFlow feeder: same LP at every names level")
{
  const auto none = build_system(ldf_json, /*names=*/false);
  const auto all = build_system(ldf_json, /*names=*/true);
  check_same_lp(none, all);

  CHECK(none.col_names == 0);
  CHECK(none.row_names == 0);
  CHECK(none.nonempty_index_names == 0);
  CHECK(all.col_names > 0);
  CHECK(all.row_names > 0);
}
