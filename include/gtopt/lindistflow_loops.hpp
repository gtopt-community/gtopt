/**
 * @file      lindistflow_loops.hpp
 * @brief     Loop (KVL) rows of the LinDistFlow model on meshed networks
 * @date      Sat Nov 28 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.ldf_loop_rows = "auto"` (with `network_model =
 * "lindistflow"`).  LinDistFlow carries squared voltages but no angles:
 * on a radial network the balances fix every flow, around a loop the
 * split between the paths is free.  The linearised angle drop of a line
 * (Baran–Wu [1]; the phase-angle condition of the branch flow model,
 * Farivar–Low [3], linearised as in Bolognani–Zampieri [2]),
 *
 *   θ_a − θ_b ≈ (x·P − r·Q)/(V²·v0²) + φ,
 *
 * with the impedance referred to the side of the line voltage V, the
 * tap only in the w row and φ the phase shift (`phase_shift_deg`), is
 * imposed on the loops of the in-service LinDistFlow lines (the lines
 * of some fundamental cycle, `kirchhoff::cycle_basis`), in one of two
 * forms (`model_options.ldf_mesh_form`):
 *
 * - `angle` (default): an angle column per meshed bus and block (one
 *   bus per meshed component pinned to its `reference_theta`, else 0)
 *   and one row per meshed line.  A line whose status y
 *   (`LineLP::ldf_status`) is not fixed (candidate, switchable,
 *   replaced) gets the disjunctive form of DC expansion planning,
 *   |θ_a − θ_b − drop − φ| ≤ M·(1 − y), M = 2π + b + |φ| with b the
 *   bound of the drop from the MVA rating and |θ| ≤ π [4].
 * - `cycle`: no angle columns; one row per fundamental cycle C,
 *   Σ_{l ∈ C} ε_l·drop_l = −Σ_{l ∈ C} ε_l·φ_l, disjunctive
 *   (M_C = Σ b_l + Σ |φ_l|, times Σ (1 − y_l)) when the cycle holds a
 *   non-fixed line [5].
 *
 * [1] M. E. Baran, F. F. Wu, "Network reconfiguration in distribution
 *     systems for loss reduction and load balancing", IEEE Trans. Power
 *     Del. 4(2), 1401-1407, 1989.  doi:10.1109/61.25627
 * [2] S. Bolognani, S. Zampieri, "On the existence and linear
 *     approximation of the power flow solution in power distribution
 *     networks", IEEE Trans. Power Syst. 31(1), 163-172, 2016.
 *     doi:10.1109/TPWRS.2015.2395452
 * [3] M. Farivar, S. H. Low, "Branch flow model: relaxations and
 *     convexification — Parts I and II", IEEE Trans. Power Syst. 28(3),
 *     2554-2572, 2013.  doi:10.1109/TPWRS.2013.2255317,
 *     doi:10.1109/TPWRS.2013.2255318
 * [4] B. Kocuk, H. Jeon, S. S. Dey, J. Linderoth, J. Luedtke, X. A. Sun,
 *     "A cycle-based formulation and valid inequalities for DC power
 *     transmission problems with switching", Oper. Res. 64(4), 922-938,
 *     2016.  doi:10.1287/opre.2015.1471
 * [5] J. Hörsch, H. Ronellenfitsch, D. Witthaut, T. Brown, "Linear
 *     optimal power flow using cycle flows", Electr. Power Syst. Res.
 *     158, 126-135, 2018.  doi:10.1016/j.epsr.2017.12.034
 */

#pragma once

#include <cstddef>

#include <gtopt/bus_lp.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

class LinearProblem;
class SystemContext;

/// Stamp the loop rows of (scenario, stage); returns the rows added.
std::size_t add_ldf_loop_rows(const SystemContext& sc,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              LinearProblem& lp,
                              const Collection<BusLP>& buses,
                              const Collection<LineLP>& lines);

}  // namespace gtopt
