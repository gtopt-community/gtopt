/**
 * @file      state_chain.hpp
 * @brief     Shared cross-phase state plumbing of the stocks
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A stock carried across a phase boundary has a start column in the new
 * phase (StorageLP `sini`, the water-in-transit `transit_ini` of a lag
 * route) linked to the end-state column of the previous phase; the end
 * column is registered with `SystemContext::add_state_col`.  This header
 * holds the start-column half, used by StorageLP and WaterTravelRoute so
 * neither keeps its own copy.
 */

#pragma once

#include <utility>

#include <gtopt/linear_problem.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/state_variable.hpp>

namespace gtopt
{

/// Add the start column of a state carried in from the previous phase.
///
/// @param sc        System context (queues the deferred link).
/// @param lp        LP receiving the column.
/// @param col       Column definition (bounds, scale, labels).
/// @param prev_key  State key of the previous phase's end column.
/// @param link      Queue the dependent-variable link to @p prev_key
///                  (false: the start level is provisioned otherwise).
/// @return the new column.
///
/// The link is resolved after the parallel phase build joins
/// (PlanningLP::tighten_scene_phase_links), never here: a direct
/// `add_dependent_variable` would race with the previous phase's build.
template<typename SystemContextT>
[[nodiscard]] ColIndex add_phase_state_ini_col(SystemContextT& sc,
                                               LinearProblem& lp,
                                               SparseCol col,
                                               StateVariable::Key prev_key,
                                               bool link = true)
{
  const auto idx = lp.add_col(std::move(col));
  if (link) {
    sc.defer_state_link(std::move(prev_key), idx);
  }
  return idx;
}

}  // namespace gtopt
