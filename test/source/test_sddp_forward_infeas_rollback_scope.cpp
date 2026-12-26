// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_lb_rollback_options.cpp
 * @brief     `forward_infeas_rollback_scope`: keep the optimality cuts
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <tuple>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Add a synthetic cut of @p type on (scene, phase) — α + 0.5·x0 ≥ rhs
/// (optimality) or x0 ≥ rhs (feasibility) — and store it.
[[nodiscard]] RowIndex lro_inject(SDDPMethod& sddp,
                                  PlanningLP& plp,
                                  SceneIndex scene_index,
                                  PhaseIndex phase_index,
                                  CutType type,
                                  double rhs,
                                  int extra)
{
  const auto* svar =
      find_alpha_state_var(plp.simulation(), scene_index, phase_index);
  REQUIRE(svar != nullptr);
  const auto scene_uid = plp.simulation().uid_of(scene_index);
  const auto phase_uid = plp.simulation().uid_of(phase_index);

  SparseRow cut;
  if (type == CutType::Optimality) {
    cut[svar->col()] = 1.0;
    cut[ColIndex {0}] = 0.5;
    cut.constraint_name = sddp_scut_tag.constraint_name;
  } else {
    cut[ColIndex {0}] = 1.0;
    cut.constraint_name = sddp_fcut_tag.constraint_name;
  }
  cut.lowb = rhs;
  cut.uppb = LinearProblem::DblMax;
  cut.class_name = sddp_alpha_class_name;
  cut.variable_uid = phase_uid;
  cut.context = make_iteration_context(
      scene_uid, phase_uid, gtopt::uid_of(IterationIndex {0}), extra);

  const auto row =
      add_cut_row(plp, scene_index, phase_index, type, cut, /*eps=*/0.0);
  sddp.cut_manager().store_cut(
      scene_index, phase_index, cut, type, row, scene_uid, phase_uid);
  return row;
}

}  // namespace

TEST_CASE(  // NOLINT
    "forward_infeas_rollback_scope fcuts_only keeps the optimality cuts")
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  PlanningLP plp(std::move(planning));
  SDDPOptions o = gtopt::test::engine_sddp_options();
  o.max_iterations = 0;
  o.enable_api = false;
  SDDPMethod sddp(plp, o);
  REQUIRE(sddp.ensure_initialized().has_value());

  constexpr SceneIndex scene {0};
  constexpr PhaseIndex phase {0};
  auto& li = plp.system(scene, phase).linear_interface();
  const auto rows_before = li.get_numrows();

  // fcut, optcut, fcut, optcut: the kept optimality rows shift down.
  std::ignore =
      lro_inject(sddp, plp, scene, phase, CutType::Feasibility, -1e6, 0);
  std::ignore =
      lro_inject(sddp, plp, scene, phase, CutType::Optimality, 100.0, 1);
  std::ignore =
      lro_inject(sddp, plp, scene, phase, CutType::Feasibility, -2e6, 2);
  std::ignore =
      lro_inject(sddp, plp, scene, phase, CutType::Optimality, 200.0, 3);
  REQUIRE(li.get_numrows() == rows_before + 4);

  SUBCASE("fcuts_only: two feasibility rows go, both optimality cuts stay")
  {
    const auto deleted = sddp.cut_manager().clear_scene_cuts(
        scene, plp, /*keep_feasibility=*/false, /*keep_optimality=*/true);
    CHECK(deleted == 2);
    CHECK(li.get_numrows() == rows_before + 2);
    const auto& kept = sddp.cut_manager().scene_cuts()[scene];
    REQUIRE(kept.size() == 2);
    for (const auto& c : kept) {
      CHECK(c.type == CutType::Optimality);
    }
    // Row indices follow the deletions: the optimality rows are now the
    // two rows right after the original ones.
    CHECK(static_cast<Index>(kept[0].row) == static_cast<Index>(rows_before));
    CHECK(static_cast<Index>(kept[1].row)
          == static_cast<Index>(rows_before) + 1);
    // The rows keep their order and physical bounds, 100 then 200: the
    // row scales shift with the rows (LinearInterface::delete_rows).
    const auto low = li.get_row_low();
    CHECK(low[kept[0].row] == doctest::Approx(100.0).epsilon(1e-6));
    CHECK(low[kept[1].row] == doctest::Approx(200.0).epsilon(1e-6));
  }
  SUBCASE("all (default): every cut goes")
  {
    const auto deleted = sddp.cut_manager().clear_scene_cuts(scene, plp);
    CHECK(deleted == 4);
    CHECK(sddp.cut_manager().scene_cuts()[scene].empty());
    CHECK(li.get_numrows() == rows_before);
  }
}

TEST_CASE("SddpOptions: forward_infeas_rollback_scope JSON")  // NOLINT
{
  const auto planning = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {
      "forward_infeas_rollback_scope": "fcuts_only"
    }},
    "system": {"name": "s"}
  })");
  const PlanningOptionsLP o {planning.options};
  CHECK(o.sddp_forward_infeas_rollback_scope() == RollbackScope::fcuts_only);

  const PlanningOptionsLP d {PlanningOptions {}};
  CHECK(d.sddp_forward_infeas_rollback_scope() == RollbackScope::all);

  CHECK_THROWS(std::ignore = daw::json::from_json<Planning>(R"({
    "options": {"sddp_options": {"forward_infeas_rollback_scope": "some"}},
    "system": {"name": "s"}
  })"));
}
