/**
 * @file      lindistflow_radiality.hpp
 * @brief     Radiality rows of the LinDistFlow model (reconfiguration)
 * @date      Fri Nov 28 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.ldf_radiality = true` (with `network_model =
 * "lindistflow"`): per (scenario, stage), the in-service edges form a
 * spanning forest rooted at the source buses (single-commodity flow):
 *
 *   Σ_e y_e = N − N_src                       (edge count)
 *   Σ_{e into i} f_e − Σ_{e out of i} f_e = 1  (every non-source bus)
 *   |f_e| ≤ N·y_e
 *
 * with y_e the status of the edge (`LineLP::ldf_status`; the lines of
 * one bus pair share a binary edge status y_e ≥ s_l, y_e ≤ Σ s_l) and
 * N the number of buses with LinDistFlow rows.  Sources are the buses
 * with `reference_voltage` or `reference_theta`, and the buses of a
 * meshed sector (`Bus.ldf_radial = false`): lines between two meshed
 * buses carry no radiality rows, so meshed sectors coexist with the
 * radial feeders they feed.
 */

#pragma once

#include <map>
#include <optional>
#include <vector>

#include <gtopt/bus_lp.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

class LinearProblem;
class SystemContext;

/// One edge (bus pair) of the radiality rows.
struct LdfRadialEdge
{
  Uid bus_a {};
  Uid bus_b {};
  std::vector<Uid> lines {};  ///< lines of the bus pair, in input order
  /// Parent binaries of the spanning-tree forms (`st_scf`, `mcf_st`):
  /// `beta_ab` = 1 when `bus_b` hangs from `bus_a`.  Unset under `scf`.
  std::optional<ColIndex> beta_ab {};
  std::optional<ColIndex> beta_ba {};
};

/// What the radiality rows built in one (scenario, stage): read by the
/// reliability rows (`reliability_radial.hpp`).
struct LdfRadialTree
{
  std::map<Uid, bool> buses {};  ///< buses with rows → is a root
  std::vector<LdfRadialEdge> edges {};
};

[[nodiscard]] LdfRadialTree add_ldf_radiality(const SystemContext& sc,
                                              const ScenarioLP& scenario,
                                              const StageLP& stage,
                                              LinearProblem& lp,
                                              const Collection<BusLP>& buses,
                                              const Collection<LineLP>& lines);

}  // namespace gtopt
